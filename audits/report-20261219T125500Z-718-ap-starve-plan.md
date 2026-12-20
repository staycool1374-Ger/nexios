# PLAN AUDIT — #718 AP-progress instrument I3 (audits/plan-718-ap-starve.md)
20261219T125500Z · read-only · verified against tree on fix/722-scheduler-discipline

## CHECKS SUMMARY
- Q1 discrimination: FAIL. The streak-64 trigger cannot fire for two of its own hypothesis branches, and the fields omit the awaited task + IPI receipt.
- Q2 dump safety: FAIL. No lock-free dump point is specified; `Serial::puts` fallback is blocking UART under a potentially held scheduler_lock_.
- Q3 ring/rollback: PARTIAL. Own-ring + release index is sound for the writer; rollback lists exact 4 files and is complete; dump reads foreign rings without ACQUIRE.
- Q4 invariants: reads-only claim holds, but INV-SCHED-LOCK-BOUND is at risk (see S2-2).
- Q5 cross-arch: FAIL. `QemuDebugcon::putc` is a no-op on non-x86_64, so test-mode dumps are silent on aarch64/riscv64.
- Retrieval artifacts (lines 7-15) present with dispositions; rollback (56-63,89,93) exact; test strategy (95-100) lacks mandatory per-prefix history rows.

## FINDINGS
[S2-1] plan-718-ap-starve.md:48-49,79-82 + src/kernel/test/test_smp_sched.cpp:329-339 — trigger is orthogonal to the lost-wake/IPI/mailbox branches. WHY: streak increments only when `rq_own().has_ready()`/EDF head non-null AND no dispatch selected; when the awaited AP task is BLOCKED and never woken (the exact shape at test_smp_sched.cpp:336-339), there is no ready work so streak stays 0 and no dump ever fires; if a different task is dispatched each tick the streak resets for the same reason. The 12 fields record `current_id/current_state` (the *running* task), not `g_ap_ipi.task_id`'s state, and carry no IPI-receipt counter, so even a fired dump cannot attribute a lost wake or undelivered IPI. Instrument cannot discriminate its own H3.

[S2-2] plan-718-ap-starve.md:42-44,52,68,85-87 — dump point undefined/unsafe under the lock. WHY: records are explicitly taken "while the scheduler lock is held" and the streak/latch/dump live in the same `ap_starve_record` call; INV-SCHED-LOCK-BOUND (docs/specs/scheduler.md:118) forbids any wire/port/serial I/O while owning a take, regardless of IF. The `else Serial::puts` path is baud-paced (~87 us/byte, qemu_debugcon.hpp:26-33). The I2 precedent dumps only at a lock-free AP point after `ap_tick` returns, depth 0 (report-20261219T100846Z-718-bsp-tick-plan.md:10); I3 is weaker. `ap_tick` after RMS (scheduler_smp.cpp:206) is lock-free, but the plan never states the dump is deferred there.

[S2-3] src/kernel/arch/qemu_debugcon.hpp:56-62 + plan-718-ap-starve.md:52,75 — silent off x86. WHY: `QemuDebugcon::write` reduces to no-op `putc` on aarch64/riscv64; with `is_test_active()` true the plan always selects it, so non-x86 test builds emit no dump at all, contradicting the asserted debug/release and cross-arch parity. I2 gated explicitly: debugcon on x86 test build, `Serial::puts` on other arches.

[S3-1] plan-718-ap-starve.md:50 — dump reads all CPUs' rings from the triggering CPU with no ACQUIRE/seqlock; 12-field records can tear while other CPUs write, and two simultaneous streak-64 latches can interleave wire output. No size cap is given (I2 capped <=2 KB).

[S3-2] plan-718-ap-starve.md:95-100 — station repeats via `qemu_test.py --class smp_sched` incur the mandatory per-prefix `smp-testhistory.txt` row per run (AGENTS.md); the plan omits it.

## REQUIRED PLAN CHANGES
1. Add an independent dump trigger not gated on ready-work/no-dispatch (e.g. one-shot dump when the test poll fails, or periodic while `is_test_active && (mailbox_pending>0 || ap_tick_seq advancing)`), and add awaited-task id/state plus an IPI-receipt count to the record fields.
2. Specify the dump runs only with `scheduler_lock_depth_own()==0 && !scheduler_lock_held()` (deferred latch, emitted after `ap_tick`/RMS returns), never from the locked record site; drop `Serial::puts` from any lock-held path.
3. Gate output by arch like I2 (x86 test → debugcon; aarch64/riscv64 → raw Serial), cap dump size, use ACQUIRE index reads/seqlock for foreign rings, single-winner latch.
4. Add the per-prefix history-row step to the test strategy and paste the exact four-file rollback list in step 6.

DECISION: REJECTED
