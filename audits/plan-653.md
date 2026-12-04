# PLAN: #653 — x86_64 `bench` rendezvous starvation (`peer_crossing`, `pingpong_p99`): event-driven park replaces the tick-poll window, plus a census-gated dispatch fix

**Issue:** #653 (open, `bug`, `severity:S2`, bench, not `sil3-relevant`). **Lane:** dev (`main`) for the production half; `testbed` (QE) for the test half. **Predecessor:** `audits/plan-653.md` (plan APPROVED `report-20261202T152403Z`, code APPROVED `report-20261202T152545Z`, dev taxonomy landed `9e85d93df`, H1 sensor park landed testbed `4842761d2`). **This plan is an increment on the residual, not a re-run:** H1 is done, H2 (`wait_until_yielding`) was tried and reverted (deterministic starve), and the owner's 2026-12-04 ruling supersedes the earlier O1/O2/O3 trilemma — the residual starve must be **fixed and tested together with the `hal` class**.

## AFFECTED FILES
- `src/kernel/test/test_sched_helpers.hpp` — **QE-owned.** New bounded event-driven park-return helper (`recv_wait_bounded`) + census dumper. The single wait-shape change that removes the tick dependency.
- `src/kernel/test/test_ipc_throughput.cpp` — **QE-owned.** `peer_receiver_entry` (`:209-234`, poll window `:220-226`, assert `:227`) → park; sender/asserts untouched.
- `src/kernel/test/test_cs_bench.cpp` — **QE-owned.** `ping_receiver_entry` (`:60-80`, poll window `:66-72`, assert `:73`) → park; `:131/:164/:166` untouched.
- `src/kernel/test/bench_mk_ipc_baseline.cpp` — **QE-owned.** `relay_entry` first-request wait (`:146-153`) → park. `:386`, `:397`, `:408-410` are **hard stops, never** edited.
- `src/kernel/ipc/ipc.cpp` / `src/kernel/ipc/ipc.hpp` — **dev, CONDITIONAL on census branch B1/B2 only.** Reply-match/lost-wakeup correction at the convicted site or the plain-recv primitive if branch B2 demands it.
- `src/kernel/task/scheduler_queue.cpp` — **dev, CONDITIONAL on B3/B4.** INV-RQ-1 / dispatchability correction at the convicted enqueue or selection site.
- `src/kernel/task/scheduler_switch.cpp` — **dev, CONDITIONAL on B5.** current-cache/self-switch path (`:691-724`).
- `docs/specs/ipc-baseline.md` — **dev.** §6 threats-to-validity: split *bound* (sensor, parked, H1) from *rendezvous liveness* (this defect), record the arrival-wake doctrine and the residual record.
- Obsidian `ipc-baseline` note (vault `jarvis`) — mirror of the above two hunks, etag-guarded, frontmatter/`[[wikilinks]]` preserved.
- **Not touched by anyone:** `src/kernel/test/test_expected_counts.hpp`, `tools/test-policy.tsv`, `tools/meson/qemu_test.py`, `src/lib/test.*`, the six parked sensor legs, `initrd` configs, `CONFIG_DEBUG_IPC_SCHED` (stays undefined).

## INVARIANTS & CONCURRENCY BOUNDARIES

### Mechanism verdict (evidence-backed, this session)
1. **Enforceability question is already answered and closed.** Numeric wall/cycle bounds on a virtualized guest gate nothing (#384; #359 DOCUMENT decision), and the owner chose O1 — the six magnitude legs are parked (H1 landed). **No bound change is part of this plan.**
2. **The residual is not a bound at all.** QE Phase-0 on `qe-batch-10`: `bench 37/39` in **4/4** consecutive runs, same set `{ipc_throughput_peer_crossing, cs_bench_task_pingpong_p99}`, failure = receiver `recv` poll exhausts its 500-iteration budget, pair strands, `+2 Tasks/Queues/Notifies/EventGroups` leak tag. A stable 4/4 set on one binary is a defect signature, not host noise.
3. **The poll shape is the one wait shape in the tree with no backstop.** LEARNINGS caution #22: rendezvous tests must wake on message arrivals, never on third-party timing. The two peer legs are tick-dependent: `Scheduler::reschedule()` **arms only**, the switch requires a timer tick, and `IPC::recv` is non-blocking, so the receiver is never a *waiter*.
4. **Two proven wake channels exist and neither is armed today.** (a) Arrival wake: `send()` READY-marks a `BLOCKED` + `blocked_in_recv` destination; (b) level-triggered sweep `ipc_wake_rescue` rescues exactly `BLOCKED + blocked_in_recv + non-empty inbox`. A polling receiver disqualifies itself from both.
5. **QE already exhausted pure-margin shapes.** H2 starved deterministically and was reverted; a larger window fails later and still leaks the pair.
6. **Branch falsifier (pre-registered).** All eleven direct-switch oracles and twelve scheduler oracles are always-on under `CONFIG_DEBUG` — the census is free. If the census lands **B6** (peer healthy) then this plan's premise is falsified: hard stop, no code, escalate.

### Invariants that must survive
- **INV-A (assert strength frozen).** Park conversion changes *how the peer is waited for*, never *what is asserted*. Frozen gate legs byte-identical on every arch; six H1-parked sensor legs stay parked.
- **INV-B (park exit discipline).** Every exit path clears `blocked_in_recv`, restores `RUNNING`, and **dequeues first if `in_ready_queue_`** — the `send_sync_err`/`timer_srv` exit shape. No exit leaves BLOCKED-queued or RUNNING-queued.
- **INV-C (publish-then-probe under one guard).** Flag publish, `BLOCKED`, `dequeue_ready`, late-arrival probe under **one** `arch::IrqGuard`; park takes **no spinlock** while BLOCKED.
- **INV-D (IRQ state).** Helper returns with IRQ state == entry; `reschedule(); sti(); hlt(); cli();` ordering mandatory.
- **INV-E (bounded).** Park budgeted in **ticks**, never iterations; `CONFIG_TICK_HZ == 1000` uniform, so tick budget is arch-neutral wall budget. Sized from measured station walls per W2.
- **INV-F (ResourceTracker).** `terminate_and_drain2` on pass and expiry paths; stranded-pair `+2` tag must disappear.
- **INV-G (no lock order, no ISR reach).** No new lock, allocation, IRQ-off window widened, ISR-reachable change, or scheduler-lock hold while parked.
- **INV-H (lane discipline).** Dev `main` diff = docs + at most one convicted production site. Test half is a **specification to QE** (testbed), never a dev edit.
- **INV-I (verdict domain).** Every station run quotes its `[qemu]` accel line; identical binary within a run group; `uptime` load per run.
- **Concurrency boundaries touched:** CPU0 only, task context only, IF=0 only inside the publish guard, no `IrqGuard` across the park, direct-switch attempt sender-side unmodified.

## STEP-BY-STEP CHANGES

> Steps 1-4 are **QE (testbed, test-only, no audit)**. Steps 5-6 are **dev (main)**, step 6 fires only on the census branch it names. Step 0 is free and blocking.

0. **Phase A input check (free).** Confirm H2 revert clean + H1 six call-site rewrites present at testbed tip. Record failing-run census: bench-testhistory last four rows + two `[TEST:FAIL]` line pairs.
1. `test_sched_helpers.hpp` — add `recv_census_dump(tag, peer)` + `recv_wait_bounded(msg, tick_budget)` implementing the `timer_srv` dance (loop → recv / budget check vs `arch::Timer::ticks()` / one-IrqGuard publish BLOCKED + dequeue + late-arrival probe / `reschedule(); sti(); hlt(); cli();`). Never set `reply_wait`. Doc-block cites `timer_srv.cpp:277-400`, `ipc.cpp:726-731`, INV-B..E, budget provenance.
2. Add `constexpr uint64_t k_bench_rendezvous_ticks = 3000;` (3 s at 1000 Hz; 12× worst whole-class wall; W2 sizing).
3. `test_ipc_throughput.cpp` — window `:220-226` → `recv_wait_bounded`; keep `:227`. Doc-block Expect update. Sender/others untouched.
4. `test_cs_bench.cpp` + `bench_mk_ipc_baseline.cpp` — same one-line conversion; hard-stop lines byte-identical (INV-A, H3 stops).
5. **QE measurement (blocking branch selector).** Station x86_64 debug `bench` identical binary ×3 + 1 no-change control on unmodified main. All 39/39 + red control → land 1-4, skip 6. Still red → census selects exactly one branch B1..B6 (B6 = HARD STOP, no code, escalate).
6. **Dev production fix — only the branch that fires** (SIL 3 audit, diff-patch protocol): 6a reply stamp/match (`ipc.cpp`); 6b push-vs-wait window for `blocked_in_recv` (F1 Dekker-probe shape); 6c queued-but-never-selected (selection predicate / band re-arm); 6d INV-RQ-1 repair (`enqueue_ready` AlreadyQueued force-clear + re-link); 6e current-cache drift (`scheduler_switch.cpp:691-724`).
7. **Dev docs.** `docs/specs/ipc-baseline.md` §6: bound-vs-liveness split + rendezvous doctrine + #653 residual. Vault mirror same cycle.
8. **Issue evidence.** Per phase on #653: census, branch (or "step 6 not fired"), audit path + DECISION, bench ×3 rows + accel + load, hal parity, history rows. Close only on 39/39 ×3 + green audits.

## TEST STRATEGY
- **New tests (QE, stub-first):** `bench_rendezvous_park_returns_clean`, `bench_rendezvous_fastpath_no_park`, `bench_rendezvous_budget_expiry_is_failclosed` (ipc_blocking); `bench_rendezvous_wake_rescue_zero`. Stubs first; debug-only registration; `bench` count 39 unchanged.
- **Existing classes:** V0 bench ×3 identical binary (station, the gate); V1 unmodified-main control (red 37/39 expected); V2/V3 aa64/rv64 bench parity; V4 x86_64 `hal` (owner ask — park depends on hlt/sti/cli + tick); V5 `ipc_blocking`+`ipc`+`ipc_reply`; V6 `scheduler`+`core_sched`; V7 `arch_x86_64`; V8 3-arch release compile+link; V9 before/after goldens only if step 6 fires. Ownership: V0/V2/V3/V4/V5-V7 QE on testbed; V1 + release compile dev read-only.
- **Flake-hunt discipline:** tee'd log per run, serial log per run, uptime at launch + verdict, no `| head`, reap strays. History rows per run.
- Per-arch effect: 3000 ticks = 3 s everywhere (`CONFIG_TICK_HZ == 1000` all arches).

## SIL 3 / SAFETY RISKS
- [S1] Test park leaving BLOCKED-queued or RUNNING-queued — mitigation: INV-B exit matrix, ipc_blocking exit tests, park-denied count 0.
- [S1] Branch 6c/6d/6e dispatch edits — mitigation: census-gated, diff-patch audit, goldens, full scheduler/IPC gate set, revert on first S1.
- [S1] Wider wait hiding a genuine stall — mitigation: bounded budget, wake_rescue 0, outer timeout/watchdog backstop.
- [S2] Branch mis-selection — mitigation: exhaustive partition, 20+ census fields, ≥2 consistent fields, B6 hard stop.
- [S2] Census print perturbing timing — mitigation: expiry-path only, one line.
- [S2] Production edit for test-side symptom — mitigation: admissible only from convicted branch.
- [S3] CONFIG_DEBUG_IPC_SCHED temptation — stays undefined.
- [S3] History drift — FAIL set / STATUS on non-green rows.
- [S3] Docs/vault divergence — single cycle, cross-referenced.

## RETRIEVAL
- graphify `bench test class wall-time bounds TCG dilation` → USED (bound sites + LoopBoundsChecker family).
- graphify `ipc_throughput peer_crossing send_sync rendezvous` → USED (exact call chain reworked).
- graphify shortest_path `send_sync → set_task_ready` → USED (reply-wake edge is reply_wait-gated).
- graphify shortest_path `mk_baseline_hop_latency → read_direct_switch_oracles` → IGNORED (test-local symbols not graph nodes; read directly).
- graphify get_neighbors peer/field nodes → IGNORED (not graph nodes; grepped: timer_srv, ipc.cpp).
- vault `TCG wall` → USED (#653 predecessor, plan-627, LEARNINGS #384/#359).
- vault read `audits/plan-653.md` → USED as superseded predecessor (H1/H2 inherited; O1/O2/O3 superseded by owner ruling).
- vault `blocked_in_recv` → PARTIALLY USED (park-shape precedent, census-field discipline).
- vault `653` audits scope → USED (no contradicting audit).
- vault `rendezvous starve dispatched` / `bench class red shifting` → 0 matches IGNORED (doctrine lives in LEARNINGS + ipc.md).
- LEARNINGS #22 (decisive), #267, #384, #359, #37/#296, #31/#383, #65/#322, #57, #54 → USED.
- Issue #653 (7 comments via MCP) → USED (Phase-0 magnitudes, H1, H2 revert, 2026-12-04 owner ruling).
- Graph staleness noted (test-local symbols, field granularity); files read as well.

## DECISION BRIEF

**OPTIONS**
- **O1 — QE-side event-driven park + census; production untouched unless convicted.** *Advantages:* no production diff ⇒ no code audit on protocol half; arms existing wake channels; tick-free; one-file revert; gate legs byte-identical. *Disadvantages:* duplicates timer_srv park dance (drift risk); no reusable primitive; census-convicted dev fix grows schedule. *Audit/S1:* test-only ⇒ no code audit; no syscall cost.
- **O2 — Production primitive `IPC::recv_blocking_err` (mirrors send_sync_bounded).** *Advantages:* single auditable implementation, reusable, zero syscall cost. *Disadvantages:* production API with test as first consumer (auditor S2 risk); larger audit; exit-path proof burden. *Reversibility:* one-commit revert until consumed.
- **O3 — Scheduler dispatch fix as primary change.** *Advantages:* repairs liveness invariant for all tasks. *Disadvantages:* unspecifiable pre-census; highest blast radius; multi-cycle. *Audit/S1:* full SIL 3 audit.
- **O4 — Park legs / accept red with allow-list.** *Advantages:* zero engineering. *Disadvantages:* **owner rejected 2026-12-04**; loses send_sync pair coverage; weakens leak detector.

**RECOMMENDATION:** **O1 now, O3 only if census demands, O2 as recorded follow-up.** O1 unblocks bench 39/39 ×3, hal parity, #653 close on a fixed residual.

**NOT VIABLE**
- TCG-margin bound inflation (no N≥3 measurement; contradicts landed H1 decision).
- Retry H2 / bigger poll window (deterministic starve proven; delays same failure).
- KVM-only exemption (residual red 4/4 on KVM-active station).
- test-policy.tsv timeout widening (reds are asserts, not timeouts).
- Enabling CONFIG_DEBUG_IPC_SCHED (release-gated OFF; perturbs timing).
- Deleting/renaming pair tests or lowering bench 39 (breaks expected counts; removes coverage).
