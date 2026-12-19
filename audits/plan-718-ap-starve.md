# PLAN #718 - AP-progress instrument I3 (poll-timeout shape)

Status: r2 after audit. Instrumentation only; reverted before any fix.
Issue: #718. Related: audits/plan-718-bsp-tick.md (I2 covers the silent
stall shape only).

## r1 AUDIT FINDINGS - RESOLUTION (r2)

r1 audit: `audits/report-20261219T125500Z-718-ap-starve-plan.md` (REJECTED,
3x S2 + 2x S3).

- **[S2-1] trigger orthogonal to lost-wake/IPI branches; awaited task and
  IPI receipt missing.** RESOLVED: two triggers (a) the ready-no-dispatch
  streak, and (b) an independent periodic trigger while `is_test_active()`
  and (`mailbox_pending>0` or `ap_tick_seq` advancing while no AP dispatch
  happened in the window). The record adds `ipi_recv_seq` (per-CPU count of
  timer-vector entries and mailbox drains) and `ap_dispatch_seq` (per-CPU
  count of dispatches), so a lost wake/undelivered IPI is attributable even
  when the awaited task is BLOCKED.
- **[S2-2] dump point unsafe under the lock.** RESOLVED: the locked site
  only writes its own ring and sets a one-shot latch; the dump is emitted
  at a lock-free point (`scheduler_lock_depth_own()==0 &&
  !scheduler_lock_held()`): AP side after `ap_tick` returns, BSP side after
  the RMS guard scope. No UART path is reachable while the lock is held.
- **[S2-3] silent off x86.** RESOLVED: output is arch-gated like I2 -
  x86_64 test build -> `QemuDebugcon::write`; aarch64/riscv64 (and non-test)
  -> `arch::Serial::puts`, only at the lock-free dump point.
- **[S3-1] foreign-ring torn reads / unbounded output / double latch.**
  RESOLVED: foreign rings are read with ACQUIRE index loads and a
  before/after index equality check per record (tear -> drop record); dump
  capped at 8 records per CPU (32 max, <=2 KB); single-winner latch via
  `__atomic_exchange_n`.
- **[S3-2] missing per-prefix history rows.** RESOLVED: step 5 records the
  mandatory `smp-testhistory.txt` row per station run.

## r2 AUDIT FINDINGS - RESOLUTION (r3)

r2 audit: `audits/report-20261219T125804Z-718-ap-starve-plan-r2.md` (REJECTED,
2x S2 + 2x S3).

- **[S2-1] `selected` has no source; dispatch seq undefined; field count
  wrong.** RESOLVED: I3 owns its counters. `ap_dispatch_seq[cpu]` increments
  inside `switch_to_task` only when the incoming target is NOT the idle task
  (`!is_idle_task(&next)`), so idle dispatch cannot mask a starved real
  task. `i3_tick_seq[cpu]` increments at the top of each CPU's tick
  (`ap_tick` / BSP `on_tick`). Trigger (b) fires while `is_test_active()`
  and (`mailbox_pending>0`, or `i3_tick_seq` advanced by 500 while
  `ap_dispatch_seq` did not). The record has 16 fields (list corrected);
  the awaited task is identified by the AP's `current_id`/`current_state`
  plus `rq_head_id`/`edf_head_id`, not by test globals.
- **[S2-2] `!scheduler_lock_held()` gates off the exact target shape.**
  RESOLVED: the AP dump gate is `scheduler_lock_depth_own()==0` only. The
  global lock word may be held by the wedged BSP; reading it is not a
  precondition for a lock-free dump on the AP.
- **[S3-1] Size cap wrong for CONFIG_MAX_CPUS=8.** RESOLVED: the dump prints
  a one-line summary per CPU (index, streak, seqs, depth, save set) and at
  most 4 full records for the triggering CPU - hard cap 2 KB on x86_64
  debugcon and 1 KB on Serial (baud-paced) arches.
- **[S3-2] Cross-CPU counters read without ordering.** RESOLVED: all I3
  counters are `__atomic` with ACQUIRE loads (RELAXED/RELEASE increments);
  `mailbox_pending` is read with `__atomic_load_n(..., ACQUIRE)` (plain
  field under the mailbox lock - a debug-only torn decision is still
  avoided by the ACQUIRE read of the word).

## RETRIEVAL ARTIFACTS

- `graphify query "AP IPI wake mailbox poll_until AP not running task
  starvation ap_tick"` - used: `ap_tick`, `mailbox_drain`, `set_task_ready`,
  `effective_priority`, `move_priority`, `find_task`, per-CPU `apic.hpp`/
  `gic.hpp`; ignored: generic `types.hpp`/`io.hpp` noise.
- `obsidian_search_vault "IPI mailbox AP starvation"` (vault `jarvis`) -
  0 matches. Prior #718 plans (`plan-718-ap-progress.md`, `plan-718-bsp-tick.md`)
  remain the vault-side context.

## SCOPE FINDINGS

- The station failure shape: `smp_sched_ipi_wake` fails at
  `test_smp_sched.cpp:339 poll_until(g_ap_ipi.done, 1, 2000)` (also
  `smp_restore_remote_current_survives` / `smp_quarantine_admit...` at
  `poll_ap_runs(t, 2000)`), with LEAK PMM +17 / Tasks +1 / MsgQueues +1.
- The AP is alive in previous captures (`ap_tick_seq` advances while the
  BSP tick freezes) - but in this shape the serial output continues, so the
  HMP stall watcher never fires and I2's lock/arm predicate is not a match.
- Baseline A/B on the station stops at run 2 as well - the family is
  pre-existing.

## HYPOTHESIS (single, most likely)

H3: the AP is taking timer ticks but not dispatching the task/ISR work the
test waits for - either the AP ready/EDF set holds work that is never
selected (starvation / lost dequeue), or the AP task that was expected to run
is blocked and never woken (mailbox/IPI wake lost). Both leave
`ap_tick_seq` advancing while `done` never becomes 1.

## INSTRUMENT I3 (r2)

Non-blocking, bounded, per-CPU own rings (the #678 lesson: never a shared
ring for per-CPU records).

- Record at the end of every tick on the recording CPU (BSP: `on_tick` tail
  after the RMS clear/restore block; AP: `ap_tick` after its RMS call), while
  the scheduler lock is held:
  exactly 16 fields: `{tick, current_id, current_state, in_rq, in_edf,
  rq_head_id, edf_head_id, scheduler_lock_depth, save_rsp_to_set,
  next_task_id, generation, i3_tick_seq, ipi_recv_seq, ap_dispatch_seq,
  mailbox_pending, flags (IF | isr_depth)}`.
- Counters (all `__atomic`, ACQUIRE on read): `i3_tick_seq[cpu]` at each
  tick entry; `ipi_recv_seq[cpu]` at each timer-vector ISR entry and mailbox
  drain; `ap_dispatch_seq[cpu]` in `switch_to_task` only when the target is
  not idle.
- Triggers (one-shot latch, single winner via atomic exchange):
  (a) ready-no-dispatch streak reaches 64;
  (b) window: while `is_test_active()` and `i3_tick_seq` advanced by 500
  with `ap_dispatch_seq` unchanged, or `mailbox_pending>0`.
- The locked site only records and latches. The dump runs at the lock-free
  point (AP: after `ap_tick` returns with `scheduler_lock_depth_own()==0`;
  BSP: after the RMS guard scope) and is bounded: a one-line summary per
  CPU plus at most 4 full records for the triggering CPU - hard cap 2 KB on
  x86_64 debugcon, 1 KB on Serial. Foreign rings are read with ACQUIRE
  indices and a before/after equality check (torn records dropped).
  Output: `QemuDebugcon::write` on the x86_64 test build,
  `arch::Serial::puts` otherwise - never while the lock is held, never
  through `Logger` (it defers), never a host debugger attach.

## AFFECTED FILES (instrument only)

- `src/kernel/task/scheduler_debug_internal.hpp` - record struct, per-CPU
  ring externs, record/dump declarations (CONFIG_DEBUG block).
- `src/kernel/task/scheduler_debug.cpp` - ring storage, record, dump.
- `src/kernel/task/scheduler_smp.cpp` - `ap_tick` record + streak.
- `src/kernel/task/scheduler_tick.cpp` - BSP `on_tick` tail record + streak.

## INVARIANTS & CONCURRENCY BOUNDARIES

- No new lock, no allocation, no formatted logging under `scheduler_lock_`
  (`INV-SCHED-LOCK-BOUND`): fixed ring write only; the dump is bounded and
  runs with the lock released or in ISR with IF=0 using direct port output
  only.
- `INV-CLR-1/2`, `INV-APPLY-1..4`, `INV-DS-*`, `INV-PARK-2` untouched: no
  arm/TCB/queue mutation, reads only.
- Per-CPU rings: a CPU only writes its own ring (no cross-CPU overwrite,
  #678).
- Debug/release behavioral parity: all code under `CONFIG_DEBUG`, no
  control-flow change in release.

## STEP-BY-STEP CHANGES

1. Header: `struct ApStarveEv` (12 fields), `extern ApStarveEv
   g_ap_starve_ring[CONFIG_MAX_CPUS][64]`, per-CPU index/streak/latch,
   `void ap_starve_record(uint64_t dispatched) noexcept;`,
   `void ap_starve_dump() noexcept;`.
2. `scheduler_debug.cpp`: ring storage, array-write record (release index),
   bounded dump with direct output helper (same pattern as the I2 dump).
3. `ap_tick`: after RMS, `ap_starve_record(selected ? 1 : 0);` where
   `selected` is whether this tick armed/selected a task.
4. `on_tick` tail: same for the BSP.
5. Capture on the station until the poll timeout reproduces; read the dump.
   Every station run records its mandatory per-prefix history row
   (`src/kernel/test/smp-testhistory.txt`) via the normal `qemu_test.py` path.
6. Revert the instrument (exact list):
   `git checkout -- src/kernel/task/scheduler_debug_internal.hpp
   src/kernel/task/scheduler_debug.cpp src/kernel/task/scheduler_smp.cpp
   src/kernel/task/scheduler_tick.cpp`.

## ROLLBACK

Single `git checkout` of the four files; no persistent state, no config.

## TEST STRATEGY

- Local x86_64 debug build + one `smp_sched` run to confirm the dump is
  inert when nothing wedges.
- Station KVM `smp_sched` repeats until the poll timeout shape reproduces
  (observed at 1/2..1/7 runs); read the I3 dump from the per-run log.

## SIL 3 RISKS

- Reading scheduler state inside the locked tick is a bounded, side-effect
  free read; no TOCTOU decision uses it.
- The dump writes to a debug port only under test mode (documented precedent
  from I2), never UART under a lock.
- A broken instrument could perturb timing: it is one fixed-array write per
  tick, and every run without the dump is byte-identical in behavior.

## NON-SCOPE

- No fix is proposed here.
- I2 / BSP tick-stop plan is untouched.
- The 45+45 acceptance is not re-run by this plan; it follows once the
  instrument names the failure.
