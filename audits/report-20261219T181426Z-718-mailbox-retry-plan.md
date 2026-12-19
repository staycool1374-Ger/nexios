# PLAN AUDIT — #718 mailbox retry (audits/plan-718-mailbox-retry.md)

Tree: branch `fix/722-scheduler-discipline`. Read-only review; no new S1.

## FINDINGS

- [S2] plan-718-mailbox-retry.md:32,68; src/kernel/task/scheduler_smp.cpp:130,136,152,160; src/kernel/task/scheduler_snapshot.cpp:150,202 — the proposed lock-free `__atomic_load_n(&wake_mailbox_count_[own], ACQUIRE)` probes an object written by plain stores under `wake_mailbox_lock_` (publish `count = n+1`; drain `count = n`; snapshot capture/restore). WHY: violates CODING_STYLE §11.6 (all-or-nothing per index — mixed plain/atomic is UB) and on aarch64/riscv64 a plain store gives no release edge to the ACQUIRE probe, so a stale 0 can skip the retry. Fix: make every `wake_mailbox_count_` access `__atomic_*` (publish: slot writes then `__atomic_store_n(count, n+1, RELEASE)`; drain/snapshot: atomic under the existing locks; tick: ACQUIRE load), add `scheduler_snapshot.cpp` to AFFECTED FILES — or take `wake_mailbox_lock_[own]` for the probe.
- [S2] plan-718-mailbox-retry.md:80-85 — TEST STRATEGY is x86_64-only (local classes + KVM station); no aarch64/riscv64 build/link or `smp_sched` legs, no arch-neutrality statement. WHY: AGENTS.md Cross-Arch Parity rejects one-arch-scoped plans; the change sits in the AP timer-tick path invoked on all three arches (`arch/*/timer.cpp`). Add the three-arch build/link + `smp_sched` legs.
- [S3] plan-718-mailbox-retry.md:16-23 — evidence chain unreconciled: `wp=2 wd=1 mb=~0` has mb=0 while wp-wd=1; the plan asserts the entry stayed queued until "later" snapshot clear, but never states when mb was sampled. WHY: if mb=0 was sampled during the test-active poll window, the entry was already gone (drained-and-dropped/enqueue-refused) and the tick retry does not close the observed failure; the fix would then need the plan to say so/test-premise. Cite the raw I3 log + dump timing (or add a pre-fix capture showing mb=1 across the poll).
- [S3] plan-718-mailbox-retry.md:72-74 — QE stub is not constructible as written: `ap_tick` drains ONLY `sched_cpu()`'s mailbox (`own`), so a BSP-driven tick cannot drain CPU1's ring, and `mailbox_publish/drain` are private. WHY: specify a real AP target (e.g. BSP holds `scheduler_lock_` via `SchedulerLockGuard`, `sem_post` an AP-pinned waiter → mailbox+IPI drain try_lock fails; release; AP timer tick drains and RMS dispatches). Do not call private internals from CPU0.
- [S3] plan-718-mailbox-retry.md:49 — "never dropped by the drain" contradicts scheduler_smp.cpp:164-169 (stale/terminated entries are dropped by design). Reword: the retry adds no new drops. Note docs/specs/per-cpu-smp.md:131-132 already promises next-tick retry, so the code is catching up to existing spec text.

## CHECKS SUMMARY

1. Placement/context: PASS. `ap_tick` runs from the timer ISR (x86 timer.cpp:136; aarch64/riscv64 timer.cpp `on_tick`→`ap_tick`, scheduler_tick.cpp:103) with IF=0; drain after `reconcile_own_current_from_rsp()` (scheduler_smp.cpp:204, lock-free) and before `rate_monotonic_schedule()` (:206) is correct; quiesce early-return stays first.
2. Deadlock/recursion: PASS. `mailbox_drain` (:139-185) try_locks `scheduler_lock_` then takes leaf `wake_mailbox_lock_[own]` (legal Sched→Leaf order, spec :141-146); same-CPU publishers excluded by IrqGuard/publish (:128); snapshot holds global+quiesce (ap_tick try_lock fails into quiesce anyway). Body (`admin_absorb_wake`, `dequeue_ready`→`invalidate_pending_switch_to` atomic scan, `enqueue_ready`) takes no scheduler lock, no recursion, no new lock/alloc; debug logging on refusal paths is pre-existing.
3. Bounded/semantics: PASS. Loop bounded by MAILBOX_SLOTS=4 publish overflow panic (scheduler_smp.cpp:131); own CPU only (`sched_cpu()`); generation/id/magic guard intact (:164-169); no new drops.
4. Closes strand: CONDITIONAL. Same tick: drain enqueues READY, then RMS dispatches (scheduler_tick.cpp:1555-1558), so contended-drain and lost-IPI holes close within ≤1 tick; evidence timing gap (S3 above) must be resolved before claiming the observed failure is closed.
5. Files/tests/rollback/retrieval: retrieval PASS (graphify + Obsidian with dispositions); rollback PASS; affected files/tests INCOMPLETE per S2/S3 above.

## REQUIRED PLAN CHANGES

1. Atomic `wake_mailbox_count_` access in publish/drain/snapshot/tick (or locked probe) with RELEASE/ACQUIRE pairing; update AFFECTED FILES.
2. Add aarch64/riscv64 build/link + `smp_sched` leg to TEST STRATEGY; state arch-neutral code.
3. Reconcile the `mb=~0` sample timing with raw log evidence; if mb=0 during the active window, state the retry does not close it and re-scope.
4. Fix the QE stub contract (own-CPU drain, real AP tick, no private calls from BSP).
5. Correct the "never dropped" wording.

DECISION: REJECTED
