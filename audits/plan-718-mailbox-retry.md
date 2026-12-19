# PLAN #718 - contended wake-mailbox retry

Status: r2 after audit. Proposal for audit.
Issue: #718. Branch: `fix/722-scheduler-discipline`.

## RETRIEVAL ARTIFACTS

- graphify query "AP IPI wake mailbox poll_until AP not running task starvation
  ap_tick" - used: `mailbox_drain`, `ap_tick`, `set_task_ready`, `find_task`,
  per-CPU `apic.hpp`/`gic.hpp`; ignored generic `types.hpp`/`io.hpp` noise.
- Obsidian (`jarvis`) "mailbox wake IPI drain" - 0 matches; prior #718 plans are
  the vault-side context.

## r1 AUDIT FINDINGS - RESOLUTION (r2)

r1 audit: `audits/report-20261219T181426Z-718-mailbox-retry-plan.md`
(REJECTED, 2x S2 + 3x S3).

- **[S2-1] lock-free probe over plain stores (§11.6 / weak-arch).**
  RESOLVED: `wake_mailbox_count_` becomes an all-atomic object: RELEASE store
  on publish (`scheduler_smp.cpp:136`) and drain (`:160`), ACQUIRE loads for
  the tick probe and the snapshot capture (`scheduler_snapshot.cpp:150`),
  atomic stores for the snapshot clear/restore (`:202`). The existing
  `wake_mailbox_lock_` still protects the slot array; the count is the
  published index with RELEASE/ACQUIRE pairing.
- **[S2-2] x86-only test strategy.** RESOLVED: adds aarch64/riscv64
  build+link and an `smp_sched` leg on each arch (the AP timer path exists on
  all three; the code is arch-neutral C++).
- **[S3-1] evidence timing unreconciled.** ACKNOWLEDGED: the `mb=~0` sample
  comes from the periodic I3 dump; if the entry had already been removed by
  the boundary clear before the dump, the retry does **not** close that
  observed failure. The retry closes the contended-drain / lost-IPI strand
  (the entry remains queued while `wp-wd>0`). Acceptance for this slice is
  therefore: a post-fix capture shows either `wp-wd==0` or `mb>0` no longer
  persists, and the boundary-clear strand stays with the #706 test-premise
  family.
- **[S3-2] QE stub not constructible.** RESOLVED: the stub drives a real AP
  target: the BSP holds `scheduler_lock_` via `SchedulerLockGuard`, an
  AP-pinned waiter is posted (mailbox publish + IPI), the AP's drain
  try_lock fails and the entry stays queued, the BSP releases, and the AP
  timer tick drains and dispatches. No private internals are called from
  CPU0.
- **[S3-3] "never dropped" wording.** RESOLVED: the retry adds no new drops;
  the stale/terminated drop by the generation guard is unchanged
  (`scheduler_smp.cpp:164-169`). `per-cpu-smp.md:131-132` already promises a
  next-tick retry - the code catches up to existing spec text.

## PROBLEM (evidence)

I3 capture on the KVM station (`smp_sched`, `smp_sched_ipi_wake` poll timeout):
`[C1] wp=2 wd=1 mb=~0` - one wake was published to the AP, the AP's IPI
handler ran `mailbox_drain`, which **skips on `scheduler_lock_.try_lock()`
contention** and leaves the entry queued; `ap_tick` never drains the
mailbox, so without a new IPI the entry waits forever. The queued entry was
later removed without a drain count (`mb=0` while `wp-wd=1`) - the snapshot
restore clears the mailbox by design (`scheduler_snapshot.cpp`, spec
§3.4.5 "pending cross-CPU wakes do not cross test boundaries").

So a published wake can be stranded between a contended drain and the next
boundary clear, and the awaited task never runs.

## DESIGN

1. **AP tick retries its own mailbox.** In `Scheduler::ap_tick()` (after the
   #706 current reconciliation, before `rate_monotonic_schedule()`), if this
   CPU's `wake_mailbox_count_[own]` is non-zero
   (`__atomic_load_n(..., __ATOMIC_ACQUIRE)`), call `mailbox_drain()`. The
   count becomes all-atomic (RELEASE store on publish/drain, ACQUIRE loads)
   so the probe is well defined on weak arches. `mailbox_drain` already try-locks the scheduler lock and
   returns on contention - so a contended drain is simply retried on the next
   tick (1 kHz), bounded by `MAILBOX_SLOTS` (=4) entries per call.
2. **Do not change the boundary clear.** A snapshot restore dropping queued
   wakes is the documented semantics; carrying them would target a rewound
   world. The plan only removes the "stranded until next IPI" window.
3. **No re-send from the publisher**: the publisher already sent an IPI; the
   receiver retries. Sending again from `mailbox_publish` would need to know
   the drain failed and would add an IPI per publish.

## INVARIANTS & CONCURRENCY BOUNDARIES

- `INV-SCHED-LOCK-BOUND`: the drain is bounded (<= MAILBOX_SLOTS), uses the
  existing `try_lock` (never blocks), and takes the existing leaf
  `wake_mailbox_lock_` under the scheduler lock (legal Sched->Leaf order).
- Mailbox semantics (`per-cpu-smp.md` §3.4.5) unchanged: entries are drained
  by the owning CPU only and generation-guarded; the retry adds no new drops
  (the stale/terminated drop stays).
- The AP tick already runs in ISR context (IF=0); no new IRQ-off region beyond
  the existing drain scope.
- No new lock, no allocation, no logging.
- The #706 `reconcile_own_current_from_rsp()` stays first; the drain runs on
  its own scheduler-lock try/take cycle before RMS's.

## AFFECTED FILES

- `src/kernel/task/scheduler_smp.cpp` - `ap_tick` retry call (one guarded
  block) + atomic count stores in publish/drain.
- `src/kernel/task/scheduler_snapshot.cpp` - atomic count load/store in
  capture/restore.
- `docs/specs/per-cpu-smp.md` §3.4.5 - one sentence: a contended drain is
  retried by the owning CPU's tick.

## STEP-BY-STEP CHANGES

1. In `ap_tick`, after the `sched_ap_arm_lost_` reconciliation and before
   `rate_monotonic_schedule()`:
   ```cpp
   if (__atomic_load_n(&wake_mailbox_count_[own], __ATOMIC_ACQUIRE) != 0)
       mailbox_drain();
   ```
2. Extend the §3.4.5 mailbox paragraph with the retry rule.
3. QE stub (testbed): publish a wake while the scheduler lock is held on the
   target CPU, assert the entry stays queued, release, tick, assert it is
   drained and the task READY.

## ROLLBACK

Single `git revert`; no config or persistent state.

## TEST STRATEGY

- Local: `smp_sched` (17), then `core_sched`, `ipc`, `selftest`; history rows.
- Cross-arch: build+link x86_64/aarch64/riscv64, `smp_sched` on each (the AP
  timer path exists on all three; the code is arch-neutral C++).
- Station: `smp_sched` repeats, then the 45+45 acceptance
  (`run_718_station.sh` + `wait_station.sh 718`).
- QE stub per step 3.

## SIL 3 RISKS

- Draining in the tick could dispatch a task earlier than today: the entry was
  already published and the task already woken in the mailbox semantics; the
  drain does the same enqueue the IPI handler would.
- A contention between the AP tick drain and the AP IPI drain is serialized by
  `scheduler_lock_`/`wake_mailbox_lock_` as today.
- No unbounded work: at most MAILBOX_SLOTS entries per tick.
