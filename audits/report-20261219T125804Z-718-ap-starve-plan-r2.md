# PLAN RE-AUDIT r2 — #718 AP-progress instrument I3 (audits/plan-718-ap-starve.md r2)
20261219T125804Z · read-only · verified against tree on fix/722-scheduler-discipline (1e72adcc5)

## CHECKS SUMMARY
- S2-1 PARTIAL/FAIL: the `mailbox_pending>0` shape fires, but trigger (b)'s "no AP dispatch in window" rests on an undefined `selected`/`ap_dispatch_seq`; RMS is void and no per-CPU dispatch seq exists. r1's "other task dispatched each tick" hole remains.
- S2-2 FAIL: the dump points are lock-free in code, but the mandated `!scheduler_lock_held()` is a GLOBAL lock word; the target shape has the BSP wedged holding it, so the AP dump is gated off and the BSP never reaches its tail.
- S2-3 PASS: qemu_debugcon.hpp:55-70 `write`→`putc` is a no-op off x86_64; plan gates x86 test→debugcon, aa64/rv64→Serial at the lock-free point. No UART/Logger path under the lock in r2 text.
- S3-1 PARTIAL: ACQUIRE + before/after index equality + atomic-exchange single winner are sound (ABA-wrap residual is debug-only); the size cap arithmetic is wrong.
- S3-2 PASS: history-row step present (plan:125-126); rollback lists exactly the 4 AFFECTED FILES (127-130 vs 94-98).

## FINDINGS
[S2-1] plan-718-ap-starve.md:74-83,115-118; src/kernel/task/scheduler.hpp:2065; src/kernel/task/scheduler_tick.cpp:1316,1536,1555-1558 — `selected` has no source: RMS returns void, `next_task()` (:1536) may be idle and the actual switch (:1555-1558) is gated; the tree has no per-CPU dispatch seq and `ap_tick_seq` is only named in the unlanded I2 plan (plan-718-bsp-tick.md:70). WHY: if idle/non-switch counts as a dispatch, `ap_dispatch_seq` advances every tick, so "ap_tick_seq advanced without an AP dispatch" and streak-64 both stay dormant when the awaited task is BLOCKED with an empty mailbox — r1 S2-1's discrimination hole is not closed. Step 1 also declares "12 fields" but lists 16.

[S2-2] plan-718-ap-starve.md:22-24,84-86; src/kernel/task/scheduler.hpp:363-365; src/kernel/sync/spinlock.hpp:159-161 — `scheduler_lock_held()` loads the GLOBAL `locked_` word, not this CPU's take depth. WHY: in the target failure (plan-718-bsp-tick.md:28; I1: BSP wedged holding scheduler_lock_, AP mailbox=1) `!scheduler_lock_held()` is false at the AP's post-`ap_tick` dump point, while the BSP handler never returns to its tail dump — the instrument is silent in the exact case I3 must capture. New S2 introduced by r2.

[S3-1] plan-718-ap-starve.md:86; src/kernel/nexios_config.h:64; src/kernel/arch/x86_64/serial.cpp:120-123 — "8 records/CPU (32 max, <=2 KB)" assumes 4 CPUs; CONFIG_MAX_CPUS=8 gives 64 records × 16 fields, far over 2 KB. WHY: on aarch64/riscv64 this is baud-paced Serial (~87 us/byte) ≈ >1 s from the lock-free point, perturbing the 2000 ms poll; the stated bound is false.

[S3-2] plan-718-ap-starve.md:78-79,115-118 — `mailbox_pending` reads `wake_mailbox_count_[cpu]` (plain u64 guarded by wake_mailbox_lock_, scheduler_smp.cpp:130/136/152/160) cross-CPU with no ACQUIRE/lock, and step 1 declares no storage/increment sites for the three new seq counters. Torn trigger decisions are possible (debug-only).

## REQUIRED PLAN CHANGES
1. Define `selected`/`ap_dispatch_seq` at the real dispatch site (scheduler_tick.cpp:1555-1558) and an I3-owned per-CPU `ap_tick_seq`; make trigger (b) fire on `is_test_active() && (mailbox_pending>0 || awaited g_ap_ipi.task_id not done over a 500-tick window)` rather than "no dispatch"; add awaited-task id/state; correct 12→16 fields.
2. Remove `!scheduler_lock_held()` from the AP dump gate (keep `scheduler_lock_depth_own()==0`), or add an explicit global-lock-stuck escape; keep the dump lock-free and never route UART/Logger through the locked site.
3. Recompute the cap for CONFIG_MAX_CPUS=8 (<=2 KB) and bound the Serial output on aarch64/riscv64.
4. Declare the per-CPU seq counters atomic with ACQUIRE reads; retain the before/after index equality and atomic-exchange single winner.

DECISION: REJECTED
