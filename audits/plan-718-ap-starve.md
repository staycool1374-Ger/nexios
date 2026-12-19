# PLAN #718 - AP-progress instrument I3 (poll-timeout shape)

Status: r4 after audit. Instrumentation only; reverted before any fix.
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

## r3 AUDIT FINDINGS - RESOLUTION (r4)

r3 audit: `audits/report-20261219T130121Z-718-ap-starve-plan-r3.md` (REJECTED,
1x S2 + 3x S3).

- **[S2-1] r3 edits only in the narrative; operative sections stale; trigger
  still not discriminating.** RESOLVED: the whole INSTRUMENT and STEP
  sections are rewritten below (16-field struct, no `selected`/`dispatched`
  argument, counters wired). Trigger (b) is now **unconditional in test
  mode**: one dump per 500-tick window, capped at 3 dumps on x86_64 and 1
  on Serial arches. Rationale: in the poll-timeout shape the awaited task
  is BLOCKED, so neither ready-work nor dispatch-based predicates can see
  it; only a periodic dump is guaranteed not to miss it, and the mailbox
  contents in the dump name what the BSP asked the AP to run. Test globals
  (`g_ap_ipi`) are NOT read from kernel code.
- **[S3-1] no byte arithmetic / truncation for the 1 KB Serial cap.**
  RESOLVED: budget below with an explicit per-line cap and a record-count
  truncation step.
- **[S3-2] mailbox_pending racy read.** RESOLVED: the instrument reads the
  mailbox slots through `__atomic_load_n(..., ACQUIRE)` and marks the value
  `~` in the dump; debug-only tolerance is stated in the plan.

### Byte budget (CONFIG_MAX_CPUS = 8)

- Summary line: ~40 B x 8 = 320 B.
- Record line: ~64 B; 4 records = 256 B.
- Header: ~64 B. Total x86_64 <= 640 B (cap 2 KB, hard).
- Serial arches: summary-only (no full records) = ~384 B (cap 1 KB,
  hard); the dump function stops emitting once the cap is reached.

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

## INSTRUMENT I3 (r4)

Non-blocking, bounded, per-CPU own rings (the #678 lesson: never a shared
ring for per-CPU records).

Record struct, exactly 16 fields:
`{tick, current_id, current_state, in_rq, in_edf, rq_head_id, edf_head_id,
scheduler_lock_depth, save_rsp_to_set, next_task_id, generation,
i3_tick_seq, ipi_recv_seq, ap_dispatch_seq, mailbox_pending, flags (IF |
isr_depth)}`.

Counters (`__atomic`, ACQUIRE on read, RELAXED/RELEASE increments):
- `i3_tick_seq[cpu]` - top of each CPU tick (`ap_tick`, BSP `on_tick`).
- `ipi_recv_seq[cpu]` - timer-vector ISR entry and mailbox drain.
- `ap_dispatch_seq[cpu]` - in `switch_to_task`, only when
  `!is_idle_task(&next)` (idle dispatch cannot mask a starved real task).

Triggers (single-winner latch via `__atomic_exchange_n`):
(a) ready-no-dispatch streak reaches 64 (ready/EDF head non-null and no
dispatching arm this tick);
(b) test-mode window: every 500 ticks while `Scheduler::is_test_active()`,
unconditionally, capped at 3 dumps on x86_64 and 1 on Serial arches - the
only predicate that cannot miss a BLOCKED-but-awaited task.

The locked site only writes its own ring and latches. The dump runs at the
lock-free point: AP side after `ap_tick` returns with
`scheduler_lock_depth_own()==0`; BSP side after the RMS guard scope. It is
read-only: foreign rings via ACQUIRE indices with a before/after equality
check (torn records dropped), mailbox slots via ACQUIRE loads (marked `~`).
Output: `QemuDebugcon::write` on the x86_64 test build, `arch::Serial::puts`
otherwise - never while the lock is held, never via `Logger`, never a host
debugger attach. Byte budget as in the r4 section above, enforced by
stopping emission at the cap.

## AFFECTED FILES (instrument only)

- `src/kernel/task/scheduler_debug_internal.hpp` - record struct, per-CPU
  ring externs, record/dump declarations (CONFIG_DEBUG block).
- `src/kernel/task/scheduler_debug.cpp` - ring storage, record, dump.
- `src/kernel/task/scheduler_smp.cpp` - `ap_tick` record + streak.
- `src/kernel/task/scheduler_tick.cpp` - BSP `on_tick` tail record + streak.
- `src/kernel/task/scheduler_switch.cpp` - non-idle dispatch counter.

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

## STEP-BY-STEP CHANGES (r4)

1. Header: `struct ApStarveEv` (16 fields), `extern ApStarveEv
   g_ap_starve_ring[CONFIG_MAX_CPUS][64]`, `extern uint64_t
   g_i3_tick_seq[], g_ipi_recv_seq[], g_ap_dispatch_seq[]`, per-CPU index,
   streak and latch, `void ap_starve_note() noexcept;` (reads the counters,
   records, latches) and `void ap_starve_dump_if_latched() noexcept;`.
2. `scheduler_debug.cpp`: ring storage, bounded record write (release index),
   dump with the byte budget and truncation, arch-gated output helper.
3. `ap_tick`: `++i3_tick_seq[own]` at entry; `ap_starve_note()` after RMS;
   `ap_starve_dump_if_latched()` after the lock is released.
4. BSP `on_tick`: same three calls; the dump runs after the RMS guard scope.
5. `switch_to_task`: `if (!is_idle_task(&next)) ++ap_dispatch_seq[sched_cpu()];`
   and `++ipi_recv_seq[cpu]` at timer-vector entry / mailbox drain.
6. Capture on the station until the poll timeout reproduces; every station
   run records its mandatory per-prefix history row (`smp-testhistory.txt`).
7. Revert: `git checkout -- src/kernel/task/scheduler_debug_internal.hpp
   src/kernel/task/scheduler_debug.cpp src/kernel/task/scheduler_smp.cpp
   src/kernel/task/scheduler_tick.cpp src/kernel/task/scheduler_switch.cpp`.

## ROLLBACK

Single `git checkout` of the five files listed in step 7; no persistent
state, no config.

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
