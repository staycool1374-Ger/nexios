# PLAN #718 - hlt caller probe (who halts with IF=0)

Status: r2 after audit. Proposal for audit.
Issue: #718. Branch: `fix/722-scheduler-discipline`. Instrumentation only,
reverted after capture.

## r1 AUDIT FINDINGS - RESOLUTION (r2)

r1 audit: `audits/report-20261219T225752Z-718-hlt-probe-plan.md`
(REJECTED, 3x S2 + 4x S3).

- **[S2] RA(0) under inlining is one frame out.** RESOLVED: `hlt_probe` is
  `__attribute__((noinline))` and computes `__builtin_return_address(0)`
  INSIDE itself - with `hlt()` inlined into the caller, the return address of
  the non-inlined `hlt_probe` call is exactly the inlined hlt call site.
  No RA argument is passed.
- **[S2] dump sink under-specified.** RESOLVED: the dump writes the same
  line to BOTH `arch::QemuDebugcon::write` (x86_64 only) and
  `arch::Serial::puts` - both lock-free and bounded; either station wiring
  captures it.
- **[S2] one-shot vs record-time contradiction, unbounded repeats.**
  RESOLVED: an atomic per-CPU one-shot latch allows exactly ONE dump per
  boot (the first IF=0 record). Later records (the `cli; for(;;) hlt` loops
  in `crash_halt` / the stall block) only write the ring, so output stays
  bounded; the first record is dumped before `arch_hlt()` and is never
  overwritten before the dump.
- **[S3] snippet does not compile (ordering, namespace, include cycle).**
  RESOLVED: `hlt()` moves BELOW `interrupts_enabled()`; `io_impl.hpp` carries
  only a `namespace kernel::sched_debug { void hlt_probe() noexcept; }`
  forward declaration under `CONFIG_DEBUG` (no scheduler include, no cycle).
- **[S3] two asm hlt bypasses.** Stated: `smp.cpp:204` (`sti; hlt` idle,
  IF=1) and `arch/x86_64/boot/ap_trampoline.nasm:86` (AP boot park) do not go through the
  wrapper; neither is the observed CPU0 path.
- **[S3] cross-arch.** Stated: x86_64 only (the HMP evidence is x86_64);
  aarch64/riscv64 `hlt()` wrappers are untouched; temporary and reverted.
- **[S3] crash_halt attribution caveat.** Stated in the test strategy: if
  the halt is `arch::crash_halt()`, the recorded address is its caller, not
  the original fault site.

## RETRIEVAL ARTIFACTS

- graphify query "AP IPI wake mailbox poll_until AP not running task
  starvation ap_tick" (earlier this session) - used: `ap_tick`,
  `mailbox_drain`, `set_task_ready`; ignored generic container nodes.
- Obsidian (`jarvis`): `scheduler_lock_`, `INV-CLR-1` searches - used prior
  #718 plans; nothing documents the halt paths.
- HMP capture (posted on #718, `7875321223`): CPU0 halted at `arch_hlt`
  with IF=0; CPU1 in `enter_idle_context` (IF=1).

## PROBLEM (evidence)

A silent stall ends with CPU0 in `arch_hlt`, `HLT=1`, `RFL=00000046` (IF=0).
A `hlt` with IF=0 cannot be woken by the timer - a permanent freeze. The
serial log is tens of bytes, so it happens early. The r1 halt-evidence plan
was rejected because `[STALL]` lines go through `kernel::debug::trace()`
(direct wire) and that block is compiled out without
`CONFIG_DEBUG_IPC_SCHED` - so the halting caller is still unknown, and the
GDB conditional-breakpoint loop has not caught it (intermittent, slow).

## DESIGN

Pure C++ probe in the `arch::hlt()` wrapper (`arch/x86_64/hal/io_impl.hpp`,
shared by all callers):

Placed BELOW `interrupts_enabled()` in the file:

```cpp
inline void hlt() {
    if (!interrupts_enabled())
        kernel::sched_debug::hlt_probe(); // noinline: RA(0) = this site
    arch_hlt();
}
```

and in `io_impl.hpp` under `CONFIG_DEBUG` at GLOBAL scope (outside
`namespace arch`; no scheduler include - no cycle):

```cpp
#if CONFIG_DEBUG
namespace kernel::sched_debug {
void hlt_probe() noexcept; // noinline definition in scheduler_debug.cpp
}
#endif
```

with the call guarded:

```cpp
inline void hlt() {
#if CONFIG_DEBUG
    if (!interrupts_enabled())
        kernel::sched_debug::hlt_probe(); // noinline: RA(0) = this site
#endif
    arch_hlt();
}
```

- `hlt_probe()` (`noinline`, in `scheduler_debug.cpp`) computes
  `__builtin_return_address(0)` and records `{caller, cpu, tick, isr_depth,
  lock_depth}` into a static per-CPU ring (own-CPU writer, release index).
- The healthy idle halt has IF=1 and records nothing.
- One-shot dump: an atomic per-CPU latch allows one dump per CPU (at most
  `CONFIG_MAX_CPUS` lines per boot, in practice the first IF=0 record on
  the freezing CPU) writing a bounded `[HLTP]` line to BOTH `QemuDebugcon`
  (x86_64) and `Serial::puts` before `arch_hlt()`. Repeating IF=0 hlt loops
  (`cli; for(;;) hlt`) afterwards only write the ring.

No asm change (the wrapper is C++). No lock, allocation, formatting or
unbounded work.

## INVARIANTS

- `INV-SCHED-LOCK-BOUND`: fixed-size record + bounded direct dump; no lock
  take.
- No decision changes: the probe does not alter the halt.
- No new lock rank; no persistent state.

## AFFECTED FILES (probe, reverted)

- `src/kernel/arch/x86_64/hal/io_impl.hpp` - the guarded call.
- `src/kernel/task/scheduler_debug_internal.hpp` - ring + declarations.
- `src/kernel/task/scheduler_debug.cpp` - ring storage, record, bounded dump.

## STEP-BY-STEP CHANGES

1. Declare `hlt_probe` + ring in `scheduler_debug_internal.hpp` (CONFIG_DEBUG
   block).
2. Implement the `noinline` record + one-shot bounded dump in
   `scheduler_debug.cpp`.
3. Forward-declare `hlt_probe` in `io_impl.hpp` (CONFIG_DEBUG, no include)
   and guard the call in `hlt()` below `interrupts_enabled()`.
4. Build; local `smp_sched` inertness run (expect 0 records).
5. Station: loop `smp_sched` until a silent stall; read the `[HLTP]` line.
6. Revert the three files.

## ROLLBACK

`git checkout` of the three files; no config.

## TEST STRATEGY

- Local x86_64 debug build + `smp_sched` (inert, no records).
- Station KVM `smp_sched` repeats until the stall reproduces; the `[HLTP]`
  line names the caller address, resolved with `addr2line` against the
  station ELF. Caveat: if the halt is `arch::crash_halt()`, the address is
  its caller (the crash-emit site), not the original fault site.
- Cross-arch: x86_64 only (HMP evidence is x86_64); aarch64/riscv64 hlt
  wrappers untouched; probe reverted.
- Known asm bypasses of the wrapper (not the target path): `smp.cpp:204`
  (`sti; hlt` idle), `arch/x86_64/boot/ap_trampoline.nasm:86` (AP boot park).
- History rows per run.

## SIL 3 RISKS

- Direct output before a terminal halt: bounded (<=8 records), lock-free,
  the same exception the panic path uses.
- A wrong ring index could corrupt memory: own-CPU ring only, fixed array,
  atomic index.
- The probe changes timing slightly (two compares on the halt path) - it
  only touches a path that is about to freeze or idle.
