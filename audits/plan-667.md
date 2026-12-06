# PLAN: #667 — station-KVM bench rendezvous starvation under AUTO (peer_crossing, pingpong_p99): EDF-dispatch release + bounded EDF denial relief

**Issue:** #667 (open, bug, severity:S2, kernel:scheduler, milestone v0.6.1, SIL 3-relevant). **Lane:** dev (main) for the production half; the new tests are a **specification to QE** (testbed), never dev edits. **Precedents:**
audits/plan-653.md (plan APPROVED report-20261202T152403Z, code APPROVED report-20261202T152545Z) — same two red legs, H1 sensor park landed, **H2 (wait_until_yielding) tried and REVERTED (deterministic starve)**; planner audits/plan-637.md:21 **INV-P6** (KVM-active line per arm) and audits/plan-652.md **INV-4**; docs/specs/scheduler.md R4/R5/§3.3 (#242/#598/#546-D breaker family) + §3.4 (#600 EDF blind-spot closure); docs/specs/liveness.md §1.
**Owner ruling 2026-12-04 stands:** accept-red is non-viable — "starve at x86 KVM needs to be fixed and tested along with hal testclass". #653's residual dev work rides this fix; bench re-gates after.
**No code is written until this plan is APPROVED.**

## [HYPOTHESIS]

**One root cause: the AUTO policy removes both peers from the bitmap, and the EDF dispatch decision refuses a READY EDF peer unless its absolute deadline is strictly earlier than the running EDF task's — while a voluntary yield (reschedule(); hlt();) neither blocks the runner nor releases that entitlement, so the CPU idles in hlt with a READY peer sitting in the deadline list. No backstop covers the EDF list: the audited #598 / R-RELIEF breaker is bitmap-only and explicitly defers to EDF.**

Mechanism, code-anchored (all on main):

1. create() stamps period_ticks = period and deadline_ticks = Timer::ticks() + period, leaves sched_policy = AUTO and edf_exempt = false (task.cpp:1392-1393,1402; clone path :2114-2122). The legs create receiver = create(entry, 11, 10) then sender = create(entry, 12, 5) (test_ipc_throughput.cpp:261-266, test_cs_bench.cpp:109-113), so **both peers are EDF-eligible** (scheduler_queue.cpp:47-61).
2. enqueue_ready_inner() routes every EDF-eligible task **only** into the deadline list, never into the bitmap (scheduler_queue.cpp:528-535; single-routing-point comment :525-527).
3. Dispatch admits an EDF task only via edf_preempt_candidate() (scheduler_queue.cpp:294-315): it returns the head only when edf_earlier(head, current) (:66-75, deadline_ticks ascending) or when the running task is not EDF-eligible. next_task() tries that predicate first and otherwise **falls through to the bitmap, which cannot see the peer** (scheduler_dispatch.cpp:63-93).
4. The receiver's poll is a *voluntary* yield: IPC::recv is non-blocking, then Scheduler::reschedule() + arch::hlt() (test_ipc_throughput.cpp:220-226, test_cs_bench.cpp:66-72). reschedule() arms only when edf_preempt_candidate() is non-null or the bitmap head beats the runner; otherwise it breaks with **no arm** (scheduler_tick.cpp:1849-1871). The tick then re-runs the same refused predicate and finds nothing in the bitmap.
5. The #598 breaker cannot help: its victim is lowest_starvable_below(top) over the **bitmap** (scheduler_tick.cpp:1476-1487), and the R-RELIEF arm *defers* whenever an EDF candidate exists (:1499-1519). A lower-priority EDF peer is therefore never relieved.
6. Under **FIXED** both peers are bitmap members, needs_switch() compares highest_ready (12) > cur_eff (11) and the sender always preempts — exactly the observed treatment (peer_crossing PASS, pingpong left AUTO still red). mk_baseline_hop_latency (same poll shape, FIXED) passing on KVM bounds the defect to the AUTO/EDF dispatch path, not to the poll pattern.
7. Activation detail to be **measured, not assumed**: whether the denial is permanent depends on the peers' absolute-deadline order, which create() derives from the tick stamp of the two create() calls (period 10 vs 5, so a >=6-tick create delta inverts EDF order against the intended priority order) and which then advances 1 tick/tick at each period boundary (scheduler_tick.cpp:896-931, incl. edf_resort). Both accelerators dilate that stamp differently; the census measures it (EVIDENCE B1). The *structural* defect (steps 1-6) is accelerator-independent and is convicted by the FIXED/AUTO treatment regardless of the sign.

**Why the FIXED treatment cannot ship as the fix:** set_sched_policy(FIXED) on the two peers would live in QE-owned test files (read-only to dev), would delete the AUTO coverage that convicted this defect, and is the accept-by-workaround shape the owner's 2026-12-04 ruling forbids.

## [EVIDENCE] (station-first, deterministic, branch-selector pre-registered)

Station = remote KVM (192.168.20.52, qe-station container; rootfs healthy, 1.3 G free). Station KVM is the **gate vehicle** (faithful 1 ms ticks); local TCG is a **masking control only** (it never prints the KVM-active line).

- **E0 — anchor run (no change).** Station: python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class bench, tee /tmp/jarvis-667-e0-<ts>.log, capture uptime + git rev-parse HEAD, require the INV-P6 line (qemu_test.py:161). Expected bench 37/39 with ipc_throughput_peer_crossing (:231/:248/:289) + cs_bench_task_pingpong_p99 (:77/:96/:136) red and the [LEAK: PMM +34, Tasks +2, MsgQueues +2, Notifies +2, EventGroups +2] tag. History row appended (class bench).
- **E1 — TCG control.** Local: same class/build, both legs PASS — the platform split on the identical binary.
- **E2 — census (TEMP-DIAG, never landed).** Bounded [EDFC] trace in reschedule() + next_task() under #if defined(CONFIG_DEBUG), emitted **only** when edf_preempt_candidate() == nullptr && edf_peek_valid_own() != nullptr, at most 8 lines per (task id, generation), never in idle:
  [EDFC] cur=<id> pol=<AUTO|FIXED|EDF> ex=<0|1> st=<state> dl=<deadline_ticks> rem=<remaining_ticks> edfq=<0|1> rq=<0|1> | head=<id> hst/hdl/hrem/heq | preempt=<0|1> arm=<0|1> bmhi=<prio> starve=<n> rescue=<n> reliefdef=<n> tick=<n>
  Station run of bench in this tree → **exactly one branch fires**:
  - **B1** head = sender, preempt=0, hdl > dl → **primary hypothesis confirmed** (deadline inversion; Phase 1 as planned).
  - **B2** head = sender, preempt=1, arm=1, sender still never runs → the arm/apply path, not dispatch: **STOP**, re-scope to INV-APPLY-1/INV-APPLY-3 (#582); steps 1-8 do not apply.
  - **B3** head = sender but edfq=0 or hst != READY → membership/liveness, not ordering: **STOP**, re-scope to #600/#601 rescue (edf_orphan_rescue_count_, edf_chain_drop_count_).
  - **B4** head = a *third* task on every line → the sender is queued behind a foreign head: **STOP**, re-scope to edf_earlier()/tie-break (:66-75) using the head identity the census carries.
  - **B5** the sender is BLOCKED or absent from the task set → lost-wakeup / IPC-reply class (ipc.cpp): **out of scope, hard stop, escalate**.
  Revert E2 verbatim before any landed diff: git diff shows zero [EDFC] hunks, rg -n '[EDFC]' src/ → 0.
- **E3 — A/B reinforcement (same TEMP-DIAG tree).** Re-run bench on the station with the peer policy forced FIXED (--no-history, scratch reverted): [EDFC] lines for the pair drop to 0 (both peers are bitmap members), peer_crossing passes, the still-AUTO leg stays red. Closes "is it really the routing?" with the same instrument.
- **E4 — post-fix proof.** Station bench ×3 identical binary: 39/39 each; edf_relief_fires non-zero only on the release path; edf_orphan_rescue_count_ == 0; runq_nowhere_linked_count_ == 0; relief_deferred unchanged; no new [LEAK] tags.

**Falsifier:** if E2 lands B2/B3/B4/B5 the primary hypothesis is **disproved** — hard stop, no code from this plan, escalate on #667 with the census. If E4 does not reach 39/39 ×3, revert the landed patch verbatim before forming a second hypothesis (bugfix-sequence step 8).

## AFFECTED FILES

- src/kernel/task/scheduler.hpp — new per-CPU yield-release latch + EDF denial counter, kEdfReliefDenyTicks (aliased to kStarvationBreakerTicks = 20, :1762), static declarations + doc-blocks; reset_starvation_breaker() contract extended (:1785-1786).
- src/kernel/task/scheduler_queue.cpp — refactor edf_preempt_candidate() (:294-315) into one shared edf_candidate(bool require_earlier); add edf_release_candidate() (= edf_candidate(false)). edf_eligible/edf_earlier/edf_insert/routing unchanged.
- src/kernel/task/scheduler_dispatch.cpp — next_task() (:63-93) consumes the latch between the EDF-preempt block and the bitmap block.
- src/kernel/task/scheduler_tick.cpp — reschedule() (:1753-1916) sets the latch on a voluntary yield; rate_monotonic_schedule() honours it in the harness-nonpreempt guard (:1415-1422), adds the EDF victim arm to the #598 breaker (:1476-1521), clears the latch at the tail (:1546).
- src/kernel/task/scheduler_registry.cpp — reset_starvation_breaker() (:356-364) resets the new per-CPU state (single reset point; wired at init :616 and restore scheduler_snapshot.cpp:248).
- src/kernel/task/liveness_ledger.hpp / .cpp — edf_relief_fires in LivenessReadout (.hpp:24-33) + note_edf_relief_fire() + monotone reset; readout already consumed by the oracle family.
- docs/specs/scheduler.md — new **R7** + **INV-EDF-1** + §3.5 (EDF yield-release; bounded denial relief; reset discipline; interference bound) + §2 table row.
- docs/specs/liveness.md — §1 table row for the EDF relief window (shared 1-in-20 budget, no second budget).
- docs/specs/ipc-baseline.md — §6 one bullet: the two peer legs' completion counts stay the gate; dispatch relief adds <= N ticks per hop only under denial, so magnitudes remain sensors; station-KVM rows are the gate.
- Obsidian vault note for the scheduler spec (if present; else record the 0-match disposition) — same-cycle mirror of the R7/§3.5 hunks, etag-guarded, frontmatter/[[wikilinks]] preserved.
- **QE-owned (specification only, testbed):** src/kernel/test/test_sched_edf_yield.cpp (new), src/kernel/test/test_sched_helpers.hpp (only if a shared readout helper is needed), src/kernel/test/test_expected_counts.hpp rows.
- **Not touched by anyone:** src/kernel/test/test_ipc_throughput.cpp, src/kernel/test/test_cs_bench.cpp, src/kernel/test/bench_mk_ipc_baseline.cpp (asserts are the regression net), tools/test-policy.tsv (unless E4 measures a wall beyond the default tier), tools/meson/qemu_test.py, src/lib/test.*, CONFIG_DEBUG_IPC_SCHED (stays undefined).

## INVARIANTS & CONCURRENCY BOUNDARIES

- **INV-EDF-1 (yield-release).** A voluntary yield (task context, non-BLOCKED) never leaves the CPU idle while a dispatchable EDF task is READY: the latch releases exactly **one** dispatch of the EDF head, and the incumbent is re-enqueued by the existing switch_to_task outgoing-current path (scheduler_switch.cpp:826-829 → enqueue_ready → edf_insert), so its deadline entitlement survives and it re-wins the very next tick if still earliest.
- **INV-EDF-2 (EDF order unchanged on the RMS path).** The latch is set **only** from reschedule() in task context and is never readable by on_tick's RMS decision unless a yield armed it; a tick with no latch keeps the exact pre-change predicate. edf_earlier semantics untouched.
- **INV-EDF-3 (one latch, one relief, fail-closed).** Consume-and-clear in next_task() plus an unconditional clear at the RMS tail (:1546): the latch can influence at most one dispatch decision, never two ticks.
- **INV-EDF-4 (bounded relief, shared budget).** The EDF victim arm uses the same kStarvationBreakerTicks = 20 and the same single 1-in-20 budget as the bitmap relief (R5/#546-D): one window's forced dispatch is spent either on the bitmap victim or on the EDF head, never both; worst-case denial <= 20 ticks.
- **INV-EDF-5 (no lock, no ISR widening).** New state is per-CPU plain scalars written under the already-held scheduler_lock_ (RMS/next_task) or under reschedule()'s IrqGuard; no new lock, no new IrqGuard scope, no allocation, no ISR-reachable IRQ-off window widened, nothing on the asm deferred-switch publish path.
- **INV-EDF-6 (adopted path excluded).** reschedule() called from on_tick's adopted-guard path (scheduler_tick.cpp:1760-1763) holds scheduler_lock_ (scheduler_lock_depth_own() != 0) and must not arm the latch — that is a preemption decision, not a yield.
- **INV-EDF-7 (debug/release identical).** No counter gates control flow; CONFIG_DEBUG may only add counters/readouts (CODING_STYLE §6).
- **INV-EDF-8 (test isolation).** Latch + denial counters are policy-runtime: reset by reset_starvation_breaker() on init and snapshot restore; the monotone edf_relief_fires lives in the liveness monotone family reset. Zero dispatch-order leakage across tests.
- **INV-EDF-9 (accounting).** Every EDF removal stays the typed edf_remove (INV-RQ-1/#600 discipline); edf_orphan_rescue_count_, edf_chain_drop_count_, runq_nowhere_linked_count_, rqm_enqueue_refused_* read 0 outside their dedicated negative tests.
- **INV-EDF-10 (assert strength frozen).** The two bench legs' asserts are byte-identical; no test-file edit, no count change (bench 39, test_expected_counts.hpp:336).
- **Concurrency boundaries touched:** BSP task context (reschedule), timer-ISR tail under scheduler_lock_ + IF=0 (next_task / rate_monotonic_schedule). Direct-switch arm path and deferred-switch publish/apply **unmodified**.

## STEP-BY-STEP CHANGES

> Phase 0 is free (no landed change). Phase 1 is dev (main, SIL 3 audit, diff-patch protocol). Phase 2 is the gate matrix. QE items are a specification, not edits.

0. **Phase 0 — census (dev, TEMP-DIAG, reverted).** E0 → E1 → E2 → E3 as written in EVIDENCE. Post on #667: branch + census excerpt (<= 8 lines) + E0 history row + accel/load per run. Revert E2/E3 verbatim; prove with git diff empty + rg '[EDFC]|TEMP-DIAG' → 0.
1. **scheduler_queue.cpp:** replace edf_preempt_candidate()'s body with edf_candidate(bool require_earlier) holding today's logic verbatim; require_earlier == false skips only the edf_earlier(*e, *cur) conjunct (every other guard — e == cur, magic, state, edf_eligible(*cur), edf_peek_valid_own lazy drop, walk bound — unchanged). Export edf_preempt_candidate() (true) and edf_release_candidate() (false) as thin wrappers; doc-block cites INV-EDF-1/2 and keeps #345's self-pick guard (e == cur still returns nullptr).
2. **scheduler.hpp:** add static constexpr uint32_t kEdfReliefDenyTicks = kStarvationBreakerTicks;, static uint8_t edf_yield_release_[CONFIG_MAX_CPUS];, static uint32_t edf_deny_ticks_[CONFIG_MAX_CPUS];, plus read accessors static bool edf_yield_release_armed() noexcept; and static uint64_t edf_deny_ticks() noexcept; (test/diagnostic, relaxed). Doc-blocks state tick-owned writes, consume-once and the reset owner.
3. **scheduler_tick.cpp — reschedule():** inside the existing arm scope, compute the release **before** the next == nullptr / next == current break: const bool edf_release = !edf_preempt && current->state == TaskState::RUNNING && scheduler_lock_depth_own() == 0 && edf_release_candidate() != nullptr; when true set edf_yield_release_[cpu] = 1, need_resched = true, break (same shape as the edf_preempt arm at :1864-1868). Do **not** publish a deferred-switch arm here — the tick still owns the pick (INV-4 unchanged).
4. **scheduler_dispatch.cpp — next_task():** immediately after the edf_preempt_candidate() block (:69-72) and before the bitmap block: if (edf_yield_release_take(sched_cpu())) then if (auto *r = edf_release_candidate()) { edf_remove(*r, sched_cpu()); dispatch_step(Select) / dispatch_step(Dequeue) as the bitmap path does; return r; } else fall through unchanged. edf_yield_release_take() clears the flag unconditionally on read (INV-EDF-3).
5. **scheduler_tick.cpp — rate_monotonic_schedule():**
   5a. Harness-nonpreempt guard (:1415-1422): add && !edf_yield_release_peek(cpu) so an armed release is never swallowed.
   5b. Breaker block (:1476-1521): when victim == STARVABLE_NONE **and** edf_preempt_candidate() == nullptr **and** edf_release_candidate() != nullptr → ++edf_deny_ticks_[cpu]; at >= kEdfReliefDenyTicks take the head (edf_remove under the same lock), liveness::note_edf_relief_fire(), reset edf_deny_ticks_[cpu] = 0 and the shared starve_* pair. Every other outcome resets edf_deny_ticks_[cpu] = 0 (fail-closed: no stale accumulation). Existing R5 precedence (bitmap victim wins when strictly below the EDF candidate) and the single shared budget are unchanged — the EDF arm fires only when there is no bitmap victim.
   5c. Tail (:1546): clear edf_yield_release_[cpu] next to need_resched = false.
6. **scheduler_registry.cpp — reset_starvation_breaker():** zero edf_yield_release_[c] and edf_deny_ticks_[c] in the same loop (:360-363) with the INV-EDF-8 comment. No new call sites (init :616 + restore scheduler_snapshot.cpp:248 already call it).
7. **liveness_ledger.{hpp,cpp}:** add uint64_t edf_relief_fires to LivenessReadout, void note_edf_relief_fire() noexcept (relaxed fetch-add, no logging, no lock), include it in reset_liveness_counters_for_test() and in the monotone rule of reset_liveness_ledger(); read_liveness() stays the only reader.
8. **Docs:** scheduler.md R7 + INV-EDF-1 table row + §3.5 (yield-vs-preemption table, <= 20-tick bound, shared-budget rule, reset discipline); liveness.md §1 row; ipc-baseline.md §6 bullet. Same-cycle vault mirror.
9. **Issue evidence (#667):** Phase-0 census + branch; Phase-1 audit path + DECISION; E4 gates with accel line and per-run uptime; off-x86 parity rows; history rows. Close only on station 39/39 ×3 + green audits + hal parity.

## TEST STRATEGY

**New tests (QE spec, testbed, stub-first per PROMPT-dev.md — dev does not write them):**
- sched_edf_yield_release_dispatches_later_deadline — RUNNING EDF task (later deadline than a READY EDF peer, inverted pair) yields: the peer runs within 1 tick; asserts latch consumed, peer's in_edf_queue_ false, no double dispatch. (core_sched)
- sched_edf_yield_release_not_on_tick — negative: with no yield armed, two EDF tasks keep strict deadline order for N ticks (RMS must not round-robin); asserts order from the existing switch-oracle family. (core_sched)
- sched_edf_denial_relief_within_bound — head refused for kEdfReliefDenyTicks consecutive ticks with no bitmap victim → exactly one forced dispatch, edf_relief_fires +1, relief_deferred unchanged. (core_sched)
- sched_edf_release_reset_on_restore — arm the latch, snapshot/restore: latch 0 and edf_deny_ticks() == 0 at suite entry (INV-EDF-8). (core_sched)
- sched_edf_release_shared_budget — bitmap victim + refused EDF head in one window: exactly one forced dispatch total (INV-EDF-4). (core_sched)
- test_expected_counts.hpp: core_sched 135 → +5 in the same commit as the tests; bench stays **39**.

**Dev-run legs (station KVM first — INV-P6 gate):**
- **V0** station x86_64 debug bench ×3, identical binary SHA, every log carrying [qemu] KVM active (/dev/kvm) cpu=host; expect 39/39 ×3, no [LEAK], no [EDFC].
- **V1** station x86_64 debug hal (owner ruling: fixed and tested together) — expect 131/131 (or the measured set unchanged vs E0).
- **V2** station ipc_core (41) + ipc_blocking (5) — relief must not perturb IPC accounting.
- **V3** local TCG bench (masking control, stays 39/39) + core_sched (135→140) + deadline (148).
- **V4** off-x86 parity: aarch64 bench 39/39, riscv64 bench 39/39 (both were 39/39 pre-change) + aarch64 core_sched; 3-arch debug+release build/link (build.sh --arch {x86_64,aarch64,riscv64}); style Errors 0.
- **V5** post-landing station re-gate of #653's residual: bench ×3 rows + accel + load on the #653 thread, then QE re-gates.

**Station-KVM gate protocol (mandatory per run):** ssh nexios-qe → qe-station container; one class per boot; tee the full log to /tmp/jarvis-667-<leg>-<YYYYmmdd-HHMMSS>.log; **require the [qemu] KVM active (/dev/kvm) cpu=host line or the run is VOID** (#637 INV-P6, qemu_test.py:161); record host uptime/load at launch and at verdict; identical binary within a run group (SHA in every row); no piping through head; reap strays after the session; **no run_all_classes.sh during diagnosis** (bench class, then hal); every run appends its test_history.py row (measured TIME, STATUS on any non-green row); timeouts derived from **measured station walls × 1.5** (test-policy.tsv row only if the measured wall exceeds the default tier, measurement recorded in the table comment); a red is convicted as a flake only after an identical-binary rerun on a quiet host (LEARNINGS flake rules).

**Contracts held:** test files read-only (both bench legs byte-identical); bench count 39; the six #653 sensor legs stay sensors (ipc-baseline.md §6); no structural gate weakens.

## NOT VIABLE / RULED OUT (again)

- **set_sched_policy(FIXED) on the peers (the QE treatment).** Test-file edit (read-only to dev), deletes the AUTO coverage that convicted the defect, accept-by-workaround — owner ruling 2026-12-04.
- **H2-style event-driven park rewrite (recv_wait_bounded / plan-653 steps 1-4), again.** Three independent reasons: (a) it moves the rendezvous off the AUTO dispatch path, i.e. it *masks* the very denial this issue convicts; (b) H2 already starved deterministically and was reverted — a second attempt is a proven dead end, not an untested option; (c) it would fix a kernel liveness denial in the test layer, which the owner ruling forbids. The poll pattern is not the bug: mk_baseline_hop_latency uses it and passes.
- **KVM-only exemption / TCG-margin style discriminants.** These reds are on the faithful platform; the defect is accelerator-independent (activation differs, mechanism does not).
- **Widening the 500-poll window or the tick budget.** Delays the same failure; 500 ticks is already 25× the relief bound.
- **test-policy.tsv timeout widening.** The reds are asserts, not timeouts.
- **Enabling CONFIG_DEBUG_IPC_SCHED.** Release-gated OFF and timing-perturbing; the census is bounded TEMP-DIAG instead.
- **Deleting or parking the two legs.** Counts (39) are the gate; parked legs lose send_sync pair coverage.

## RETRIEVAL (audit check-7)

Owned on-thread this session (issue #667 work-begun comment, 2026-12-06T09:23:50Z) and cited, not re-claimed:
- graphify "AUTO scheduler policy dispatch starvation spinner reschedule deferred switch" → **USED** (dispatch/starvation cluster; surfaced audits/plan-653.md as the direct precedent).
- obsidian "bench rendezvous starvation AUTO policy" → 0 matches → **IGNORED** (no vault coverage; the doctrine lives in LEARNINGS + docs/specs).
- obsidian filename "ipc-baseline" → **USED** (docs/specs/ipc-baseline.md §6: exact completion counts gate on every platform).

Added by this plan (planner step, complementary — not a duplicate):
- graphify "EDF deadline list dispatch starvation next_task edf_preempt_candidate starvation breaker relief" (bfs d3) → **USED**: the EDF dispatch family (edf_eligible, edf_earlier, edf_peek_valid_own, edf_preempt_candidate, edf_remove, DeadlineList) is one closed community with no production consumers outside scheduler_queue.cpp / scheduler_dispatch.cpp / scheduler_tick.cpp — confirms the change surface is exactly the five files above and that no IPC/VFS edge enters the predicate.
- Files read as truth (graph-lag doctrine): scheduler_queue.cpp:36-680, scheduler_dispatch.cpp:20-128, scheduler_tick.cpp:420-500/895-960/1300-1550/1753-1916, scheduler_switch.cpp:640-870, task.cpp:1380-1410, scheduler_registry.cpp:340-380, liveness_ledger.hpp, test_ipc_throughput.cpp:150-309, test_cs_bench.cpp:1-180, test_sched_helpers.hpp:30-270, docs/specs/scheduler.md §1/§2/§3.3/§3.4, docs/specs/liveness.md §1, docs/specs/ipc-baseline.md §6, tools/meson/qemu_test.py:125-195, test_expected_counts.hpp:336.
- LEARNINGS used: #267 (reschedule arms only / ticks switch), #22 (rendezvous liveness doctrine — this defect violates it inside the kernel), #384/#359 (virtualized clock unenforceability → KVM is the gate vehicle), #43 (TEMP-DIAG grep-verified revert), #46 (GDB stops the guest — census is a bounded print, not a stopped run), #57 (history rows measured), #95 (guest-serial log probes decode-replace).

## SIL 3 / SAFETY RISKS

- **[S1] Yield-release relaxes EDF order** for any AUTO task that yields while a later-deadline EDF peer is READY (bounded to one dispatch). Mitigation: INV-EDF-1..3 (single consume; incumbent re-enqueued and immediately able to re-win), INV-EDF-6 (no arming from the adopted on_tick path), full deadline(148)/core_sched/ipc/servers/selftest gates, 3-arch link, revert on the first S1.
- **[S1] Latch leaking across tests** → nondeterministic dispatch order for the next test's first dispatch. Mitigation: single reset point (reset_starvation_breaker, init + restore) + the QE reset test.
- **[S1] Double-dispatch or a stranded task** if the latch pick and the bitmap pick both dequeue the head. Mitigation: INV-EDF-3 consume-before-use, typed edf_remove exactly once inside the dispatch lock, must-read-0 oracles (edf_orphan_rescue_count_, edf_chain_drop_count_, runq_nowhere_linked_count_) in E4.
- **[S1] Relief masking a genuine stall** (a lost wakeup scheduled into health by brute force). Mitigation: counted (edf_relief_fires), must be 0 outside the dedicated negative test; R6 wait-ceiling untouched; any nonzero count in an unrelated class is an audit stop.
- **[S2] Wrong-branch conviction** (timing coincidence mistaken for mechanism). Mitigation: pre-registered partition B1..B5 with >= 2 consistent census fields, 3× identical binary, E1 TCG control, E3 FIXED A/B; B2-B5 are hard stops.
- **[S2] TEMP-DIAG census shipping into the landed diff.** Mitigation: separate scratch tree, git diff + rg proof of zero [EDFC]/TEMP markers at hand-off; the auditor re-runs the grep.
- **[S2] Timeout tier sized from TCG walls.** Mitigation: budget from measured station walls × 1.5; test-policy.tsv touched only when the measured wall exceeds the default, with the measurement in the table comment.
- **[S3] CONFIG_DEBUG_IPC_SCHED temptation** for the census — stays undefined; the bounded print lives under CONFIG_DEBUG only.
- **[S3] Docs/vault divergence** — scheduler.md + liveness.md + ipc-baseline.md + vault mirror in one cycle, cross-referenced to #667.
- **[S3] History drift** — every run measured; FAIL sets STATUS.

## OPEN QUESTIONS

1. **Ship shape (blocking for the scope of steps 3-5).** This plan ships **both** the yield-release (INV-EDF-1; 1-tick fix, keeps the legs' published magnitudes comparable to FIXED) **and** the bounded EDF denial relief (INV-EDF-4; fail-closed backstop <= 20 ticks if a release is ever lost). If the owner prefers zero EDF semantic change, the fallback is the backstop **alone** — it still passes both legs but inflates their per-hop magnitudes up to 20× (a benchmark-quality loss on legs whose *counts* are the gate). Default: both. Confirm at plan audit.
2. **Census permanence.** Land the refusal census as a bounded CONFIG_DEBUG oracle (the edf_deny_ticks() accessor in step 2) rather than TEMP-DIAG only? Default: accessor yes, serial print no (TEMP-DIAG reverted).
