# PLAN #718 - terminal halt paths must flush their evidence

Status: proposal for audit.
Issue: #718. Branch: `fix/722-scheduler-discipline`.

## RETRIEVAL ARTIFACTS

- graphify query "scheduler_lock_ deferred switch apply gate owner clear" -
  used: `panic()`, `console_flush_safe_point`, `Logger` nodes; ignored
  generic container nodes.
- Obsidian (`jarvis`): `scheduler_lock_`, `INV-CLR-1` searches - used the
  #718 console-deferral plan (`audits/plan-718-serial-lock.md`); no note on
  the halt paths.

## PROBLEM (evidence)

HMP capture of a silent stall (posted on #718, `7875321223`):

```
CPU#0 RIP=arch_hlt HLT=1 RFL=00000046 [IF=0]   <- terminal halt
CPU#1 RIP=enter_idle_context HLT=1 RFL=00000207  <- normal idle
```

- The only reachable `hlt`-with-IF=0 sites on the harness stack under a
  user CR3 are the intentional terminal halts: the `[STALL]` detector
  (`scheduler_tick.cpp:259-262`: `trace("[STALL] HALT"); cli; for(;;) hlt`)
  and `panic()` (`kernel.cpp`).
- `Logger` output is deferred into the `console_tx` ring whenever a lock,
  `IrqGuard`, ISR context or IRQs-off is active (#718 console deferral).
  A halted CPU never drains that ring, so the explanation of the halt is
  written into memory and lost. The serial log is tens of bytes at the
  stall - consistent with this.
- `panic()` already handles it: `kernel.cpp:1966` calls
  `kernel::log::begin_emergency()`, which latches direct output on the
  panicking CPU and reclaims its queued bytes.
- The `[STALL]` terminal halt does **not** - it halts with the evidence
  still queued.

## DESIGN

In the `[STALL]` terminal-halt block, before `arch::cli()`:

```cpp
kernel::log::begin_emergency(); // flush the deferred [STALL] evidence
arch::cli();
for (;;) arch::hlt();
```

`begin_emergency()` latches direct output for the calling CPU only and
drains its queued bytes to the wire sink; other CPUs keep normal deferral.
After it, the pending `[STALL]` header (and any earlier deferred lines) is
on the wire before the CPU halts.

No other change: the detector's decision logic, the ring, and the drain
predicate are untouched.

## INVARIANTS

- Emergency direct output at a terminal halt is the documented
  panic-equivalent exception (same mechanism as `panic()`); it is not a new
  lock rank and takes no lock.
- Bounded: the drain is bounded by the ring capacity (4096 bytes) and runs
  once.
- Other CPUs unaffected (per-CPU emergency flag).
- No change to normal-path deferral (`INV-SCHED-LOCK-BOUND` unaffected).

## AFFECTED FILES

- `src/kernel/task/scheduler_tick.cpp` - one call before the terminal halt.
- `docs/specs/irq-preemption-contract.md` §8.1 (or the console deferral
  section in `ipc.md` §4) - one sentence: terminal halt paths latch
  emergency output like `panic()`.

## STEP-BY-STEP CHANGES

1. Insert `kernel::log::begin_emergency();` before `arch::cli()` in the
   `[STALL]` halt block.
2. Document the rule.

## ROLLBACK

Single `git revert`; no config, no state.

## TEST STRATEGY

- Local: `core_sched`, `smp_sched`, `selftest` - the normal paths are
  unchanged (the call is only on the detector halt).
- Deterministic check: a QE stub that pushes bytes into the ring and then
  calls `begin_emergency()` asserts they reach the wire sink directly
  (`wire_bytes()` grows, `pending_bytes()` drops) - testbed, QE-owned.
- Station: the next silent stall now prints its `[STALL]` evidence before
  halting; the 45+45 acceptance is rerun after.

## SIL 3 RISKS

- Direct UART output while possibly holding `scheduler_lock_`: only at a
  terminal halt (the CPU never resumes), the same exception `panic()`
  relies on; bounded by the ring capacity.
- A wrong call site could flush early: the call sits after the dump and
  immediately before the halt loop.
