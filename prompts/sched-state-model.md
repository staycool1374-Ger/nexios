# Scheduler state/transition inventory (#748, QE model basis)

Derived from the current `testbed` tree (`src/kernel/task/scheduler*.cpp`,
`scheduler.hpp`, `task.hpp`). Every field below is state-bearing for the
external model tests in `src/kernel/test/test_sched_model.cpp`.

## 1. State-bearing fields

| Field | Domain | Owner / lock |
|---|---|---|
| `TaskControlBlock::state` | `IDLE, READY, RUNNING, BLOCKED, TERMINATED, REAPED` | `SchedulerLockGuard` (write); atomic/plain read under `IrqGuard` in tests |
| `in_ready_queue_` | `bool`, true iff queued on the O(1) bitmap `TaskQueue[]` | `TaskQueue` / `SchedulerLockGuard` |
| `in_edf_queue_` | `bool`, true iff queued on the per-CPU EDF list | `edf_insert`/`edf_remove` under `SchedulerLockGuard` |
| `runq_next_`, `runq_prev_` | intrusive O(1) queue links | `TaskQueue` (`contains`, `link`, `unlink`) |
| `cpu_ctx(cpu).current` | `TaskControlBlock*` | per-CPU atomic (`__ATOMIC_ACQUIRE` in `current_on_cpu`) |
| `SwSlots::need_resched()`, deferred-switch arm atoms | bool / `save_rsp_to`, `load_rsp_from`, `next_task_id`, generation | `sched_switch::` publish/clear protocol (#718) |
| `switch_away_from_terminating`, `switch_away_from_terminating_discard` | one-shot arm flags | `terminate_err` / release_zombie order |
| `sched_quiesced_`, `sched_quiesce_depth_` | bool / depth counter | `quiesce_enter()` / `quiesce_exit()` (IF=0 window) |
| `zombie_head_`, `zombie_tail_`, `zombie_count_` | singly-linked list of `TERMINATED` TCBs | `zombie_lock_` (leaf) |
| `sched_context_*` sidecar (held/bound SC phys, birth slot, pending bits) | carved-page state, `(id, gen)` keyed | `sched_context_snapshot_reset()` per test |

## 2. Legal transitions (as implemented)

- `IDLE -> READY`: `Scheduler::add_task()` → `set_task_ready_locked()` →
  `rq_task(task).link()` (`in_ready_queue_=true`, `in_edf_queue_=false`),
  or `edf_insert()` for deadline tasks (`in_edf_queue_=true`).
- `READY -> RUNNING`: `next_task()` dequeues (`in_ready_queue_=false` /
  `in_edf_queue_=false`) → `switch_to_task()` publishes the deferred arm →
  timer ISR epilogue applies it → `scheduler_on_context_switch()` sets
  `cpu_ctx(cpu).current`.
- `RUNNING -> READY`: time slice / preemption via `rate_monotonic_schedule()`
  (re-enqueue as READY, `in_ready_queue_=true`).
- `RUNNING|READY -> BLOCKED`: blocking primitive takes `SchedulerLockGuard`,
  sets `state=BLOCKED`, calls `dequeue_ready()` (removes from O(1) or EDF,
  clears `ready_deferred_`, invalidates any pending switch arm to `task.id`),
  then releases the lock before `reschedule()` (CODING_STYLE §11.1/§11.2).
- `BLOCKED -> READY`: `wake_waiting_task()` / `set_task_ready()` under
  `SchedulerLockGuard` → link into O(1) or EDF queue.
- `READY|RUNNING|BLOCKED -> TERMINATED`: `terminate_err()` under the
  scheduler lock → `switch_away_from_terminating` (if current) →
  `release_zombie()` pushes to the zombie list (`zombie_count_++`) →
  `wake_waiting_parent()`.
- `TERMINATED -> REAPED -> freed`: `cleanup_step()` / `drain_zombie_list()`
  pops from zombie list (`zombie_count_--`), clears task fields, returns the
  TCB block to `MemPool`.
- Quiesce: `quiesce_enter()` (IF=0, APs parked) ↔ `quiesce_exit()`; no task
  state transition occurs inside the window, only invariant observation and
  snapshot/restore of the fields above.

## 3. External invariants asserted after every model step

1. `INV-STATE-QUEUE`: `(state == READY) == (in_ready_queue_ || in_edf_queue_)`
   for every live model task; `in_ready_queue_` and `in_edf_queue_` are never
   both true (no double residence).
2. `INV-QUEUE-PRESENCE`: `in_ready_queue_` ⇒ `Scheduler::is_queued_on(t, cpu)`
   for the task's target CPU; `!in_ready_queue_ && !in_edf_queue_` ⇒
   `!is_queued_on(t, cpu)`.
3. `INV-CURRENT-STATE`: `state == RUNNING` ⇔ `is_current_on_any_cpu(t)`;
   `TERMINATED`/`REAPED` tasks are never `current` on any CPU.
4. `INV-ZOMBIE`: every entry in `snapshot_zombies()` has
   `state == TERMINATED` and is not READY/current; `zombie_count()` equals
   the number of non-empty entries observed in the snapshot.
5. `INV-QUIESCATE`: `quiesce_depth() == 0` outside the quiesce window;
   all invariants above are re-checked inside an `arch::IrqGuard` window
   (atomic with respect to the timer ISR).
6. `INV-RESOURCES`: test isolation `snapshot_restore()` calls
   `ResourceTracker::check(baseline, test_name)`; any delta fails the test.
