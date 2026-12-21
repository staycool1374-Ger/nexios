# PLAN RE-AUDIT r2 — #718 mailbox retry (audits/plan-718-mailbox-retry.md, fdb23588a)

Tree: `fix/722-scheduler-discipline`. Read-only. Prior: report-20261219T181426Z (REJECTED, 2xS2+3xS3).

## FINDINGS

- [S2] plan-718-mailbox-retry.md:20-25,95-98,104-109 vs scheduler_smp.cpp:130,152 — the all-atomic conversion enumerates only the stores (:136 publish, :160 drain), the probe, and snapshot :150/:202; the two RMW loads `uint64_t n = wake_mailbox_count_[cpu]` at scheduler_smp.cpp:130 (publish) and :152 (drain) stay plain. WHY: still mixed plain/atomic on the same index racing the lock-free ACQUIRE probe — CODING_STYLE §11.6 all-or-nothing (the exact r1 S2-1). AFFECTED FILES says "atomic count stores in publish/drain"; STEP-BY-STEP has no conversion step. Fix: all accesses via `__atomic_load_n(..., RELAXED)` (under wake_mailbox_lock_) / `__atomic_store_n(..., RELEASE)`; list :130/:152 explicitly.
- [S2] plan-718-mailbox-retry.md:26-28,122-123 — "smp_sched leg on each arch" is not executable: `smp_sched` is registered only under `#if defined(CONFIG_ARCH_X86_64)` (test_registry.cpp:268-290,608-630,1041-1065; test_smp_sched.cpp:31-1302 is x86-only), test-policy.tsv has no off-x86 entry, and STATE.md:7 records off-x86 `smp_sched` TIMEOUT on baseline 3/3 (#525 family). WHY: r1 S2-2 unresolved by a leg that does not exist / hangs; claimed 3-arch execution evidence cannot be produced. Fix: 3-arch debug+release build/link plus `arch_aarch64`/`arch_riscv64`, `scheduler_core`, `core_sched`, `selftest`, and name the off-x86 AP-tick execution gap as the #525 hole (or scope the registration prerequisite in).
- [S3] plan-718-mailbox-retry.md:37-42,111-113 — QE stub still names an unreachable prerequisite: `scheduler_lock_` is private (scheduler.hpp:1768/1854) with no accessor, so a testbed test cannot build `SchedulerLockGuard(scheduler_lock_)` (only `scheduler_lock_held()` bool :379 and extern `scheduler_lock_depth[]` are visible). Also `Semaphore::post()` (semaphore.cpp:324-328) takes the sem slot lock while scheduler_lock_ is held, inverting spec order slot→sched→mailbox (per-cpu-smp.md:145-146; slot lock is Unranked so no checker trip). Observation is constructible: `Scheduler::capture_percpu` is public (scheduler.hpp:1371), `out.mbox_count[c]` read under wake_mailbox_lock_. Fix: name a DEBUG-only test seam for the lock (or alternative real-AP contention construction) instead of "no private internals are called from CPU0".
- [S3] plan-718-mailbox-retry.md:54-57 — PROBLEM still states as fact that the entry "was later removed ... snapshot restore clears the mailbox by design", while :29-36 admit the sample timing is unknown. Reword to "removed by drain or boundary clear — timing unknown".

## CHECKS SUMMARY

1. S2-1 pairing: RELEASE publish/drain stores + ACQUIRE probe/snapshot capture + atomic snapshot clear under wake_mailbox_lock_ is sound (drain re-locks the leaf before reading slots) — but access-site coverage INCOMPLETE (S2 above).
2. S2-2: 3-arch build+link and arch-neutral-code statement added; off-x86 `smp_sched` leg false (S2 above).
3. S3-1: re-scope honest — retry closes contended-drain/lost-IPI strand, boundary clear stays #706; per-cpu-smp.md:130-133 already promises next-tick retry. PASS.
4. S3-2: recipe matches prior guidance but lock handle unreachable from tests — partially open (S3 above).
5. S3-3: wording corrected (:43-46, :85-86 "adds no new drops"); stale/terminated drop unchanged (scheduler_smp.cpp:163-169). PASS.
6. Placement/deadlock/bounds: ap_tick insert after reconcile (:202-205) before RMS (:206) correct; drain try_lock then leaf (Sched→Leaf legal); ≤MAILBOX_SLOTS; no new lock/alloc/log. PASS.
7. Retrieval artifacts present (:6-12); rollback single revert; docs target §3.4.5 correct. PASS. No new S1.

## REQUIRED PLAN CHANGES

1. Convert plain count loads scheduler_smp.cpp:130 and :152 to atomic (RELAXED under lock) and state the complete access-site list in STEP-BY-STEP + AFFECTED FILES.
2. Replace the off-x86 `smp_sched` leg with executable legs (3-arch debug+release build/link; `arch_aarch64`/`arch_riscv64`, `scheduler_core`, `core_sched`, `selftest`) and name the #525 off-x86 AP-tick execution hole explicitly.
3. Fix the QE stub prerequisite: name the lock seam (DEBUG accessor) or another real-AP contention construction; drop the "no private internals" claim if a seam is added.
4. Reword PROBLEM :54-57 to match the acknowledged timing uncertainty.

DECISION: REJECTED
