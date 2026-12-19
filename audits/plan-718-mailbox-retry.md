# PLAN #718 - contended wake-mailbox retry

Status: r4 after audit. Proposal for audit.
Issue: #718. Branch: `fix/722-scheduler-discipline`.

## r2 AUDIT FINDINGS - RESOLUTION (r3)

r2 audit: `audits/report-20261219T181933Z-718-mailbox-retry-plan-r2.md`
(REJECTED, 2x S2 + 2x S3).

- **[S2-1] two plain RMW loads left.** RESOLVED: the conversion list is now
  complete and explicit - `scheduler_smp.cpp:130` (publish) and `:152`
  (drain) `n = __atomic_load_n(&wake_mailbox_count_[cpu], __ATOMIC_RELAXED)`
  under `wake_mailbox_lock_`, stores `:136`/`:160` RELEASE, tick probe and
  snapshot capture ACQUIRE, snapshot clear/restore atomic under the locks.
  A dedicated STEP-BY-STEP entry lists all six sites.
- **[S2-2] off-x86 `smp_sched` leg is not executable** (x86-only
  registration, #525 family off-x86 timeouts). RESOLVED: the test matrix is
  now 3-arch debug+release build/link plus `arch_aarch64`,
  `arch_riscv64`, `scheduler_core`, `core_sched` and `selftest`; the off-x86
  AP-tick execution gap is named as the #525 hole instead of being claimed.
- **[S3-1] QE stub prerequisite unreachable** (`scheduler_lock_` private).
  RESOLVED: two DEBUG-only public seams - `Scheduler::scheduler_lock_for_test()`
  and `Scheduler::mailbox_publish_for_test()` (both declared in the PUBLIC
  section of `scheduler.hpp`, before `private:`) - and the stub publishes via
  the leaf mailbox lock (legal Sched->Leaf order, no slot lock).
  `capture_percpu().mbox_count[c]` is the public observation point.
- **[S3-2] PROBLEM overstated the snapshot clear.** RESOLVED: reworded to
  "removed by a drain or by the boundary clear - the I3 sample timing does
  not distinguish them".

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
mailbox, so without a new IPI the entry waits forever. The entry was removed
without a drain count (`mb=0` while `wp-wd=1`) - by a later drain or by the
snapshot restore's boundary clear (`scheduler_snapshot.cpp`, spec §3.4.5
"pending cross-CPU wakes do not cross test boundaries"); the I3 sample
timing does not distinguish the two.

So a published wake can be stranded between a contended drain and the next
boundary clear, and the awaited task never runs. The retry below closes the
contended-drain strand; the boundary clear remains documented semantics.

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
  block); atomic count conversion at :130/:136/:152/:160; DEBUG seam
  `mailbox_publish_for_test`.
- `src/kernel/task/scheduler_snapshot.cpp` - atomic count load/store in
  capture/restore (:150/:202).
- `src/kernel/task/scheduler.hpp` - DEBUG seam `scheduler_lock_for_test()`.
- `docs/specs/per-cpu-smp.md` §3.4.5 - one sentence: a contended drain is
  retried by the owning CPU's tick.

## STEP-BY-STEP CHANGES

1. `src/kernel/task/scheduler_smp.cpp` - make every `wake_mailbox_count_`
   access atomic, all under the existing `wake_mailbox_lock_[c]`:
   - `:130` publish: `n = __atomic_load_n(&wake_mailbox_count_[cpu], __ATOMIC_RELAXED)`
   - `:136` publish: `__atomic_store_n(&wake_mailbox_count_[cpu], n + 1, __ATOMIC_RELEASE)`
   - `:152` drain: `n = __atomic_load_n(&wake_mailbox_count_[cpu], __ATOMIC_RELAXED)`
   - `:160` drain: `__atomic_store_n(&wake_mailbox_count_[cpu], n, __ATOMIC_RELEASE)`
   - `src/kernel/task/scheduler_snapshot.cpp:150` capture:
     `__atomic_load_n(..., __ATOMIC_ACQUIRE)`; `:202` clear/restore: atomic store.
2. In `ap_tick`, after the `sched_ap_arm_lost_` reconciliation and before
   `rate_monotonic_schedule()`:
   ```cpp
   if (__atomic_load_n(&wake_mailbox_count_[own], __ATOMIC_ACQUIRE) != 0)
       mailbox_drain();
   ```
3. `src/kernel/task/scheduler.hpp` - DEBUG-only test seams in the existing
   CONFIG_DEBUG section: `static sync::SpinLock &scheduler_lock_for_test()`
   returning `scheduler_lock_`.
4. `src/kernel/task/scheduler_smp.cpp` - DEBUG-only seam
   `static void mailbox_publish_for_test(uint64_t cpu, TaskControlBlock &t)`
   forwarding to `mailbox_publish` (legal Sched->Leaf order under a held
   scheduler lock).
5. Extend the §3.4.5 mailbox paragraph with the retry rule.
6. QE stub (testbed): BSP takes `scheduler_lock_for_test()`, publishes a wake
   to CPU1 with `mailbox_publish_for_test()` (leaf under Sched, legal), the
   AP's IPI drain try_lock fails and the entry stays queued (observed via the
   public `capture_percpu().mbox_count[1]`), BSP releases, AP timer tick drains
   and the task becomes READY. No `Semaphore::post`/`Notify::notify` under the
   scheduler lock (slot-lock order).

## ROLLBACK

Single `git revert`; no config or persistent state.

## TEST STRATEGY

- Local (x86_64 debug): `smp_sched` (17), then `scheduler_core`,
  `core_sched`, `ipc`, `selftest`; history rows after each run.
- Cross-arch: debug AND release build/link on x86_64, aarch64 and riscv64;
  run `arch_aarch64` and `arch_riscv64`. `smp_sched` is x86-only by
  registration, so off-x86 AP-tick execution remains the #525 hole - it is
  not claimed as covered.
- Station: `smp_sched` repeats, then the 45+45 acceptance
  (`run_718_station.sh` + `wait_station.sh 718`).
- QE stub per step 6.

## SIL 3 RISKS

- Draining in the tick could dispatch a task earlier than today: the entry was
  already published and the task already woken in the mailbox semantics; the
  drain does the same enqueue the IPI handler would.
- A contention between the AP tick drain and the AP IPI drain is serialized by
  `scheduler_lock_`/`wake_mailbox_lock_` as today.
- No unbounded work: at most MAILBOX_SLOTS entries per tick.
