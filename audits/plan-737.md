# PLAN: #737 — AP current on TERMINATED/BLOCKED task (terminate vs in-flight dispatch arm; quiesce drain; sync BLOCKED-flip atomicity)

## CONTEXT / EVIDENCE
- QE 20x x86_64 debug TCG `smp_multicpu` on testbed `eb2034585`: 18 PASS, 1 frozen-contract panic, 1 silent hang.
- Panic dump: `[SMP-RESTORE] live AP task id=14 ... reason=current not in snapshot set | t_state=4 t_running_on_cpu=1` (`TaskState::TERMINATED == 4`).
- Developer reproduction (clean detached worktree at `05602d8b3`, x86_64 debug, `-smp 2`, direct QEMU):
  1. Test 13/14 boundary panic: `[SMP-RESTORE] live AP task id=14 ... t_state=4` after BSP `terminate_err` raced an AP in-flight deferred-switch arm targeting task 14. The BSP marked TERMINATED/released the task while the AP's apply path (`scheduler_validate_pending_switch_gen` -> `scheduler_on_context_switch`) committed it as the AP's published current; the AP then ran a TERMINATED/removed task and parked with no switch-away arm.
  2. Test 7 `smp_sched_ipi_wake` silent hang: GDB backtrace of BSP showed `Semaphore::post` spinning on `g_ap_sem.lock_`. `Semaphore::wait()` set `task->state = BLOCKED` inside a `ParkLockGuard` scope with interrupts enabled; a timer tick preempted between the BLOCKED flip and lock release, the AP switched away while the task still held `semaphore.lock_`, and the BLOCKED task could never be dispatched to release it (BSP stuck on `post()`). Same pattern existed in `Semaphore::wait_err`, `EventGroup::wait_bits`/`wait_bits_err`, `Queue::send`/`send_err`/`receive`/`receive_err` (Notify::wait already used the IrqGuard pattern).
  3. Residual test 13 shape (after arm-refusal/wait fixes): BSP `terminate_and_drain` refused twice (`REMOTE_CURRENT`) and returned leaving `fill` task 13 BLOCKED and still published as AP current; next boundary quarantined it (foreign non-RUNNING current) and the following boundary hit Row P `quarantined task left the RUNNING class` panic. Root causes: (a) `terminate_err` returning REMOTE_CURRENT while an arm was merely armed (not yet committed) broke the caller's `wait_cpu_leaves_current` contract; (b) `quiesce_enter()` set `sched_quiesced_` before freezing, parking `ap_tick()` so a BLOCKED current with `need_resched` (no arm published yet) could never be switched away.
- Retrieval artifacts: `graphify query "terminate self AP quiesce snapshot current terminated switch_away_from_terminating"` (BFS-2, 300 nodes) — used scheduler terminate/switch_away/quiesce/snapshot_restore relationships; vault search for #737 notes: 0 hits.

## AFFECTED FILES
- `src/kernel/core/global_state.cpp` — `scheduler_on_context_switch`: clear `next_task_id` LAST (after `set_current_task` committed), so `next_task_id` spans the whole in-flight window (publish -> pending -> commit -> clear) and closes the unset-before-publish race.
- `src/kernel/task/scheduler_terminate.cpp`:
  - `remote_dispatch_arm_targets` checks any remote CPU with `scheduler_next_task_id[c] == task.id`.
  - `wait_remote_dispatch_arm_clear`: bounded (500000 `arch::pause()`, reschedule IPI every 0x2000) wait until no remote arm targets the task.
  - `refuse_remote_dispatch`: fail-closed refusal log/dmesg + IPI kick, called only outside `scheduler_lock_`.
  - `terminate_err` and `terminate_err_from_trap`: bounded attempt loop (4 tries): pre-lock wait -> outside remote-current refusal -> `SchedulerLockGuard` with target-aware re-check (arm targeting task OR remote-current) -> on gap contention release lock and retry (do not refuse while the task is only armed; the owning CPU resolves to a real remote-current or clears the arm); persistent contention/refusal returns `SCHED_ERR_REMOTE_CURRENT`. No mutation while an AP can commit an arm or publishes the task as current.
  - `Scheduler::terminate` wrapper: on non-OK refusal for self-current TERMINATED task, publish `switch_away_from_terminating(task)`.
- `src/kernel/task/scheduler_smp.cpp` — `quiesce_enter`:
  - `quiesce_remote_nonrun_current(cpu)`: non-idle remote current in BLOCKED/WAITING.
  - Outermost quiesce entry only (`quiesce_depth == 1`): bounded (8 attempts, 500000 pauses, IPI kicks) pre-freeze drain that temporarily releases `sched_quiesced_` so `ap_tick()` can dispatch a blocked/waiter current away, then re-asserts quiesce; nested entries (harness `SmpQuiesceGuard`, #706) skip this drain to preserve the AP-stays-on-blocked-current contract.
  - `quiesce_remote_wait_needed(cpu)`: dead/removed current OR blocked/waiter current with a pending arm; before `cancel_pending_switch_cpu(c)` bounded-resolve so a pending switch-away arm is applied by the AP ISR epilogue instead of being cancelled.
- `src/kernel/sync/semaphore.cpp`, `eventgroup.cpp`, `queue.cpp` — restructure the 8 blocking wait scopes (semaphore wait/wait_err; eventgroup wait_bits/wait_bits_err; queue send/send_err/receive/receive_err) to the `IPC::block_sender` shape: `ParkLockGuard` is acquired with the caller's IF (contention can park safely), then an inner `arch::IrqGuard` covers the `state = BLOCKED` flip + `note_block_transition` and an explicit `guard.release()` unlocks before the IrqGuard closes (BLOCKED flip + unlock one IF=0-atomic unit; fast paths return at caller IF=1).
- **No test-file edits**; QE owns `test_sched_helpers.hpp`/`test_isolate.cpp`.

## INVARIANTS & CONCURRENCY BOUNDARIES
- All arm publishers hold `scheduler_lock_`; under-lock re-check cannot race a NEW arm publish. Apply gate defers (returns 2, arm retained) while the global lock word is held.
- `next_task_id` remains set until after `set_current_task(t)` in `scheduler_on_context_switch`; a terminating CPU checking arm-target first and remote-current second sees either the arm target or the published current.
- Refusals are fail-closed (no dequeue/state write/release/reaper poke) and only generated after the arm resolves (real remote-current) or after bounded persistent contention; logging/IPI run after the lock guard releases (sched-lock gate: 0 new identities).
- All waits are bounded (500000 pauses + periodic IPIs, 8 attempts quiesce, 4 attempts terminate); no unbounded spin, no allocation, no blocking lock.
- Sync wait BLOCKED-flip scopes use the `IPC::block_sender` precedent (lock acquired with caller IF so contended takes still park; `guard.release()` under the inner IrqGuard); no lock is ever acquired with IF masked, so a same-CPU preempted holder cannot wedge a waiter. Lock order unchanged; fast paths run entirely at IF=1.
- Cross-arch: shared C++ only; x86_64, aarch64, riscv64 builds verified.

## STEP-BY-STEP CHANGES
1. `global_state.cpp`: move `next_task_id = UINT64_MAX` store to end of `scheduler_on_context_switch`.
2. `scheduler_terminate.cpp`: add `remote_dispatch_arm_targets` (next_task_id), `wait_remote_dispatch_arm_clear`, `refuse_remote_dispatch`; refactor both terminate funnels to the bounded attempt loop with target-aware in-lock re-check; keep wrapper self-current TERMINATED fallback.
3. `scheduler_smp.cpp`: add `quiesce_remote_nonrun_current` + outermost-entry pre-freeze dispatch drain; `quiesce_remote_wait_needed` arm/dead constrained wait before `cancel_pending_switch_cpu`.
4. `sync/semaphore.cpp`, `sync/eventgroup.cpp`, `sync/queue.cpp`: restructure the 8 blocking wait scopes to acquire `ParkLockGuard` at caller IF, then inner `IrqGuard` around BLOCKED flip + `guard.release()`.
5. Validate: style Errors 0, sched-lock gate 0 new; x86_64 debug 60/60 `smp_multicpu` stress; regression `smp_sched` 17/17, `scheduler_core` 52/52, `tlb_shootdown` 3/3; aarch64/riscv64 builds green; QE station-KVM soak after push.

## TEST STRATEGY
- Existing QE classes cover the races (`smp_multicpu` includes `smp_sched_exempt_move_always_allowed`, `smp_sched_percpu_add_denies_overloaded_cpu`, `smp_quarantine_admit_preserves_blocked_state`, `smp_sched_ipi_wake`). Developer: 60x clean x86_64 debug TCG stress (pre-fix failure ~1/8 to 1/22), plus named regressions and multi-arch builds.
- QE station-KVM soak after push.

## SIL 3 / SAFETY RISKS
- [S1] Terminate attempt loop could loop/refuse: bounded 4 attempts; only refuses REMOTE_CURRENT fail-closed after resolution; callers already handle REMOTE_CURRENT via bounded join/retry.
- [S1] Deferred `next_task_id` clear: applied CPU IF=0; cross-CPU readers either tolerate the value during commit or are the new target-aware terminate/quiesce checks; cleared before function returns (test_atomic_context_switch post-condition unchanged).
- [S1] Quiesce dispatch drain clears `sched_quiesced_` briefly: only at outermost entry (`depth == 1`), before freeze memory restore; bounded 8 attempts; nested #706 quiesce keeps AP parked; freeze still happens with quiesce asserted.
- [S1] Sync wait scopes: lock acquired at caller IF (contention parks normally; no IF=0 lock acquisition against a preempted same-CPU holder); only the BLOCKED flip + lock release execute under the inner IrqGuard and the lock is released before IF is restored (IPC::block_sender shape). `refuse_remote_dispatch` logs from an entry-time label snapshot so the extended bounded waits never read a stale TCB.
- [S2] Wrapper self-current fallback double-arm: only when `err != OK`; normal self-termination arm path returns OK.
- [S3] Cross-arch: shared C++ only; all three arches build.

## OPEN QUESTIONS
- None blocking; QE station-KVM soak validates residual silent-hang shape.
