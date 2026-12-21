# PLAN RE-AUDIT (r2) — #718 hlt caller probe (audits/plan-718-hlt-probe.md)

Prior: audits/report-20261219T225752Z-718-hlt-probe-plan.md (REJECTED, 3x S2 + 4x S3).

## FINDINGS

- [S3] plan-718-hlt-probe.md:77-81,114 — the forward declaration `namespace
  kernel::sched_debug { ... }` must sit at GLOBAL scope in io_impl.hpp, not
  inside `namespace arch {` (otherwise it opens `arch::kernel::sched_debug`
  and links to nothing). Spell out placement in step 3.
- [S3] plan-718-hlt-probe.md:87-90 — "atomic per-CPU latch = exactly ONE dump
  per boot" is imprecise: a per-CPU latch permits up to CONFIG_MAX_CPUS
  dumps. Either use one global atomic exchange (one line per boot) or reword
  to "one line per CPU, <= CONFIG_MAX_CPUS lines" (still bounded; SIL 3
  block already says <=8).
- [S3] plan-718-hlt-probe.md:89 — design snippet omits the `#if
  CONFIG_DEBUG` around the hlt_probe() call (declaration is CONFIG_DEBUG-only;
  step 3 says "guard the call" — make the snippet match). Also line refs
  `smp.cpp:204` / `ap_trampoline.nasm:85` are actually
  `arch/x86_64/hal/smp.cpp:203` / `arch/x86_64/boot/ap_trampoline.nasm:86`.

## CHECKS SUMMARY

1. RA(0): `hlt_probe` noinline, RA(0) taken inside it; hlt() inlined at the
   caller, so the call instruction sits at the inlined hlt() site and its
   return address IS that site. Level-0 RA needs no frame pointer.
   `__builtin_return_address` cannot be hoisted past the call. No tail-call
   hazard (arch_hlt asm follows). GOOD — S2-1 resolved.
2. Dual sink: `QemuDebugcon::write/putc` (qemu_debugcon.hpp:55-79) single
   `outb 0xE9`, no-op without backend; `Serial::puts` (x86_64/serial.cpp:120
   -> putchar:61-85) lock-free by design (#386 item 2), per-byte bounded
   kSerialTxWaitIters (FLAW-08), never blocks. Both legal with IF=0, no lock,
   no replay-side recursion into hlt(). GOOD — S2-2 resolved.
3. One-shot: hlt_probe records then dumps synchronously in the same call
   before returning to hlt() -> arch_hlt(); own-CPU writer with IF=0 (no
   maskable preemption mid-call), so the first record cannot be overwritten
   before its dump. Repeating `cli; for(;;) hlt` (crash_dump.cpp:224-231,
   scheduler_tick.cpp:259-262) only writes ring after the latch is taken.
   Bounded. S2-3 resolved (latch scope wording — see S3).
4. S3 mechanics: interrupts_enabled() at io_impl.hpp:308, hlt() at 290 ->
   move feasible; forward declaration avoids the
   scheduler_debug_internal.hpp -> scheduler.hpp cycle
   (scheduler_debug_internal.hpp:10); asm bypasses confirmed at
   smp.cpp:203 (`sti; 1: hlt`, IF=1) and ap_trampoline.nasm:86 (`.hang:`);
   cross-arch statement present (aarch64/riscv64 hlt() at io_impl.hpp:119 /
   :97 untouched, reverted probe); crash_halt attribution caveat present.
   ArchIO::hlt (io_impl.hpp:347) also funnels through the wrapper.
5. No new S1/S2. Rollback (3-file checkout), test strategy, and ring/isolation
   reasoning adequate.

## REQUIRED PLAN CHANGES

1. (S3) State that the `kernel::sched_debug` forward declaration is at global
   scope (outside `namespace arch`), and show the `#if CONFIG_DEBUG` guard on
   the call in the design snippet.
2. (S3) Fix the latch wording: global one-shot, or "one dump per CPU
   (<= CONFIG_MAX_CPUS)".
3. (S3) Correct the two asm-bypass file:line references.

DECISION: APPROVED
