# PLAN RE-AUDIT r4 — #718 mailbox retry (audits/plan-718-mailbox-retry.md, 2644329e6)

Tree: `fix/722-scheduler-discipline`. Read-only. Prior: report-20261219T182214Z-718-mailbox-retry-plan-r3.md (REJECTED, 2xS2+1xS3).

## FINDINGS

- [S2-1 RESOLVED] STEP-BY-STEP:134-141 now lists all six sites explicitly (:130 RELAXED load, :136 RELEASE store, :152 RELAXED load, :160 RELEASE store, scheduler_snapshot.cpp:150 ACQUIRE load, :202 atomic store; all under wake_mailbox_lock_[c]). AFFECTED FILES:123-128 names scheduler_smp.cpp :130/:136/:152/:160 + snapshot :150/:202 + scheduler.hpp. Tree grep confirms those are the only six accesses (scheduler.cpp:181/hpp:2073 declarations). PASS.
- [S2-2 RESOLVED] TEST STRATEGY:169-177 now prescribes the executable matrix (x86_64 debug local classes, 3-arch debug+release build/link, arch_aarch64/arch_riscv64 runs) and names the #525 off-x86 AP-tick gap (:172-174); the nonexistent off-x86 `smp_sched` leg is gone. `smp_sched` is x86-only (test_registry.cpp:268,615,1048; test_smp_sched.cpp:31); scheduler_core/core_sched/arch_aarch64/arch_riscv64 all registered (test_registry.cpp:779,1134,1138,1220). PASS.
- [S3-1] plan-718-mailbox-retry.md:67-68 still asserts "No private internals are called from CPU0" in the r1 resolution block, now contradicted by the DEBUG seams (scheduler_lock_ private scheduler.hpp:1854; mailbox_publish private :2104). Stale, non-operative; correct or delete. (r3 required change #3 not fully applied.)
- [S3-2] plan-718-mailbox-retry.md:26 still says the stub uses "a `Notify` wake (not `Semaphore::post`) to avoid the slot-lock inversion"; stale and wrong — Notify::notify takes IrqSpinLockGuard(lock_) (notify.cpp:72-73, slot lock under sched lock). Operative step 6:156-161 no longer uses Notify and its leaf-publish-under-Sched order is legal (scheduler.hpp:1824; per-cpu-smp.md:141 scheduler_lock_ -> mailbox_lock leaf). PASS in body, stale header line should be dropped.
- [S3-3] STEP-BY-STEP:148-154 / AFFECTED FILES:128: `mailbox_publish_for_test` is a `static` Scheduler member (forwarding to private mailbox_publish) — it needs a declaration in scheduler.hpp, which AFFECTED FILES lists only for `scheduler_lock_for_test()`. Also "the existing CONFIG_DEBUG section" is ambiguous (public :1013 vs private :1951); both seams must be declared before `private:` (scheduler.hpp:1768) or QE cannot call them. Snapshot :202 store order is left unspecified ("atomic store") — say RELEASE to pair with the tick's ACQUIRE probe.
- QE stub constructibility: `capture_percpu()` is public (scheduler.hpp:1371), SchedPerCpuPod::mbox_count is a public struct field (:80); capture takes only wake_mailbox_lock_[c] leaf, safe under BSP-held scheduler_lock_. SchedulerLockGuard takes SpinLock& (scheduler_lock_guard.hpp:80). Stub is constructible once S3-3 is honored. No new S1/S2.

## CHECKS SUMMARY

1. S2-1 operative 6-site conversion + AFFECTED FILES: PASS.
2. S2-2 TEST STRATEGY executable matrix + #525 gap: PASS.
3. S3 seams / lock order / claim cleanup: seams constructible; leaf-publish-under-Sched legal; "no private internals" and Notify lines remain stale in header (S3-1/-2); seam declaration/section placement underspecified (S3-3).
4. Placement/bounds/atomicity (`ap_tick` :202-205 before RMS :206; <=MAILBOX_SLOTS; RELEASE/ACQUIRE pairing under wake_mailbox_lock_): PASS.

## REQUIRED PLAN CHANGES

None blocking (S1/S2 count = 0). Non-blocking cleanup recommended: delete/correct :26 and :67-68; add the scheduler.hpp declaration + public-section placement for both seams and name RELEASE on the snapshot :202 store.

DECISION: APPROVED
