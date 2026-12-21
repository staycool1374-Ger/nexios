# PLAN RE-AUDIT #718 — park-witness (r3) — 2026-12-20T13:01:49Z

Artifact: `audits/plan-718-park-witness.md` (r3, rewritten in full); branch `fix/722-scheduler-discipline`; HEAD `7db7ce0a9` (+ uncommitted worktree). Scope: verify the r2 S2/S3 resolutions against the tree + new S1/S2 only.

## FINDINGS

- **[S3] `arch::APIC` is not reachable from `scheduler_tick.cpp`'s include closure; the include must be named and arch-guarded.** Plan :70-73 calls `APIC::has_tsc_deadline()` / `APIC::is_timer_active()` but step 2 (:120-123) names no include, and no header in the current closure pulls `apic.hpp` (verified closure walk from `scheduler_tick.cpp`: `apic.hpp` reachable via 0 paths). `src/kernel/arch/apic.hpp:2` includes the x86_64 header UNCONDITIONALLY, so it must go INSIDE the `#if defined(CONFIG_ARCH_X86_64) && defined(CONFIG_DEBUG)` block (or `<kernel/arch/x86_64/hal/apic.hpp>` under the guard) or aarch64/riscv builds break. `arch::rdmsr`/`arch::rdtsc` ARE reachable (`msr.hpp` via `hal/percpu.hpp`, `io_impl.hpp` via `arch/io.hpp`) — no extra include needed for those.
- **[S3] `armed` encoding conflates "disarmed" with "no TSC-deadline" and is entry-sampled only.** `: : 0` in `:70-73` reads `armed=0` on a bus-clock/periodic CPU whose timer hardware-auto-rearms (`apic.cpp:389-395`), which the rule (`:89-90`) maps to candidate (a); a one-shot that expires mid-park shows `armed=1` at entry yet the rule (`:91-92`) maps `armed==1` to (c). Suggest logging `tscd=<0|1>`/`active` (or `armed` re-sampled) on the `hlt100` line (:78), and noting the entry-only sample; the rule's `:74-75` caveat ("only armed==0 is conclusive") is correct but is contradicted by the hard `armed==1 -> (c)` branch.
- **[S3] `active` is logged but unused in the rule** — if `active==0` the APIC-timer framing (a)/(c) does not apply (PIT fallback); one line in the decision rule would close it.
- **[S3] Minor factual drift.** :110-113 says the "8 other probe files" include `scheduler.hpp`, which is NOT modified per `git status`/`git diff` (7 probe files are: `io_impl.hpp`, `scheduler_debug.cpp`, `scheduler_debug_internal.hpp`, `scheduler_smp.cpp`, `scheduler_registry.cpp`, `scheduler_switch.cpp`, `scheduler_queue.cpp`); :34-35 cites bit 4 at `:1629` / bit 5 at `:1633` vs actual `if`-tests at `:1629`/`:1631-1632` (`:1630`/`:1632` are the `why |=` lines). Harmless; rollback is per-file so the count does not affect it.

No S1/S2 found. No NEW S1/S2.

## CHECKS SUMMARY

1. **PROBLEM/DESIGN vs resolution — OK.** PROBLEM `:40-46` states park is IF==1 (`sti; hlt; cli` at `scheduler_tick.cpp:1731-1733`) and the IF=0 capture is the `[HLTP]` site (`io_impl.hpp:319-328`, `scheduler_debug.cpp:489-509`); the retracted ISR-park / "between cli and sti" claim is gone. Gate claim verified: `resched_park_gate_base` bit 4 `:1630` (`isr_context_park_denied(entry_if)`), bit 5 `:1632` (`!entry_if && !in_syscall_trap_level()`), lock-park admission `global_state.cpp:1857-1867` requires `(isr_nesting_own()==0 || in_syscall_trap_level()) && interrupts_enabled()`.
2. **Debounced rule — OK.** Operative DESIGN `:82-95`: stall = same park open (hlt100 n>=100, no exit); `isr>0` tripwire, `isr==0&&lk>0` (b), `isr==0&&lk==0&&armed==0` (a), `armed==1` (c)+HMP, no park open -> (c) via HMP. Discriminates (a)/(b)/(c) — see S3 on entry-only `armed`/`active`.
3. **Timer field — OK with S3.** `has_tsc_deadline()`-gated `rdmsr(0x6E0)` + `> arch::rdtsc()` (`apic.hpp:53`, `msr_impl.hpp:45`, `io_impl.hpp:332`); `active = APIC::is_timer_active()` (`apic.hpp:23`). Disarm path REAL: `apic.cpp:413` zeroes `periodic_ns_`, `timer_start()` no-ops at `apic.cpp:464`, rearm is the ISR tail `timer.cpp:137-138,144-145`; `Timer::oneshot` → `set_timer_oneshot` `timer.cpp:393-394`. APIC include missing — S3.
4. **Rollback — OK.** Step 1 copies `scheduler_tick.cpp` before editing (:118-119); step 6 copies back (:130-132). Current uncommitted I2 hunks (`:92-93` `smp_phase(1)`/`g_bsp_tick_seq`, `:1332` `smp_phase(2)`, `:1569` `smp_phase(9)`) are inside the snapshot and restored byte-identically; the 7 other modified probe files and non-probe files are never touched. No `git diff`/`apply -R` left.
5. **Guards/bound/INV-P5 — OK.** `CONFIG_ARCH_X86_64 && CONFIG_DEBUG` on helper def AND call sites (:63-65, :120-123) — minor include-guard caveat in S3-1. Bound 1+5+1 lines/park matches the three emission points; hlt100 printed after `arch::cli()` (`:1733` → `park_trace_hlt_iter` `:1736`) and the exit line after the loop, never between `sti` and `hlt` — INV-P5 preserved.

## REQUIRED PLAN CHANGES

1. Step 2: name the APIC include (`<kernel/arch/apic.hpp>` inside the `#if defined(CONFIG_ARCH_X86_64) && defined(CONFIG_DEBUG)` block, since that header is not arch-guarded).
2. Encode `tscd`/`active` (or re-sample `armed` at the stall) on the `hlt100` line so `armed==1` is not read as a stale entry sample; state the entry-only sample in the rule.
3. Note `active==0` as "APIC timer not the tick source" in the decision rule; fix the 7-vs-8 file count and the `:1629/:1633` line cites (optional).

DECISION: APPROVED
