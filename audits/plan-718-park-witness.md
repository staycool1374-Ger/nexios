# PLAN #718 - park-loop witness (timer-starved hlt-wait)

Status: r4 (r3 + S3 audit notes applied). Approved by audit r3.
Issue: #718. Branch: `fix/722-scheduler-discipline`. Instrumentation only,
TEMP, reverted after capture.

## RETRIEVAL ARTIFACTS

- graphify query "AP IPI wake mailbox poll_until AP not running task
  starvation ap_tick" (this session) - used: `ap_tick`, `mailbox_drain`,
  `set_task_ready`; ignored generic container nodes.
- Obsidian (`jarvis`): `scheduler_lock_`, `INV-CLR-1` searches - used prior
  #718 plans; no note documents the park loop.

## EVIDENCE

Captured (HMP dumps of two silent stalls):
- `/tmp/hmp-dump.txt` (12:46, 180-byte serial): CPU0 `RIP=arch_hlt`, `HLT=1`,
  `RFL=00200202` (**IF=1**); CPU1 `RIP=smp::enter_idle_context`, `HLT=1`,
  `RFL=00000206` (IF=1, IRQ delivery enabled) - both CPUs asleep waiting for
  an interrupt that never came.
- Earlier dump: CPU0 `arch_hlt` with `RFL=00000046` (**IF=0**).

Static:
- The LAPIC timer is one-shot TSC-deadline; `APIC::timer_start()`
  (`arch/x86_64/hal/apic.cpp:462-471`) writes `MSR_TSC_DEADLINE` and is
  called only at the END of the timer ISR lambda
  (`arch/x86_64/hal/timer.cpp:132-150`). `Timer::oneshot` ->
  `APIC::set_timer_oneshot` zeroes `periodic_ns_` (`apic.cpp:413`), after
  which `timer_start()` no-ops (`apic.cpp:464`).
- `resched_park_until_dispatched` (`scheduler_tick.cpp:1692-1745`) runs a
  `sti; hlt; cli` loop whose comment (`:1686-1688`) assumes "every hlt
  exits on the next timer interrupt".
- Park admission gates DENY ISR context: `resched_park_gate_base`
  (`scheduler_tick.cpp:1629-1632` bits 4/5), and the park-service
  hook requires `isr_nesting_own()==0 || in_syscall_trap_level()` and
  IF==1 (`core/global_state.cpp:1857-1866`). So an ISR-context park does
  not occur.

## PROBLEM

Park is always IF==1 (its hlt is preceded by `sti`), so it cannot explain
the IF=0 capture - that capture belongs to the separate `[HLTP]` probe in
the worktree (`arch/x86_64/hal/io_impl.hpp:318-323`,
`scheduler_debug.cpp:489-509`). The IF=1 idle-halt shape is what the park
witness targets.

Candidate causes of a CPU asleep in the park with no timer wake:
(a) a park executes while the one-shot timer is DISARMED:
    `Timer::oneshot` -> `set_timer_oneshot` (`apic.cpp:413`) zeroes
    `periodic_ns_`, after which `timer_start()` no-ops (`apic.cpp:464`) and
    the tick is never re-armed; `armed == 0` is the observable.
(b) a park whose exit condition never becomes true because a lock is
    never released: `lk > 0`, no exit (`isr == 0`).
(c) no park at all - the timer is masked at the LAPIC (TPR raised or LVT
    masked): the HMP `info lapic`/`info pic` state is the observable.
A nested IPI can wake an hlt but cannot make the switch apply while the
triggering context holds a denial, so "sleeps forever" is stated as "no
observable progress"; the witness logs `isr=` to expose that case.

## DESIGN

One TEMP witness in the park loop, direct wire only, guards
`CONFIG_ARCH_X86_64 && CONFIG_DEBUG` on the helper definition AND every
call site.

- Entry (first iteration of each park):
  `[PARK] enter cpu=<n> task=<id> st=<state> if=<0|1> isr=<n> lk=<n>
  armed=<0|1> active=<0|1> gate=<cls>`
  where `armed = APIC::has_tsc_deadline() ? (rdmsr(0x6E0) != 0 &&
  rdmsr(0x6E0) > arch::rdtsc()) : 0` (RDMSR 0x6E0 only when
  `has_tsc_deadline()`, else `#GP` on bus-clock/periodic CPUs),
  `active = APIC::is_timer_active()`, `isr = isr_nesting_own()`,
  `lk = scheduler_lock_depth_own()`. (The MSR may hold the just-fired
  deadline, so only `armed == 0` is conclusive.)
- Every 100 hlt iterations of the same park, printed AFTER `arch::cli()`
  (never between `sti` and `hlt`, INV-P5), at most 5 times then silent,
  re-sampling `armed` and `active` there (entry-only sampling is stale):
  `[PARK] hlt100 cpu=<n> task=<id> n=<iters> isr=<n> lk=<n> armed=<0|1>
  active=<0|1> tscd=<0|1>`.
- On exit: `[PARK] exit cpu=<n> task=<id> why=<code> n=<iters>`.
Exact bound: 1 + 5 + 1 lines per park.

### Decision rule (debounced)

If the serial ends inside a park after n>=100 hlt iterations with NO exit
line for that task (same park open at the stall):
- `isr > 0` -> gate-bypass/ISR-context park (should be impossible per the
  gates; report).
- `isr == 0 && lk > 0` -> candidate (b) lock starvation.
- `active == 0` -> the APIC timer is not the tick source in this build
  (PIT fallback): the (a)/(c) timer framing does not apply; record the
  park state and stop.
- `isr == 0 && lk == 0 && tscd == 0` -> no TSC-deadline timer; timer
  framing does not apply (bus-clock/periodic auto-rearms).
- `isr == 0 && lk == 0 && tscd == 1 && armed == 0` -> candidate (a)
  disarmed one-shot timer (the `set_timer_oneshot` disarm path); `armed`
  is the value re-sampled at the last hlt100, not the entry sample.
- `tscd == 1 && armed == 1` -> timer armed but not delivered -> candidate
  (c), confirm with the HMP `info lapic` (TPR/LVT mask), not with the
  witness.

If NO park is open at the stall (last line is not a hlt100 without exit),
the shape is not the park -> candidate (c) via HMP LAPIC/PIC state.

## INVARIANTS

- `INV-SCHED-LOCK-BOUND`: small fixed buffers, direct port output only,
  no lock take (same exception class as the panic/halt path).
- No decision change: the witness does not alter the loop condition.
- `INV-P5`: output only after `cli`, never between `sti` and `hlt`.
- No state persisted outside the TEMP arrays.

## AFFECTED FILES (TEMP, reverted)

- `src/kernel/task/scheduler_tick.cpp` - witness helper + calls in the
  park loop only. Note: this file already carries uncommitted I2 hunks
  (`smp_phase(1/2/9)`, `g_bsp_tick_seq`); the 8 other probe files in the
  worktree (`io_impl.hpp`, `scheduler_debug.cpp`,
  `scheduler_debug_internal.hpp`, `scheduler_smp.cpp`,
  `scheduler_registry.cpp`, `scheduler_switch.cpp`, `scheduler_queue.cpp`) stay untouched. `[SMPTICK]`/`[HLTP]`/`[PARK]` lines
  interleave on the same serial wires.

## STEP-BY-STEP CHANGES

1. Snapshot BEFORE editing: `cp src/kernel/task/scheduler_tick.cpp
   /tmp/scheduler_tick.pre_witness.cpp`.
2. Add the helper in `src/kernel/task/scheduler_tick.cpp` under
   `#if defined(CONFIG_ARCH_X86_64) && defined(CONFIG_DEBUG)` (anonymous
   namespace): counters, `armed` via gated `rdmsr`, fixed-string output to
   QemuDebugcon + Serial. Needs `#include <kernel/arch/apic.hpp>` INSIDE
   the x86 guard (that header includes the x86_64 header unconditionally),
   plus `<kernel/arch/qemu_debugcon.hpp>` and `<kernel/arch/serial.hpp>`
   for the output; `arch::rdmsr`/`arch::rdtsc` are already reachable.
3. Call it on park entry, every 100 hlt iterations (after `cli`), and on
   exit.
4. Build; local `smp_sched` inertness run (expect no `[PARK]`-only stall;
   healthy parks exit).
5. Station: loop `smp_sched` (HMP watcher attached) until a silent stall;
   read the serial tail for `[PARK]` and the HMP LAPIC/PIC state.
6. Revert: `cp /tmp/scheduler_tick.pre_witness.cpp
   src/kernel/task/scheduler_tick.cpp` (restores the file to the exact
   pre-witness state, keeping the existing uncommitted I2 hunks).

## ROLLBACK

Copy-back from the pre-edit snapshot (step 6) - witness-only; the
pre-existing uncommitted probe hunks (I2 in this file, `[HLTP]` and the
other 8 files) are preserved. No config, no persistent state.

## TEST STRATEGY

- Local x86_64 debug build + `smp_sched` inertness (no stalled run, no
  `[PARK]`-only hang).
- Station KVM `smp_sched` repeats until a silent stall; per-run history
  rows; analyze `[PARK]` + HMP LAPIC.
- Cross-arch: witness is x86_64-only TEMP instrumentation; aarch64 and
  riscv64 builds/link must remain green (proves the guards).

## SIL 3 RISKS

- Direct wire output inside the park loop: bounded (<=7 short lines per
  park), lock-free; the same exception the halt path uses. Serial is
  baud-paced and used only for short fixed strings; QemuDebugcon is cheap.
- No control-flow change in the loop.
