# PLAN RE-AUDIT r3 — #718 AP-progress instrument I3 (audits/plan-718-ap-starve.md r3, 62ce397cc)
20261219T130121Z · read-only · verified against tree on fix/722-scheduler-discipline (62ce397cc)

## CHECKS SUMMARY
- 1 / S2-1 — FAIL (resolution is narrative-only). Counter definition itself is sound: `switch_to_task` is the single dispatch publisher (scheduler_switch.cpp:1266,463), `is_idle_task` (scheduler.hpp:1582-1590) is a cheap noexcept 8-entry read safe under lock. BUT r2's REQUIRED awaited-task trigger was NOT adopted (plan:46-50,113-114) — r3 reverted to "ap_dispatch_seq unchanged", which r2 already found fails when a non-idle task is dispatched each tick; awaited task is only recorded, never used in the trigger. Operative STEP-BY-STEP is stale (see S2-1).
- 2 / S2-2 — PASS (gate). Removing `!scheduler_lock_held()` is correct for a read-only dump: the global word may be BSP-held while the AP's own depth is 0; a port write takes no scheduler lock. Output choice matches approved I2 precedent (ipc_sched_trace.hpp:43-54; qemu_debugcon.hpp:45-79 lock-free outb; non-x86 -> Serial::puts). Caveat: latch sits at the LOCKED site (plan:115), so a BSP-wedged shape still yields no dump — acceptable only because plan:82-83 says this shape keeps serial/forward progress.
- 3 / S3-1 — PARTIAL/S3. 8 summaries + 4 records = 12 lines plausibly fits 2 KB debugcon, but "hard cap 1 KB on Serial" has no arithmetic or truncation mechanism; ~85 B/line x 12 ~= 1.0 KB is at/over the bound (baud-paced ~87 us/B, qemu_debugcon.hpp:27). Residual of r2 S3-1.
- 4 / S3-2 — PASS for debug-only use. Increment sites now specified (plan:107-110); ACQUIRE counter reads adequate for a debug trigger. `mailbox_pending` ACQUIRE-load of a lock-guarded plain u64 (scheduler_smp.cpp:130/136/152/160) is technically racy but tolerable debug-only; residual S3 at most.

## FINDINGS
[S2-1] plan-718-ap-starve.md:3,46-50,111-114,148,150,154-155 — r3 edits landed only in the RESOLUTION/INSTRUMENT narrative; the header status ("r2"), the record struct ("12 fields"), the `ap_starve_record(uint64_t dispatched)` signature, and STEP 3's `ap_starve_record(selected ? 1 : 0)` / "selected is whether this tick armed/selected a task" are untouched from r1/r2. WHY: `selected` is exactly the r2-REJECTED undefined variable (RMS returns void, scheduler_tick.cpp:1316-1329 has no such value); an implementer following STEP-BY-STEP reproduces the rejected design and a 12-field record, while the 16-field list at plan:103-106 is never wired to code. Additionally the trigger still keys on "no dispatch", not r2's mandated "awaited g_ap_ipi.task_id not done over a 500-tick window", so a starved-but-other-tasks-dispatched AP (ap_dispatch_seq advancing) stays silent — r1 S2-1's discrimination hole reopened. Reintroduces S2.

No S1 introduced by the r3 edits.

## REQUIRED PLAN CHANGES
1. Propagate r3 into the operative sections: header status -> r3, struct -> 16 fields, drop `selected`/`dispatched` arg; make `ap_starve_record` consume I3's per-CPU counters and have STEP 3/4 call it with i3_tick_seq/ap_dispatch_seq state. Delete the stale 12-field/`selected` text.
2. Adopt r2's required trigger (b): fire while `is_test_active() && (mailbox_pending>0 || awaited g_ap_ipi.task_id not complete over a 500-tick window)`; do not rely on `ap_dispatch_seq` unchanged alone.
3. Declare the concrete per-line byte budget for CONFIG_MAX_CPUS=8 and an explicit truncation/cap-enforcement step for the 1 KB Serial dump.
4. Give `mailbox_pending` an atomic (or naturally-aligned documented) write on the publisher side, or explicitly scope the ACQUIRE read as debug-only tolerance.

DECISION: REJECTED
