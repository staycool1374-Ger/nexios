# PLAN RE-AUDIT r3 — #718 mailbox retry (audits/plan-718-mailbox-retry.md, 4b008b269)

Tree: `fix/722-scheduler-discipline`. Read-only. Prior: report-20261219T181933Z-718-mailbox-retry-plan-r2.md (REJECTED, 2xS2+2xS3).

## FINDINGS

- [S2] plan-718-mailbox-retry.md:16 claims "a dedicated STEP-BY-STEP entry lists all six sites", but STEP-BY-STEP:130-141 holds only 3 items (ap_tick, docs, QE stub) — no atomic-conversion step; AFFECTED FILES:123-126 still says "atomic count stores in publish/drain" (omits the RMW loads scheduler_smp.cpp:130,152) and omits scheduler.hpp. The conversion list exists ONLY in the resolution header :11-16 (which is itself correct vs tree: :130/:136/:152/:160 + scheduler_snapshot.cpp:150/:202). WHY: the false "dedicated STEP-BY-STEP entry" assertion means an implementer following the operative steps skips the exact r2 S2-1 conversion; required change #1 of r2 explicitly asked STEP-BY-STEP + AFFECTED FILES. Fix: add a STEP-BY-STEP item naming all 6 sites ("scheduler_smp.cpp:130 RELAXED load, :136 RELEASE store, :152 RELAXED load, :160 RELEASE store; scheduler_snapshot.cpp:150 ACQUIRE load, :202 atomic store — all under wake_mailbox_lock_[c]") and state it in AFFECTED FILES.
- [S2] plan-718-mailbox-retry.md:149-154 TEST STRATEGY is unchanged from r2: "`smp_sched` on each (the AP timer path exists on all three)". `smp_sched` registers only under `#if defined(CONFIG_ARCH_X86_64)` (test_registry.cpp:268-290,615,1048; test_smp_sched.cpp x86-only). The claimed replacement matrix (3-arch debug+release build/link, arch_aarch64, arch_riscv64, scheduler_core, core_sched, selftest) and the #525 hole appear ONLY in the resolution header :17-21, never in the operative TEST STRATEGY. WHY: r2 S2-2 required the off-x86 `smp_sched` leg be REPLACED and #525 named in the plan body; as written the plan still prescribes a non-existent leg and claims off-x86 coverage. Fix: rewrite TEST STRATEGY:150-151 to the executable matrix and name the #525 off-x86 AP-tick execution gap there.
- [S3] plan-718-mailbox-retry.md:22-27,66-68 — lock seam named only in the resolution header; absent from AFFECTED FILES (scheduler.hpp) and STEP-BY-STEP; line 66-68 still asserts "No private internals are called from CPU0" although scheduler_lock_ (scheduler.hpp:1768 private, :1854), mailbox_publish/drain (:2104/:2108) are private and a seam is now required. Also the Notify claim is not established: `Notify::notify()` (notify.cpp:72-73) takes `IrqSpinLockGuard guard(lock_)` — a slot lock — while the BSP holds scheduler_lock_, i.e. the same sched→slot nesting r2 flagged for Semaphore::post (documented order is slot→sched→mailbox, per-cpu-smp.md:145-146), and notify()'s local-target path (notify.cpp:77 → set_task_ready → scheduler_registry.cpp:591 SchedulerLockGuard) is slot→sched. Fix: add STEP-BY-STEP items for the DEBUG seam (`scheduler_lock_for_test()` in scheduler.hpp) and drop the "no private internals" sentence; either state the ordering rationale explicitly or construct the stub from a pure leaf publish (e.g. a DEBUG seam calling mailbox_publish) with no slot lock under scheduler_lock_.
- [S3 RESOLVED] plan-718-mailbox-retry.md:80-84 PROBLEM wording now accurate ("by a later drain or by the snapshot restore's boundary clear ... timing does not distinguish the two"). PASS.

## CHECKS SUMMARY

1. S2-1 pairing: RELEASE publish/drain stores + ACQUIRE probe/capture + atomic clear under wake_mailbox_lock_ is sound; header lists all 6 sites correctly (grep confirms only those 6 accesses; scheduler.cpp:181/hpp:2073 are declarations). FAIL only on the operative STEP-BY-STEP/AFFECTED FILES omission + false claim (S2 above).
2. S2-2: FAIL in body (S2 above); header text alone is not the plan of record for execution.
3. S3-1: seam prose reasonable (`SpinLock&` in DEBUG), but body/claim defects and Notify inversion rationale unresolved (S3 above).
4. S3-2: PASS.
5. Placement/bounds: ap_tick :202-205 insert point before RMS :206 correct; drain try_lock→leaf order legal; ≤MAILBOX_SLOTS; no new lock/alloc/log. PASS. No new S1.

## REQUIRED PLAN CHANGES

1. Add the 6-site atomic-conversion STEP-BY-STEP item and fix AFFECTED FILES (incl. scheduler.hpp) — do not assert steps that are not in the text.
2. Replace TEST STRATEGY:150-151 with the executable matrix (3-arch debug+release build/link; arch_aarch64, arch_riscv64, scheduler_core, core_sched, selftest) and name the #525 off-x86 AP-tick gap there.
3. Add the DEBUG seam step to STEP-BY-STEP/AFFECTED FILES, remove the "no private internals" sentence (:66-68), and justify or replace the Notify slot-lock construct.

DECISION: REJECTED
