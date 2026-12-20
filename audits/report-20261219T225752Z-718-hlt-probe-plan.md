# PLAN AUDIT — #718 hlt caller probe (audits/plan-718-hlt-probe.md)

## FINDINGS

- [S2] plan-718-hlt-probe.md:33-38 — `__builtin_return_address(0)` inside the
  `inline` `arch::hlt()` is evaluated AFTER inlining: it returns the return
  address of the enclosing non-inlined function (i.e. that function's caller),
  not the `hlt()` call site. With `inline void hlt()` at -Og the recorded
  address is shifted one frame out (e.g. HALTs inside `crash_halt()` /
  `for(;;) hlt` loops would resolve to the caller of `crash_halt`, not the
  halt line). It is also unreliable for tail-called/NULL frames. Fix: make the
  probe out-of-line (`__attribute__((noinline))`) and compute RA(0) INSIDE
  `hlt_probe()` (the return address then is the exact inlined `hlt()` call
  site in the caller), or mark `hlt()` noinline for the probe build.
- [S2] plan-718-hlt-probe.md:45-49 — dump sink is under-specified and can be
  silently dropped ("QemuDebugcon under test on x86, else Serial"). Precedent
  `smp_tick_dump`/`i2_puts` (scheduler_debug.cpp:430-434) picks QemuDebugcon
  when `Scheduler::is_test_active()` (true during `smp_sched`), and debugcon
  silently drops bytes with no `-device isa-debugcon` backend
  (qemu_debugcon.hpp:56-63 doc). If the station HMP run wires only serial
  (`-serial mon:stdio`), the one-shot `[HLTP]` line is lost and the capture run
  is wasted. Fix: name the exact predicate AND emit `[HLTP]` to BOTH
  QemuDebugcon and Serial (both lock-free, Serial::puts is bounded — serial.cpp:120),
  or state the station QEMU debugcon wiring explicitly.
- [S2] plan-718-hlt-probe.md:45-49,91-94 — "one-shot" vs "dump at record time"
  is contradictory and the bound is not stated for the repeating path.
  `arch::crash_halt()` (crash_dump.cpp:224-231) and the stall block
  (scheduler_tick.cpp:259-262) are `cli(); for(;;) arch::hlt();` — with IF=0
  every iteration records, so a per-record dump is unbounded output and the
  8-entry ring overwrites the first (and only meaningful) record. The
  `[STALL]` detector is compiled out without CONFIG_DEBUG_IPC_SCHED
  (scheduler_tick.cpp:193), so the observed IF=0 halt is likely the crash/panic
  path, i.e. the repeating loop. Fix: an atomic one-shot latch (per CPU) that
  allows exactly ONE dump per boot (first IF=0 record); later records write
  the ring only, and the dump must complete before `arch_hlt()`.
- [S3] plan-718-hlt-probe.md:33-38 — snippet does not compile as written:
  `interrupts_enabled()` is defined BELOW `hlt()` at io_impl.hpp:308 (non-
  dependent name lookup at definition point). Move `hlt()` below it or
  forward-declare. Also `hlt_probe` lives in `namespace kernel::sched_debug`
  (scheduler_debug_internal.hpp:15/17), not `sched_debug` at namespace `arch`
  scope; and including scheduler_debug_internal.hpp from io_impl.hpp forms a
  cycle (io_impl.hpp <- io.hpp <- irq_guard.hpp <- scheduler.hpp <-
  scheduler_debug_internal.hpp). Specify a local `namespace kernel::sched_debug`
  forward declaration in io_impl.hpp under CONFIG_DEBUG instead of an include;
  add to AFFECTED FILES reasoning.
- [S3] plan-718-hlt-probe.md:29-30 — "shared by all callers" is not literal:
  two asm hlt bypasses exist — smp.cpp:204 (`sti; 1: hlt; jmp 1b`, IF=1) and
  ap_trampoline.nasm:85 (`.hang: hlt`, AP boot park IF=0). Neither is the
  observed CPU0 arch_hlt path, so the wrapper is still the right choke point;
  state the two bypasses as known exclusions.
- [S3] plan-718-hlt-probe.md:88-96 — missing cross-arch statement: aarch64
  (io_impl.hpp:119) and riscv64 (io_impl.hpp:97) `hlt()` wrappers are untouched;
  probe is x86_64-only because the HMP evidence is x86_64, temporary and
  reverted — state this per the cross-arch parity rule.
- [S3] plan-718-hlt-probe.md:84-86 — caller attribution caveat: if the halt is
  `arch::crash_halt()`, RA(0) yields crash_dump.cpp:158 (the crash-emit call
  site), not the original fault/wedge site; say so in the test strategy.

Verified GOOD: `interrupts_enabled()` (pushfq/pop, io_impl.hpp:308-312) is
IF-safe, no flag change, -mno-red-zone is set (meson.build:75/114/165);
healthy idle and all syscall hlt-loops do `sti(); hlt(); cli()` so IF=1 and
record nothing (taskdefs.cpp:1205, ipc.cpp:965, park_lock.cpp:167,
syscall_handlers_ipc.cpp:117/183); probe is CONFIG_DEBUG only (not
CONFIG_DEBUG_IPC_SCHED) and writes direct wire, not console_tx ring — the r1
mistake is avoided once the [S2] sink issue is fixed; per-CPU ring via
`arch::cpu_index()` is pre-GS safe (percpu.hpp:93-112); rollback (3-file
git checkout) and 8-record bound are adequate.

## CHECKS SUMMARY
1. choke point: wrapper covers all C++/arch::hlt callers; 2 asm bypasses
   (smp.cpp:204, ap_trampoline.nasm:85) are not the target path — see [S3].
2. RA(0): WRONG under inlining — [S2]; interrupts_enabled() safe/cheap —
   verified — [S3] ordering only.
3. record-then-dump: lock-free/per-CPU/no ring dependency OK; sink + one-shot
   semantics defective — [S2] x2.
4. recursion/freeze: port-I/O dump cannot recurse into hlt; dump before
   arch_hlt, bounded; repeated-loop unboundedness is the [S2] one-shot gap.
5. files/invariants/cross-arch/rollback/tests: include cycle + ordering + ns
   [S3]; cross-arch statement [S3]; rollback/tests adequate.

## REQUIRED PLAN CHANGES
1. Capture RA in a noinline out-of-line probe (drop RA-argument design).
2. Define the dump sink explicitly and write to both QemuDebugcon and Serial
   (or prove station captures debugcon), with lock-free bounded output.
3. Specify an atomic one-shot latch (first IF=0 record only) and state ring
   overwrite behaviour for repeating IF=0 hlt loops.
4. Fix header mechanics: forward-declare `kernel::sched_debug::hlt_probe` in
   io_impl.hpp under CONFIG_DEBUG (no scheduler include), move hlt() after
   interrupts_enabled(); state aarch64/riscv64 untouched and the 2 asm hlt
   bypasses; note crash_halt caller caveat.

DECISION: REJECTED
