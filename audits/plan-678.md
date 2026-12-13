# PLAN: Move the APIC-timer re-arm after the EOI (fix #678 AP wedge, x86_64/KVM)

**Issue:** #678 `tlb_shootdown AP-witness timeouts on KVM (x86_64, -smp 2)`

## Root cause (pinned by direct experiment — 8/8 clean EOI-probe)
The AP's APIC-timer ISR re-arms the TSC-deadline **before** writing the EOI:
- `src/kernel/arch/x86_64/hal/timer.cpp` `APIC_TIMER_VECTOR` handler lambda: `ap_tick()` (AP) / `on_tick()` (BSP) then `if (APIC::is_timer_active()) APIC::timer_start();`.
- EOI written later in `handle_interrupt_c` (`kernel.cpp`) x86_64 tail (`arch::APIC::eoi()`).

Under KVM the re-arm-before-EOI order latches the timer vector in service (`ISR=224`), starving `SCHED_VECTOR 0xEC` + `SHOOTDOWN_BATCH_VECTOR 0x73` (both lower priority than 0xE0), so the AP never drains its wake mailbox and never dispatches. EOI-before-rearm probe: 8/8 clean; control ~2/3 fail.

## Retrieval artifacts (audit check 7)
- `graphify` query_graph + get_neighbors(`timer_start`, `handle_interrupt_c`) — confirmed `timer_start` callers (2 ISR sites, `smp.cpp:419`, tests); no APIC-timer-aware callee in `handle_interrupt_c` today.
- `graphify` query_graph smp_multicpu AP dispatch path (mailbox_drain / sched_ipi_handler / ap_tick / deferred apply).
- `obsidian_search_vault` "APIC timer"/"EOI" — `audits/plan-561.md` INV-2 (timer storm-exempt), INV-5 (EOI completeness); `audits/report-20260916-arch.md` S3 (one-shot steals LAPIC timer, `set_timer_oneshot` clears periodic re-arm, caller owns restore).

## AFFECTED FILES
1. `src/kernel/arch/x86_64/hal/timer.cpp` — remove the two `timer_start()` re-arm calls from the `APIC_TIMER_VECTOR` lambda (AP branch 136-139, BSP branch 143-145); leave a pointer comment that re-arm ownership moved to the ISR tail.
2. `src/kernel/kernel.cpp` — `handle_interrupt_c` x86_64 tail: immediately after `arch::APIC::eoi()` (line 2866), inside the same `if (arch::APIC::is_enabled())` block, add `if (vector == arch::APIC::APIC_TIMER_VECTOR && arch::APIC::is_timer_active()) { arch::APIC::timer_start(); }`.
3. `docs/specs/apic-tpr.md` — §3.6 "Timer paths" bullet + add **INV-TPR9** (re-arm after EOI) to §6.
4. `docs/specs/per-cpu-smp.md` — §3.4.4 tick-split bullet (shared post-EOI re-arm).
- Cross-arch: no file changes on aarch64/riscv64 (their own tick path + GIC/PLIC EOI); the edited `kernel.cpp` block is `#if defined(CONFIG_ARCH_X86_64)`, so their objects stay byte-identical (documented arch-equivalence).

## INVARIANTS
- **INV-TIMER1 (new):** exactly one periodic re-arm per delivered tick, executed **after** the EOI, own-CPU (`MSR_TSC_DEADLINE` per-LAPIC).
- **INV-TAIL-REACH:** 0xE0 is not <32, not 0x80, storm-exempt (`irq_storm.cpp:58-66`), unclaimable by IrqDelivery (`claim_slot(0xE0)<0`), never an IrqThread — so no early return at kernel.cpp:2840/:2854 can fire; the new statement adds no early return and does not raise/modify the EOI (INV-TPR7/INV-5).
- **INV-IF:** tail runs under interrupt gate (IF=0) until the asm epilogue; no nested timer between EOI and re-arm; deferred apply runs after the deadline is armed. Strict improvement: the tick cannot re-fire inside its own ISR frame.
- **INV-NOOP:** `timer_start()` no-ops when `!timer_active_`, `periodic_ns_==0`, or bus-clock periodic (`apic.cpp:462-471`) — same guards, same `periodic_ns_`, so all four modes (TSC-deadline / bus-clock / one-shot / PIT fallback) behave identically.
- **RT/ISR safety:** one inline getter + one `wrmsr`; no locks/allocation/logging/scheduler/ResourceTracker/global state.
- **EDGE one-shot:** `set_timer_oneshot()` zeroes `periodic_ns_` (`apic.cpp:411-413`), so a one-shot is not clobbered by the post-EOI re-arm (preserves the vault S3 note).
- **EDGE bus-clock/PIT/stop/snapshot/AP-bring-up:** unchanged (verified against code).
- **EDGE test seam:** `exception_dispatch_probe` is a pre-existing test-only EOI-skip hazard, not widened here.

## STEP-BY-STEP
1. timer.cpp AP branch: delete the `timer_start()` pair, keep `ap_tick()` + `return`; add comment.
2. timer.cpp BSP branch: delete the re-arm comment + `timer_start()` pair, keep `handle_irq(rip); on_tick();`.
3. kernel.cpp: add the conditional re-arm right after `eoi()`, before the PIC/TPR-restore blocks; no `return` added.
4. grep-verify: `timer_start()` from exactly three production sites (kernel.cpp tail, smp.cpp:419, timer.cpp:149 init) + tests.
5. apic-tpr.md §3.6 + INV-TPR9.
6. per-cpu-smp.md §3.4.4.
7. Formatting/compliance; no leftover instrumentation.
8. Build all three arches; aarch64/riscv64 byte-identical (objdump); `make check-style` Errors 0.
9. No test-file edits (QE-owned); counts unchanged.

## TEST STRATEGY
- **Primary:** KVM station `smp_multicpu` **>=8 consecutive runs** 22/22 (control ~2/3 fail; EOI-probe was 8/8).
- **TCG parity:** same class, dev host, 2 runs 22/22.
- **Regression:** `hal_apic`, `apic_tpr`, `lapic`, `hal_timer`, `hrt_monotonic`, `timing_core`, `smp`, `smp_bringup`, `smp_sched`, `tlb_shootdown`, `core_sched`/`scheduler_core`; then release `all` (84).
- **QE (testbed, stub-first, QE-owned):** `apic_timer_oneshot_no_periodic_resurrection` in `test_apic_timer.cpp` (one-shot fired, periodic rate did not resurrect through the new tail call).

## SIL 3 / SAFETY RISKS
- **[S1]** Tick now depends on the tail being reached for 0xE0; any future early return kills that CPU's tick. — Mitigation: INV-TAIL-REACH (four code facts), invariant written at the site + INV-TPR9, stall detector.
- **[S1]** Second `eoi()`/EOI-TPR reorder would pop wrong entry/mask next vector. — Mitigation: inserts after the existing EOI, touches nothing else; only `MSR_TSC_DEADLINE` written.
- **[S2]** One-shot clobbering. — Mitigation: `periodic_ns_==0` gate + QE stub + existing one-shot tests.
- **[S2]** Tick period drift (delta computed after EOI + handler duration). — Mitigation: sub-µs at 1 kHz; relative-over-absolute asserts; re-run hrt/timing.
- **[S2]** KVM-only trigger (TCG/CI can't see it). — Mitigation: KVM station >=8 runs is the gate; results on #678.
- **[S3]** Next-deadline latency (insert before PIC/TPR-restore). **[S3]** `ns_to_tsc_delta()` warn origin moves to kernel.cpp (no new logging). **[S3]** doc drift (steps 5-6).

## OPEN QUESTIONS
None blocking. Scope decision (recorded): the "minimum forward margin clamp" alternative hardening is **excluded** from this change (single-cause attribution); any residue after 8/8 is a filed follow-up.
