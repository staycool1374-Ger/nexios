# PLAN AUDIT — #718 BSP-tick-stopped (audits/plan-718-bsp-tick.md)
20261219T100846Z · read-only · scope: five claims + I2 instrument vs tree

## CHECKS SUMMARY
- C1 evidence anchoring: CONSISTENT. x86 lambda re-arms AFTER on_tick (timer.cpp:141-145), EOI in tail (kernel.cpp:2868-2873), ticks_++ in handle_irq (timer.cpp:191-194), AP branch re-arms at :137-138 and never calls handle_irq. A non-returning IF=0 handler explains tk frozen at 2968 while ap_tick_seq advances. Anchors prove ordering, not unreachability — reachability rests on I1 evidence (cited), which is consistent.
- C2 F3 parity: CONSISTENT. aa64 timer.cpp:104-118 and rv64 timer.cpp:119-133 re-arm in handle_irq BEFORE on_tick; x86 re-arms after; F3 moves one timer_start per branch (no double-arm/lost tick on healthy path); EOI stays at tail.
- C3 F1/F2 bounds: bound = CONFIG_MAX_TASKS correct for acyclic lists (edf_peek_valid_own precedent, scheduler_queue.cpp:235); INV-APPLY/INV-CLR untouched. Fail-closed rescue incomplete — see S2-1.
- C4 F4 clock: ABI 0/1/2/3, thresholds (global_state.cpp:508-509), force bit, fail-closed panic unchanged; counter monotonic/per-CPU. "Never weakened / same-rate" false off x86 — see S2-2.
- C5 F5/F6: F5 matches landed 2b1210f03 pattern (holder-side IrqSpinLockGuard, lock_irq_atomic no-hook, no rank change: irq_spinlock_guard.hpp:19-25, spinlock.hpp:90-117). F6 evidence-gated at step 8 (re-plan on trap/ISR IF=0). OK.
- I2: genuinely non-blocking — one atomic index + plain stores, phase markers single stores, dump one-shot/bounded (<=2 KB) via direct debugcon/serial at lock-free AP point after ap_tick returns (depth 0), never Logger/UART under lock, no host debugger. Triggers safe. OK.

## FINDINGS
[S2-1] F1 fail-closed nuke can strand AP-owned EDF tasks. scheduler_queue.cpp:85 edf_insert_irq_off targets edf_ready_[cpu], but plan (line 101/140/154) guarantees rescue only via "tick sweep next tick". The stranded-READY sweep is BSP-only: scheduler_tick.cpp:99-105 sends APs to ap_tick() and returns, and the sweep at :651-741 sits in the BSP-only body; no per-tick owner-side rescue exists for CPU1 (only the snapshot/restore path, scheduler_snapshot.cpp:101-126). An EDF cycle nuked on CPU1 leaves the TCB READY+unqueued with no dispatcher (next_task -> edf_peek_valid_own returns null), permanently stranded. WHY: violates "never strand a task" in claim 3; mitigation is only valid for BSP-owned chains.

[S2-2] F4 "gate strengthened, never weakened / same-rate 1 kHz" is false on multi-core aarch64/riscv64. global_state.cpp:1365 currently reads arch::Timer::ticks(); on aa64 (timer.cpp:104-118) and rv64 (timer.cpp:119-133) handle_irq increments the SHARED ticks_ on every CPU, and APs arm local timers (aa64 smp.cpp:473/496, rv64 smp.cpp:546/589). Switching the streak clock to s_cpu_timer_ticks[cpu] makes kApplyDeferFailClosedTicks=8 measure 8 local ticks instead of 8 aggregate ticks — i.e. the fail-closed wall-clock threshold grows ~N× with CPU count. WHY: contradicts claim 4 and INV-GATE-CLOCK-1 ("never weakened", line 124/174); a safety gate silently loosens on non-x86 SMP.

## REQUIRED PLAN CHANGES
1. S2-1: add an owner-side stranded-READY rescue reachable on the AP path (or in restore_preempted_current/mailbox_drain before next_task), or explicitly scope the nuke-rescue guarantee to BSP and define CPU1 handling. Add an SMP QE test (extend test 1) asserting a CPU1 cyclic-chain nuke is rescued without BSP on_tick.
2. S2-2: either retain arch::Timer::ticks() as the streak clock on aa64/rv64 (per-CPU clock on x86 only), or document/justify that the gate becomes N× looser on non-x86 SMP and amend INV-GATE-CLOCK-1 and the S1 mitigation (line 174, "same-rate"). Add a cross-arch rate check.

DECISION: REJECTED
