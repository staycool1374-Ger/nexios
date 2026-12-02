# PLAN: #647 — holder wake/dispatch tail: DEBUG-only park/sleep instrumentation + station KVM measurement matrix

**Issue:** #647 (S1, `sil3-relevant`, `kernel:scheduler`, split from #637 W3 arm). **Lane:** dev (`main`).
**Phase:** 1 only — measurement + decision. **Production diff is instrumentation only** (CONFIG_DEBUG-gated,
zero control-flow change). **No behavior fix, no test-file edits.** Branch guard: `git branch --show-current`
must read `main` before any edit.
**Tip at planning:** `1c96a70e8` (testbed merged). **Prior art read:** `audits/plan-637.md` (APPROVED,
`report-20261201-111620-637-plan.md`), `report-20261201-115430-637-code.md` (W1 8→32, APPROVED),
`audits/plan-546-park-attribution.md` (step-4 margin probe), `docs/specs/scheduler.md` §INV-4a,
`docs/specs/irq-preemption-contract.md` §4/INV-L1'–INV-W1'.

## AFFECTED FILES
- `src/kernel/nexios_config.h` — new `CONFIG_PARK_DIAG` knob in the park block (`:1282-1321`): `#ifndef`-guarded,
  default `1` when `CONFIG_DEBUG` and `0` otherwise, plus the mandatory range gate (`#error`, pair rule) next to
  `:1999-2012`. Gives the observer-effect control arm a source-free switch (`-Dconfig_defs`, separate builddir).
- `src/kernel/time/posix_time.hpp` — `#if CONFIG_PARK_DIAG` POD `SleepDiagSnapshot` (no STL) + two accessor decls
  (`posix_time_diag_sleep_get(task_id, generation, out)`, `posix_time_diag_snapshot(out)`). No existing decl changes.
- `src/kernel/time/posix_time.cpp` — stamps in `sleep_arm` (`:467-492`, reuse the existing `now_ns` at `:479`, no extra
  clock read) and `sleep_fire` (`:585-597`, stamp **before** the `:587/:590/:593` early-return gates and bump a
  per-gate drop counter); TU-local bounded registry + aggregate counters; the ns-per-tick baseline pair.
- `src/kernel/time/timer_wheel.hpp` — `#if CONFIG_PARK_DIAG` read-only accessor decls (live_count, slot snapshot, counters).
- `src/kernel/time/timer_wheel.cpp` — counters in `on_tick` (`:115-180`): `try_lock` skip at `:131-133` and the
  `kMaxExpirePerTick` saturation at `:149-169`; read-only snapshot of the 8 lowest-index armed slots.
- `src/kernel/sync/park_lock.cpp` — `#if CONFIG_PARK_DIAG` per-attempt tick/ns snapshots around `:553-564`; extension of
  the existing one-shot `note_exhaustion` dump (`:296`, `#if defined(CONFIG_DEBUG)` at `:300`) with one `[PARK-DIAG]`
  line. `park_window()` (`:113-154`) is **not** modified — measurement wraps the call, not the body.
- `docs/specs/irq-preemption-contract.md` — §4 (`:51-72`): one short paragraph naming `[PARK-DIAG]` as the sanctioned
  wake-latency instrument and its field contract. No invariant text changes.
- `src/kernel/test/**` — **READ-ONLY (QE owns).** No edit, no pin change. Harness-appended `*-testhistory.txt` rows are
  working-tree artifacts and are excluded from `audits/pending_patch.diff`.
- `audits/plan-647.md` (this file), plus the plan-audit and code-audit reports under `audits/`.

## INVARIANTS & CONCURRENCY BOUNDARIES
- **INV-D1 (zero behavior change).** Every added write is inside `#if CONFIG_PARK_DIAG`; no branch, return, state
  transition or lock scope is added or removed. Release builds (`CONFIG_DEBUG` off ⇒ `CONFIG_PARK_DIAG` 0) compile to
  nothing (CODING_STYLE §6 debug/release parity).
- **INV-D2 (no TCB layout change).** No field is added to `TaskControlBlock` — asm `gs:` offsets, the four memset sites
  and arch parity all stay byte-identical. All state lives in TU-local registries keyed `(task_id, generation)`.
- **INV-D3 (bounded, allocation-free, no hot-path logging).** Fixed sizes: 8 sleep records, 32 attempt slots, 16 latency
  buckets, 8 wheel slots. O(1) stores; **no `Logger` call** in `sleep_arm`, `sleep_fire`, `on_tick` or the guard ctor
  loop. The only new log line is `[PARK-DIAG]` inside the already one-shot `note_exhaustion` (latch at `:298`).
- **INV-D4 (context discipline).** `sleep_arm` writes run in task context; `sleep_fire` runs in the wheel's
  callbacks-after-IRQ-restore region (`timer_wheel.cpp:170+`); `on_tick` counters run under the wheel lock already held.
  No lock is taken by diagnostics; no lock is held longer than it already was.
- **INV-D5 (single clock sample point).** Tick stamps use `arch::Timer::ticks()` only, ns stamps
  `arch::Timer::ns_monotonic()` only. Mixing them inside one delta is the defect under test, not the tool.
- **INV-D6 (window accounting).** A park attempt's latency is the sum of two waits: `Scheduler::reschedule()`'s INV-4a
  park (`scheduler_tick.cpp:1687`, gate `scheduler.md:137-145`) and `park_window`'s own sti/hlt loop
  (`park_lock.cpp:135-141`). Measurement brackets the whole `park_window()` call so both are counted.
- **INV-D7 (test sanctity).** No `src/kernel/test/` path in the diff; no pin/tolerance change proposed.
- **INV-D8 (evidence).** Identical binary per arm, load sampled per run, KVM-active line required (silent TCG fallback
  voids the arm — `qemu_test.py:124-163`), per-run log copy (logdir keys on checkout tag only:
  `/tmp/jarvis-meson-<tag>/<class>.log`), 3 consecutive runs to convict a flake (LEARNINGS digest).
- **INV-M1 (arithmetic falsifier — read before trusting any prior number).** `TaskState` is `READY=0, RUNNING=1,
  BLOCKED=2` (`task.hpp:248-255`), so the issue's `h_state=0 / h_in_rq=1 / h_sleep=1 / rel_tick=0` tuple means the
  holder was **runnable and enqueued**, woken (or being woken) at dump time — not BLOCKED in a sleep. With W1's
  32 × 2-tick budget and `Δ=now−take_tick=33`, the 32 attempts cannot have consumed 2 ticks each; either windows
  average ≲1 tick (early exit) or the holder's 10-tick sleep is ≥23 ticks late. **A uniform ns-domain dilation cannot
  produce both** (fast windows + slow sleep are opposite signs) — this pair is the discriminator, and every threshold
  below is computed from the measured window cadence, never from the nominal 2 ticks.
- **Retrieval disposition (check-7).** graphify `query_graph("posix_time sleep_arm TimerWheel wake dispatch
  scheduler_tick admin_absorb_wake generation gate")` + `shortest_path(PosixTime::sleep_arm → Scheduler::on_tick)`
  → `posix_time.cpp`/`scheduler_tick.cpp`/`timer_wheel.hpp`/`queue_target`/`enqueue_ready` nodes — **USED**
  (wake-chain map + the confirmations that the wheel scan and the sleep scan share one ns sample). obsidian
  `search_vault("park window holder sleep wake exhaustion")` → 0 hits **IGNORED** (empty); `search_vault("637",
  filename)` → `audits/plan-637.md` + both 637 reports **USED**; `search_vault("INV-W1")` →
  `specs/irq-preemption-contract.md` §4 + `audits/report-20261116-545-cycC.md` **USED** (park-wake = level-triggered
  sleep-expiry scan, no waiter registry).

## STEP-BY-STEP CHANGES
0. **Board protocol (already done — restate, do not repeat).** #647 assigned to the dev lane, moved In Progress with a
   work-begun comment carrying: branch `main`, tip `1c96a70e8`, this plan path, the retrieval disposition above, and
   the two framing facts (INV-M1 arithmetic; the `[WARN] spinlock held across reschedule` is expected-by-design per
   `test_park_lock.cpp:139-141`). Post **before** step 1.
1. **Phase 0 — free numeric re-read of the existing station logs (no build, read-only on `nexios-qe`).**
   `ssh nexios-qe` → copy (never move) `/home/arnold/637-arm-CTL-{1,2,3}.log` to a private dir. Extract per failing
   run: `[PARK] last … take_tick rel_tick now deny park_n park_w`, the `[PARK] held` lines, `[PARK] word`,
   `[PARK-TEST] contention have/armed/got/parkdelta/park/fb/exh`, `[PARK-TEST] contention entry depth`, the
   `[WARN] sched: spinlock held across reschedule` count/position, and the `[qemu] KVM active` line. Compute
   `Δ = now − take_tick` per run and record `Δpark_w`/Δattempt context. Publish a 3-row table on #647 the same
   session. This step alone resolves INV-M1's first branch (`park_w` growth vs `Δ`) or proves the logs are
   insufficient (then the instrumentation below is the only route).
2. **`nexios_config.h` — add the knob.** Place beside `CONFIG_LOCK_PARK_REARM_BUDGET` (`:1320-1321`):
   `#ifndef CONFIG_PARK_DIAG` / `#if defined(CONFIG_DEBUG)` → `#define CONFIG_PARK_DIAG 1` / `#else` → `#define
   CONFIG_PARK_DIAG 0` / `#endif` / `#endif`; range gate in the `:1999-2012` block rejecting values outside {0,1}
   with an `#error` naming the default. Doc comment: cost (≈8 stores per park attempt, ≈3 per arm/fire) and the
   observer-effect control rationale. Do **not** touch `CONFIG_LOCK_PARK_MAX_ATTEMPTS` (`:1310`, 32) — the `:2009`
   gate string already reads `(default 32)`, so #637 code-audit S3 item 2 is closed in-tree; note that in the report.
3. **`posix_time.{hpp,cpp}` — sleep wake-latency instrumentation.** In `posix_time.hpp`, under `#if CONFIG_PARK_DIAG`,
   declare `struct SleepDiagSnapshot { uint64_t arm_total, fire_total, drop_invalid, drop_generation, drop_unarmed,
   fire_total_wheel; uint64_t latency_hist[16]; uint64_t arm_tick, arm_ns, fire_tick, fire_ns, budget_ns; uint64_t
   task_id, generation; uint32_t fired; };` and the two accessors. In the .cpp: TU-local
   `struct SleepDiag {task_id, generation, arm_tick, arm_ns, fire_tick, fire_ns, budget_ns, fired}` array of
   `kSleepDiagSlots = 8` indexed `task_id % 8` (+ generation-validated read); aggregate counters as above;
   `g_sleep_lat_hist[16]` bucketed on `fire_tick − arm_tick` (saturating index 15). Writes: in `sleep_arm` after the
   successful arm (`:490-491`) record `arm_tick = arch::Timer::ticks()`, `arm_ns = now_ns` (the `:479` local — no new
   clock read), `fired = 0`; clear the record first. In `sleep_fire` stamp `fire_tick/fire_ns` on entry **before**
   `:587/:590/:593`, set `fired = 1`, and increment `drop_invalid`/`drop_generation`/`drop_unarmed` on the respective
   early returns. Accessors return PODs by out-parameter; no logging anywhere in this file's fast paths.
4. **`timer_wheel.{hpp,cpp}` — scan observability.** Add `#if CONFIG_PARK_DIAG` counters `g_wheel_scan_skip_count`
   (increment at the `:131-133` `try_lock` failure before `return 0`) and `g_wheel_expire_cap_count` (increment at
   `:149` when `due_count > fire_count`, i.e. the `kMaxExpirePerTick = 8` cap actually truncated a due set), plus
   `g_wheel_fire_total`. Accessor: `debug_wheel_snapshot(out)` returning those counters, `live_count` for wheel[0], and
   up to 8 `{slot_idx, expiry_ns, armed, callback_is_sleep}` tuples for armed slots. Read under the wheel lock only from
   the exhaustion dump path (task context, IRQs already governed by the caller) — if the lock cannot be taken, report
   `locked=1` and skip the slot detail (never spin).
5. **`park_lock.cpp` — per-attempt timing + `[PARK-DIAG]`.** Under `#if CONFIG_PARK_DIAG`: TU-local
   `kParkDiagAttempts = CONFIG_LOCK_PARK_MAX_ATTEMPTS` (static_assert ≤ 32 keep the array fixed at 32),
   `g_park_diag_start_tick/start_ns`, `uint16_t g_park_diag_attempt_ticks[32]`, `uint8_t g_park_diag_attempt_kind[32]`
   (0 contended / 1 acquired / 2 arm-failed), `g_park_diag_attempts`, and the ns baseline pair captured once at guard
   entry. In the ctor before the `:553` loop take the start stamp; inside the loop record `ticks() − start` into the
   attempt slot on each return kind (one store per attempt). In `note_exhaustion` (`:296`), inside the existing
   `#if defined(CONFIG_DEBUG)` block after the `:417-438` lines, emit **one** line:
   `[PARK-DIAG] site=%s elapsed_ticks=%lu elapsed_ns=%lu attempts=%lu min_t=%lu max_t=%lu avg_t_x10=%lu
   ns_per_tick_x1000=%lu sleep{id=%lu gen=%lu armed=%lu fired=%lu arm_tick=%lu fire_tick=%lu lat=%lu budget_ticks=%lu}
   wheel{live=%lu skip=%lu cap=%lu fire=%lu} disp{need_resched=%lu next_task=%lu gen=%lu sched_lock=%lu depth=%lu
   park_deny=%lx park_n=%lu park_w=%lu}`
   sourced from: park diag block; `posix_time_diag_sleep_get(holder_id, holder_gen, …)` — holder id/gen already
   resolved at `:339-355`, so call it there; `debug_wheel_snapshot()`; and the read-only dispatch triple
   `scheduler_need_resched[cpu]`, `scheduler_next_task_id[cpu]`, `scheduler_switch_generation[cpu]`,
   `Scheduler::scheduler_lock_held()`, `scheduler_lock_depth_own()`, `Scheduler::resched_park_denied_why()`
   (externs at `scheduler.hpp:1898-1929`, accessors at `:340`/`:1546`) — no `scheduler_lock_` take, no deref of
   `scheduler_save_rsp_to`. `ns_per_tick_x1000 = (elapsed_ns × TICK_HZ × 1000) / (elapsed_ticks × 1e9)` with
   `elapsed_ticks != 0` guarded (0 ⇒ print 0). Keep `park_window()` body untouched (INV-D6: bracket the call).
6. **`docs/specs/irq-preemption-contract.md`** — §4, after `:70-72`, three sentences: the park wake is instrumented by
   `[PARK-DIAG]` (`CONFIG_PARK_DIAG`, debug-only, one-shot at exhaustion), the field contract (arm/fire/wake ticks in
   the tick domain, ns in `ns_monotonic` domain), and that the line is diagnostic-only and read by no gate.
7. **Static + build gates for the instrumentation commit.** `tools/meson/build.sh` (x86_64 debug) clean;
   `tools/meson/build.sh --arch aarch64`; `tools/meson/build.sh --arch riscv64`; `make check-style` **Errors 0**;
   release build (`--build release` path via `tools/meson/build.sh` release config) to prove INV-D1 zero-residue —
   verify with `nm`/objdump that no `[PARK-DIAG]` string and no diag symbol survives in the release ELF.
   Commit message references `#647`. Then `git diff $(git merge-base main HEAD) -- <the 6 files> > audits/pending_patch.diff`
   and send it to the SIL 3 auditor (code audit is mandatory: production paths touched).
8. **Arm matrix (station + local).** Private checkout only — never the QE checkout:
   `ssh nexios-qe` → `git clone --local <QE_CHECKOUT> /home/arnold/dev647-main` → `git checkout <instrumented tip>` →
   container `nexios-dev647` (cpus=6, mem=18g, `--device /dev/kvm`, own mount, `safe.directory` guard) → builddirs
   `build/meson-park-diag` (default) and `build/meson-park-diag0` (`-Dconfig_defs=-DCONFIG_PARK_DIAG=0`), plus
   `build/meson-647-pristine` for the uninstrumented control (checkout `1c96a70e8`, separate worktree — never
   reconfigure the shared default builddir; `config_defs` persists silently).
   Arms, **interleaved**, 3 rounds each, `core_sync`: **A0** pristine · **A1** instrumented (`PARK_DIAG=1`) ·
   **A2** instrumented-knob-off (`PARK_DIAG=0`) — A2 is the observer-effect control (identical except diagnostics).
   **B1** instrumented on this Mac (TCG, non-KVM) ×3 — accelerator control; `#384` says KVM-only findings do not
   transfer, so both accelerators are reported. Per run: capture `uptime`/loadavg, the `[qemu] KVM active` line,
   then immediately copy `/tmp/jarvis-meson-<tag>/core_sync.log` to `/home/arnold/647-A<n>-r<k>.log` and record its
   `sha256`. Budget: 13.3 s local (last `core_sync` row `2026-11-29 15:11:08` 8873 ms × 1.5), ≈34 s station (22.7 s
   observed × 1.5), harness heavy-group cap 250 s (`tools/test-policy.tsv:37`).
9. **Induction arm C (only if A0/A1/A2 are green 3/3 — a green hunt is not a verdict).** Same instrumented build in a
   third builddir with `-Dconfig_defs=-DCONFIG_LOCK_PARK_MAX_ATTEMPTS=1` (`#ifndef`-guarded, no source edit), KVM ×1.
   This makes exhaustion deterministic **while the holder's 10-tick sleep is legitimately still pending**, giving the
   expected tuple (`h_state=2 BLOCKED`, `h_sleep=1`, `Δ≈2`, small `park_w`) and the baseline latency distribution
   from a run whose outcome is known. A failing arm whose tuple departs from that baseline is then attributable.
   Never edit test files to force the condition.
10. **Decision tree (thresholds pre-registered — do not re-tune after seeing data).**
    `R = ns_per_tick_x1000`; `F = fire_tick − arm_tick`; expected `F_expected = ceil(budget_ns × TICK_HZ / 1e9)`
    (=10 holder, =2 park window); `W = wake_tick − fire_tick` (wake tick = the tick whose scan sets READY).
    - **D0 clock sanity:** `R ∈ [950,1050]` on both accelerators ⇒ clock domain sane; outside on KVM only ⇒
      **tick/clock class** (`posix_time.cpp:479` ns arm vs `Timer::ticks` ISR domain; x86 ns source is TSC-derived,
      `hal/timer.cpp:360-368`/`:370+`, calibrated against a PIT under KVM). Report the measured ratio, not a verdict.
    - **D1 wheel:** `wheel.skip > 0` (the `:131-133` `try_lock` skip starves the whole scan) or `wheel.cap > 0`
      or `fire_lat_hist` mass ≥ `F_expected + 2` ⇒ **wheel/scan class** (candidate set 3).
    - **D2 fire dropped:** `fired=1` with `drop_generation`/`drop_unarmed`/`drop_invalid` > 0 ⇒ **wake-drop class** —
      name the exact gate (`posix_time.cpp:587/590/593`). `drop_unarmed` with a valid record convicts the
      arm-publish window (`:485` wheel armed before `:490` `sleep_armed = true`).
    - **D3 no fire:** `armed=1`, `fired=0`, `fire_tick=0` at the dump ⇒ **slot loss / scan-starved class** — cross-check
      `wheel.live` and the slot snapshot (armed slot present with a past `expiry_ns` ⇒ scan never ran; slot absent ⇒
      slot was recycled).
    - **D4 punctual fire, late dispatch** (`F ≈ F_expected`, `W ≫ 1`, or `h_state=READY ∧ h_in_rq=1` at the dump):
      **wake/dispatch class** — sub-classify with the tuple actually in the line: `disp.need_resched=0` ⇒ the scan did
      not run / did not publish; `need_resched=1 ∧ next_task≠holder` ⇒ candidate selection; `next_task=holder ∧ gen`
      stale/mismatched ⇒ deferred-apply deny (INV-APPLY-1, `scheduler_tick.cpp:1687-1714` path);
      `sched_lock/depth ≠ 0` ⇒ INV-PARK-2 territory; and if the record shows the scan hit
      `scheduler_tick.cpp:571 admin_absorb_wake` true while the task was not admin-parked ⇒ absorption branch.
    - **D5 fast windows** (`avg_t_x10 < 20`, i.e. < 2 ticks/attempt): **early-exit class**, `park_lock.cpp:146-147`
      resume-without-switch (the wait loop breaks on a state change it did not earn, then dequeues and resumes).
      Record it explicitly — it invalidates every nominal-tick threshold, and combined with a punctual holder wake it
      is the *only* self-consistent explanation of `Δ=33` at 32 attempts (INV-M1).
    - **Verdict mapping:** D0 ⇒ issue candidate 3 (clock); D1/D3 ⇒ candidate 1 (wheel/tick delivery);
      D2/D4 ⇒ candidate 2 (wake/absorption/generation/deferred-apply); D5 ⇒ new early-exit class.
      "No red reproduced" is **not** a verdict — report the baseline distributions and escalate to the operator (Q3).
11. **`[WARN] sched: spinlock held across reschedule` triage (in the same report).** Attribution chain, no code change:
    the test doc-block already declares it expected — `test_park_lock.cpp:139-141` ("One INV-C1 WARN from the holder's
    BLOCK transition is expected (warn-only, proves the check is live)") — and the check is **owner-id matched**
    (`scheduler_tick.cpp:1687-1701`), so only the caller's own take can trip it. Evidence to cite: exactly one
    `[PARK] held` line with `site=test_holder` per dump, the holder's `take_ord > rel_ord` (no release — `rel_tick=0`),
    and WARN count == 1 per T1/T2 run. **Verdict: expected-by-design, not a defect.** S3 follow-up only (not this
    phase's diff): `scheduler_tick.cpp:1711` `Logger::warn` prints no task id while the dmesg row (`:1707-1710`,
    SCHED+15) carries it — record as hardening.
12. **Plan-546 step-4 disposition (explicit).** Do **not** re-execute it: it was executed as the #637 Phase-1 P32 arm
    (3/3 KVM green, `report-20261201-115430-637-code.md:8`) and superseded when that value became the default
    (`nexios_config.h:1310`). Its residual value (the 16-tick margin) is now the *background* condition, and the
    deterministic substitute is step 9's arm C. State this in the #647 comment so nobody re-runs a superseded probe.
13. **Cross-arch parity statement (Phase 2 shape, recorded now).** The instrumentation is arch-neutral C++ and must
    build on `x86_64`/`aarch64`/`riscv64` (step 7). Any Phase-2 behavior fix must ship on all three arches —
    real implementation or a documented arch-equivalent — plus the `arch_aarch64`/`arch_riscv64` classes; a
    single-arch fix is out of scope and would be rejected at audit. Note in the report that only x86_64 KVM is
    measured in Phase 1 (the station has no KVM for the other arches), and that this is a measurement gap, not a
    parity claim.
14. **Evidence posting + close-out rows on #647 (same session as the runs).**
    (a) Phase-0 table (step 1); (b) the arm table — per run: arm, round, commit/tip, builddir config, accelerator/KVM
    line, loadavg, PASSED/FAILED/time, log path, sha256, verdict class; (c) the `[PARK-DIAG]` lines verbatim for every
    red and for arm C; (d) the D-tree mapping + conviction class; (e) the `[WARN]` triage verdict; (f) the audit
    report path + `DECISION: APPROVED|REJECTED`. Close-out rows: `STATUS: Waiting-QE` if the outcome needs QE
    measurement on testbed pins (e.g. a pin-shaped symptom), else `STATUS: Phase-1-complete / Phase-2 tracked` with
    the Phase-2 scope. Dispose artifacts at the end and name them in the comment **before** removal
    (`docker rm -f nexios-dev647`, `rm -rf /home/arnold/dev647-main` — task-created only; station logs
    `/home/arnold/647-*` are evidence and are kept).

## TEST STRATEGY
- **New tests:** none from dev — test files are read-only to this lane and this is a measurement phase; no stub-first
  applies. If the conviction needs a pin-shaped assertion, an explicit QE handoff note is written instead.
- **Classes to run (per-arm, one history row each — harness-automatic):**
  - `core_sync` (105) — the triage class; 3 interleaved rounds × A0/A1/A2 on station KVM + B1 ×3 local TCG.
  - `synchronization_spinlock` ×1 — proves the park/hook counter channel is untouched by the new diagnostics.
  - `posix_time` ×1 (10 tests, 715 ms × 1.5 ≈ 1.1 s) — the file whose `sleep_arm`/`sleep_fire` gained stores.
  - `core_task` ×1 only if D4 convicts the dispatch class (state-machine neighbour; 2992 ms × 1.5 ≈ 4.5 s).
  - **Not** `all`, **not** `run_all_classes.sh` (per PROMPT-dev §Test Execution Rules), no other arch classes in Phase 1.
- **Per-class timeout:** `core_sync` 13.3 s local (8873 ms × 1.5) / 34 s station (22.7 s × 1.5), heavy cap 250 s;
  `posix_time` 1.1 s (715 ms × 1.5); `synchronization_spinlock` from `src/kernel/test/synchronization-testhistory.txt`
  ×1.5 (re-read at run time; fall back to 60 s if the prefix file has no row).
- **Verdict discipline:** a green run is evidence only as a *distribution* (arm A1's `fire_lat_hist`/`R` vs A0/A2/B1);
  a red run is evidence only with its `[PARK-DIAG]` line attached. Identical binary + 3 consecutive runs + captured
  load before any flake conviction.

## SIL 3 / SAFETY RISKS
- [S1] Instrumentation perturbs the very timing under test (stores in `sleep_arm`, `sleep_fire`, `on_tick`, and per park
  attempt) — an observer effect could both mask and create latency. Mitigation: arm A2 (`CONFIG_PARK_DIAG=0`, one
  source-free switch, separate builddir) as the identical-binary-except-diagnostics control; no logging on any hot
  path (INV-D3); a red in A2 but not A1 invalidates A1's timing, not its counters.
- [S1] Labelling a real wall-clock/liveness defect as a test margin (inherited #637 S1). Mitigation: numeric decision
  tree with pre-registered thresholds (step 10), the known-outcome arm C baseline, and "no red reproduced" explicitly
  disallowed as a verdict; a D0/D1/D4 conviction forces a Phase-2 issue rather than a pin discussion.
- [S1] Convicting the wrong class from inconsistent arithmetic (INV-M1: `Δ=33` at 32 × 2-tick windows). Mitigation:
  thresholds derived from *measured* per-attempt cadence, D5 recorded as its own class, arm C gives the nominal-tick
  reference point.
- [S1] Phase 2 fix under a false verdict ⇒ bound/invariant churn in the park or dispatch path. Mitigation: Phase 1
  produces evidence only (no fix in this plan); any Phase-2 change re-enters plan→audit with cross-arch parity (step 13).
- [S2] TCB layout drift if diagnostics are parked in `TaskControlBlock`. Mitigation: INV-D2 — TU-local registries only;
  the auditor must verify no `task.hpp` hunk exists in the patch.
- [S2] KVM-only evidence does not transfer (#384) and silent TCG fallback voids an arm (`qemu_test.py:124-163`).
  Mitigation: `[qemu] KVM active` line required per station run; local TCG control arm B1 always reported alongside.
- [S2] `config_defs` persistence contaminating arms; log overwrite destroying attribution (logdir keys on checkout tag).
  Mitigation: separate builddirs per arm + grep proof of the effective define in both directions; per-run copy + sha256
  immediately after each run (INV-D8).
- [S2] Station contention / shared host. Mitigation: private checkout + private container (`nexios-dev647`), QE
  container untouched, loadavg captured per run, arms serialized.
- [S3] `Logger::warn` at `scheduler_tick.cpp:1711` omits the task id (the dmesg row has it) — attribution needs the
  `[PARK] held` site. Recorded for hardening; not in this phase's diff.
- [S3] Doc drift in `irq-preemption-contract.md` §4 if `[PARK-DIAG]` ships without the field contract (step 6 covers it).

## OPEN QUESTIONS
- **Q1 (blocks step 7's commit disposition):** keep the `[PARK-DIAG]` instrumentation permanently (DEBUG-only, precedent
  `[PARK]` dump family, Phase 2 will reuse it) or revert after measurement and re-verify a clean tip? Recommendation:
  keep; a revert costs a second full verification cycle and loses the Phase-2 instrument.
- **Q2 (blocks step 8):** is the `nexios-qe` station free for ~12 serialized KVM `core_sync` runs (+2 builds, ~45 min),
  and does the dev lane run them over `ssh`, or is this a QE handoff?
- **Q3 (blocks a green hunt's exit):** if A0/A1/A2 are all green, is the induction arm C (`MAX_ATTEMPTS=1`, KVM ×1)
  plus extended repetition (×6 KVM) authorised, or does #647 park at "not reproduced, Phase-1 instrumentation landed"?
- **Q4 (blocks Phase-2 scope):** if D4/D5 convicts a dispatch/early-exit defect, does the fix land under this S1 issue
  (second full plan→code audit chain, 3-arch) or as a new issue linked from #647?
- **Q5 (blocks step 1's completeness):** does the #637 probe checkout `db86620ce` correspond to the W1 tip the issue
  quotes, and can QE confirm whether the three `637-arm-CTL-*.log` runs had 32 or 8 attempts in their build?
  INV-M1's arithmetic needs that fact before the `Δ=33` row can be used as a baseline.
