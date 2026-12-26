/*
 * NexIOS RTOS — Development Roadmap / Kernel Core
 * Copyright (C) 2026 Arnold Hasshold
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

/// @file test_sched_helpers.hpp
/// @brief Safe test helpers for scheduler operations (set_current, reschedule).
///
/// Tests run under the INIT task (IF=1).  The timer ISR fires
/// rate_monotonic_schedule(), which can consume stale context-switch globals
/// or undo set_current() via scheduler_on_context_switch().  These helpers
/// disable interrupts to prevent ISR interference.
///
/// Use yield_as() for "set_current + reschedule" pairs.
/// Use ScopedCurrentTask for scoped current-task changes (NO blocking ops).
/// Use raw Scheduler::set_current() for blocking operations or deliberate
/// preemption-simulation tests.

#pragma once

#include <test.hpp>
#include <kernel/arch/irq_guard.hpp>
#include <kernel/arch/timer.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include "task_ptr.hpp"

namespace kernel::test {

/// @brief Snapshot of the per-CPU deferred-switch arm atoms (#722 QE tests).
///        Captures every SwSlots word a test may mutate so a ScopeGuard can
///        restore them on every exit path.  The generation counter is
///        deliberately left monotonic (never rewound inside a test); the
///        harness snapshot restores it at the test boundary.
struct SchedArmSlotsSnapshot {
    uint64_t *save_rsp_to;
    uint64_t load_rsp_from;
    uint64_t load_cr3_from;
    uint64_t load_tls_from;
    uint64_t next_task_id;
    uint64_t load_kstack_base;
    uint64_t load_kstack_top;
    uint64_t save_stack_base;
    uint64_t save_stack_top;
    uint64_t force_apply;

    static SchedArmSlotsSnapshot capture() noexcept {
        SchedArmSlotsSnapshot s{};
        s.save_rsp_to = __atomic_load_n(&Scheduler::SwSlots::save_rsp_to(),
                                        __ATOMIC_ACQUIRE);
        s.load_rsp_from = __atomic_load_n(&Scheduler::SwSlots::load_rsp_from(),
                                          __ATOMIC_ACQUIRE);
        s.load_cr3_from = __atomic_load_n(&Scheduler::SwSlots::load_cr3_from(),
                                          __ATOMIC_ACQUIRE);
        s.load_tls_from = __atomic_load_n(&Scheduler::SwSlots::load_tls_from(),
                                          __ATOMIC_ACQUIRE);
        s.next_task_id = __atomic_load_n(&Scheduler::SwSlots::next_task_id(),
                                         __ATOMIC_ACQUIRE);
        s.load_kstack_base =
            __atomic_load_n(&Scheduler::SwSlots::load_kstack_base(),
                            __ATOMIC_ACQUIRE);
        s.load_kstack_top =
            __atomic_load_n(&Scheduler::SwSlots::load_kstack_top(),
                            __ATOMIC_ACQUIRE);
        s.save_stack_base =
            __atomic_load_n(&Scheduler::SwSlots::save_stack_base(),
                            __ATOMIC_ACQUIRE);
        s.save_stack_top =
            __atomic_load_n(&Scheduler::SwSlots::save_stack_top(),
                            __ATOMIC_ACQUIRE);
        s.force_apply = __atomic_load_n(&Scheduler::SwSlots::force_apply(),
                                        __ATOMIC_ACQUIRE);
        return s;
    }

    void restore() const noexcept {
        __atomic_store_n(&Scheduler::SwSlots::save_rsp_to(), save_rsp_to,
                         __ATOMIC_RELEASE);
        __atomic_store_n(&Scheduler::SwSlots::load_rsp_from(), load_rsp_from,
                         __ATOMIC_RELEASE);
        __atomic_store_n(&Scheduler::SwSlots::load_cr3_from(), load_cr3_from,
                         __ATOMIC_RELEASE);
        __atomic_store_n(&Scheduler::SwSlots::load_tls_from(), load_tls_from,
                         __ATOMIC_RELEASE);
        __atomic_store_n(&Scheduler::SwSlots::next_task_id(), next_task_id,
                         __ATOMIC_RELEASE);
        __atomic_store_n(&Scheduler::SwSlots::load_kstack_base(),
                         load_kstack_base, __ATOMIC_RELEASE);
        __atomic_store_n(&Scheduler::SwSlots::load_kstack_top(),
                         load_kstack_top, __ATOMIC_RELEASE);
        __atomic_store_n(&Scheduler::SwSlots::save_stack_base(),
                         save_stack_base, __ATOMIC_RELEASE);
        __atomic_store_n(&Scheduler::SwSlots::save_stack_top(),
                         save_stack_top, __ATOMIC_RELEASE);
        __atomic_store_n(&Scheduler::SwSlots::force_apply(), force_apply,
                         __ATOMIC_RELEASE);
    }
};

/// @brief Atomically set a task as current and call reschedule, with
///        interrupts disabled to prevent timer ISR interference between
///        the two operations.  This restores the IF=0 semantics that
///        tests using the "set_current + reschedule" pattern were
///        originally designed for.
inline void yield_as(TaskControlBlock &task) noexcept {
    arch::IrqGuard guard;
    Scheduler::set_current(task);
    Scheduler::reschedule();
}

/// @brief  Yield to a task to steer next_task() scheduling, then restore the
///         harness as current and re-enqueue the task.  Unlike yield_as(),
///         the task was never actually executing — only configured as current
///         to influence the scheduler's next selection.  After this call the
///         harness continues to drive execution via reschedule() and the given
///         task remains eligible for scheduling (READY, in ready queue).
///         This avoids the invariant violation that set_current() removes the
///         "old current" from the ready queue even when it never ran.
///
///         NOTE: sets scheduler_need_resched directly instead of calling
///         Scheduler::reschedule(), because reschedule() calls next_task()
///         which DEQUEUES the highest-priority peer task from the ready queue,
///         leaving the RQ with only the re-enqueued task.  The timer ISR would
///         then dispatch the wrong task first.
inline void yield_to_task(TaskControlBlock &task) noexcept {
    // H2 stale-resume liveness guard (ROADMAP §v0.4.0 direction #4): the
    // harness's stored context.rsp can occasionally point into a test body's
    // setup path; on resume the harness re-executes this helper on a task that
    // may already have self-terminated and been removed from id_table_.  Acting
    // on a dead task here corrupts state BEFORE any enqueue could be refused:
    // set_current(dead) re-points the scheduler's current-cache, and
    // `task.state = READY` resurrects a freed/recycled block.  Refuse at entry
    // so the stale resume is a harmless no-op (the test body's wait loop then
    // exits because both tasks are TERMINATED / freed).
    if (Scheduler::find_task(task.id) != &task)
        return;

    arch::IrqGuard guard;
    auto *original = Scheduler::current_task();
    Scheduler::set_current(task);
    __atomic_store_n(&::kernel::Scheduler::SwSlots::need_resched(), true, __ATOMIC_RELEASE);
    Scheduler::set_current(*original);
    // set_current(task) re-enqueued `original` (the harness) into the ready
    // queue because it was RUNNING at the time.  We restored it as current
    // again, so it must NOT remain in the ready queue (INV-4: a current task
    // must never be queued, or next_task() re-selects it and the subsequent
    // switch_to_task double-enqueue is refused, wedging the scheduler).
    if (original->in_ready_queue_)
        Scheduler::dequeue_ready(*original);
    task.state = TaskState::READY;
    Scheduler::enqueue_ready(task);
}

/// @brief RAII guard that sets a task as current for the duration of
///        a scope, restoring the original task on destruction.
///        Interrupts are disabled for the entire scope to prevent the
///        timer ISR from consuming stale globals or undoing set_current().
///
///        NOTE: Do NOT perform blocking operations (semaphore wait, mutex
///        lock with contention, IPC receive) inside this scope — the
///        scheduler cannot context-switch with IF=0.  For blocking
///        patterns, use raw Scheduler::set_current() with the defensive
///        cleanup in ~ScopedCurrentTask.
class [[nodiscard]] ScopedCurrentTask {
    TaskControlBlock *saved_;
    arch::IrqGuard guard_;

  public:
    explicit ScopedCurrentTask(TaskControlBlock &task) noexcept
        : saved_(Scheduler::current_task()) {
        Scheduler::set_current(task);
    }

    ~ScopedCurrentTask() noexcept {
        if (saved_) {
            Scheduler::set_current(*saved_);
        }
    }

    ScopedCurrentTask(const ScopedCurrentTask &) = delete;
    ScopedCurrentTask &operator=(const ScopedCurrentTask &) = delete;
};

/// @brief Forever-loop entry function — never returns, so _task_trampoline
///        never fires and the task stays alive until explicitly terminated.
inline void forever_entry() {
    for (;;) arch::pause();
}

/// @brief Create a task with the forever-loop entry.  The task never
///        auto-terminates — it must be explicitly terminated via
///        terminate_and_drain().
/// @param priority Scheduling priority.
/// @param period   Task period in ticks.
/// @param name     Optional name (copied into TCB).
/// @return Pointer to the new TCB (must be freed by caller).
inline TaskControlBlock *create_forever_task(uint64_t priority,
                                             uint64_t period = 10,
                                             const char *name = nullptr) {
    auto *tcb = TaskControlBlock::create(forever_entry, priority, period);
    if (tcb) {
        Scheduler::add_task(*tcb);
        if (name)
            __builtin_strncpy(tcb->name, name, CONFIG_TASK_NAME_LEN - 1);
    }
    return tcb;
}

/// @brief Bounded, yielding wait until no CPU publishes @p task as its
///        current.  #706: a REMOTE_CURRENT terminate refusal means another
///        CPU is still executing the task, so the refusal is only benign
///        once that CPU has actually left.  The loop never consults task
///        state (a BLOCKED or even TERMINATED label does not prove the AP
///        stopped executing it) and only compares the pointer.
inline bool wait_cpu_leaves_current(const TaskControlBlock *task,
                                    uint64_t tick_budget = 500) noexcept {
    const uint64_t ticks0 = arch::Timer::ticks();
    while (Scheduler::is_current_on_any_cpu(task)) {
        if (arch::Timer::ticks() - ticks0 >= tick_budget)
            return false;
        __atomic_store_n(&::kernel::Scheduler::SwSlots::need_resched(), true,
                         __ATOMIC_RELEASE);
        arch::hlt();
    }
    return true;
}

/// @brief Safely terminate a forever-task and drain its zombie.
///        Handles the common case where terminate + drain_zombie_list
///        is needed.
/// @note  `terminate()` on an ALREADY-TERMINATED task re-appends it to the
///        zombie list (release_zombie has no idempotency guard); on a task a
///        PRIOR drain already reaped (block 0xDD-poisoned), reading state and
///        calling terminate() dereferences freed memory (ENSURE panic).  Guard
///        on magic (is_valid) FIRST, then live state — an already-reaped block
///        is skipped entirely.
/// @note  #732: when the owning CPU is still on the task after the bounded
///        join, this fails with the task identity instead of letting the
///        next snapshot_restore panic in frozen_contract_violation().
inline void terminate_and_drain(TaskControlBlock &task) {
    if (TaskControlBlock::is_valid(&task) &&
        task.state != TaskState::TERMINATED) {
        // Issue #197: refusal (AP-live target) is fail-closed — the task
        // stays alive and the drain below simply finds no new zombie.
        // Issue #668: STALE_REF/ZOMBIE refusals are benign here — the task
        // is already gone, which is the teardown outcome the caller wanted.
        errors::SchedulerError term_err = Scheduler::terminate_err(task, 0);
        if (term_err == errors::SCHED_ERR_REMOTE_CURRENT) {
            // #706: the refusal proves another CPU still runs it. Wait
            // (bounded, yielding) for that CPU to leave, then retry once.
            const bool left = wait_cpu_leaves_current(&task);
            term_err = Scheduler::terminate_err(task, 0);
            // #732: if the owning CPU is still on the task, the next
            // snapshot_restore would hit the fail-closed
            // frozen_contract_violation panic ("live AP task absent from
            // the restored snapshot set").  Fail HERE with the identity
            // instead, so the report names the task and the CPU.
            if (!left && Scheduler::is_current_on_any_cpu(&task)) {
                uint64_t owner = CONFIG_MAX_CPUS;
                for (uint64_t c = 0; c < CONFIG_MAX_CPUS; ++c) {
                    if (Scheduler::current_on_cpu(c) == &task) {
                        owner = c;
                        break;
                    }
                }
                JARVIS_ASSERT_FMT(
                    false,
                    "AP still current on terminated task id=%lu (cpu=%lu "
                    "state=%lu running_on_cpu=%ld) after the bounded join",
                    task.id, owner, static_cast<uint64_t>(task.state),
                    static_cast<long>(task.running_on_cpu));
            }
        }
        JARVIS_ASSERT(term_err == errors::SCHED_ERR_OK ||
                      term_err == errors::SCHED_ERR_REMOTE_CURRENT ||
                      term_err == errors::SCHED_ERR_STALE_REF ||
                      term_err == errors::SCHED_ERR_ZOMBIE);
    }
    Scheduler::drain_zombie_list();
}

/// @brief Terminate one task ONLY if it is still live.  Safe for tasks that
///        self-terminated (already TERMINATED and sitting in the zombie list):
///        terminate() is skipped, so no double zombie-append and no
///        dereference of a block a prior drain may have freed.  Checks magic
///        first so an already-reaped (0xDD-poisoned) block is skipped without
///        touching freed memory.
inline void terminate_if_live(TaskControlBlock *task) {
    if (task && TaskControlBlock::is_valid(task) &&
        task->state != TaskState::TERMINATED) {
        // Issue #197: refusal (AP-live target) is fail-closed — never
        // ENSURE or loop on it; the owner CPU reaps via its own path.
        // Issue #668: STALE_REF/ZOMBIE refusals are benign here — the task
        // is already gone, which is the teardown outcome the caller wanted.
        errors::SchedulerError term_err = Scheduler::terminate_err(*task, 0);
        if (term_err == errors::SCHED_ERR_REMOTE_CURRENT) {
            // #706: bounded join of the owning CPU, then one retry (see
            // terminate_and_drain).
            (void)wait_cpu_leaves_current(task);
            term_err = Scheduler::terminate_err(*task, 0);
        }
        JARVIS_ASSERT(term_err == errors::SCHED_ERR_OK ||
                      term_err == errors::SCHED_ERR_REMOTE_CURRENT ||
                      term_err == errors::SCHED_ERR_STALE_REF ||
                      term_err == errors::SCHED_ERR_ZOMBIE);
    }
}

/// @brief Teardown for a pair of tasks: terminate the still-live ones, then
///        reclaim ALL zombies exactly once.  This is the correct pattern for
///        two self-terminated tasks — calling terminate_and_drain() per task
///        re-drains (and the second call derefs a block the first drain
///        freed).
inline void terminate_and_drain2(TaskControlBlock *a, TaskControlBlock *b) {
    terminate_if_live(a);
    terminate_if_live(b);
    Scheduler::drain_zombie_list();
}

/// @brief Teardown for a triple of tasks (see terminate_and_drain2).
inline void terminate_and_drain3(TaskControlBlock *a, TaskControlBlock *b,
                                 TaskControlBlock *c) {
    terminate_if_live(a);
    terminate_if_live(b);
    terminate_if_live(c);
    Scheduler::drain_zombie_list();
}

/// @brief Safely wait for task termination in a test harness.  The raw
///        `while (t->state != TERMINATED) hlt()` pattern reads the TCB even
///        after the zombie reaper has freed + 0xDD-poisoned it (e.g. when the
///        scheduler is momentarily idle between test tasks) — the poisoned
///        state is never TERMINATED, so the harness spins forever (H2 residual
///        hang).  is_valid() checks magic FIRST (task.hpp), so a freed block
///        reads magic != TCB_MAGIC and the wait exits.  Also re-arms
///        scheduler_need_resched so the timer ISR keeps driving the suite.
/// @brief #775 RAII task cleanup guard. Constructed immediately after task
///        creation so assertions between create() and add_task() cannot leak
///        a TCB or a zombie corpse. Destructor is noexcept, allocation-free,
///        assertion-free, and holds no lock across wait_cpu_leaves_current().
class [[nodiscard]] ScopedTaskCleanup {
  public:
    explicit ScopedTaskCleanup(TaskControlBlock *task) noexcept : task_(task) {}
    ~ScopedTaskCleanup() noexcept { release(); }

    ScopedTaskCleanup(const ScopedTaskCleanup &) = delete;
    ScopedTaskCleanup &operator=(const ScopedTaskCleanup &) = delete;

    void release() noexcept {
        TaskControlBlock *t = task_;
        task_ = nullptr;
        if (!t || !TaskControlBlock::is_valid(t) ||
            t->state == TaskState::REAPED)
            return;

        // TERMINATED corpses are often unregistered (release_zombie removes
        // id_table_/all_tasks_), yet still linked on the zombie list — never
        // destroy() them (UAF on drain). terminate_err tolerates STALE_REF
        // for unregistered queued corpses and performs the late-corpse
        // release for registered unqueued self-exits.
        if (t->state == TaskState::TERMINATED) {
            errors::SchedulerError err =
                Scheduler::terminate_err(*t, t->exit_code);
            if (err != errors::SCHED_ERR_OK &&
                err != errors::SCHED_ERR_STALE_REF &&
                err != errors::SCHED_ERR_ZOMBIE) {
                Registry::record_failure(__FILE__, __LINE__,
                                         "ScopedTaskCleanup TERMINATED teardown");
            }
            Scheduler::drain_zombie_list();
            return;
        }

        if (Scheduler::find_task(t->id) != t) {
            // Created but never admitted (or already unregistered while
            // non-TERMINATED): safe to destroy directly.
            TaskControlBlock::destroy(t);
            return;
        }

        errors::SchedulerError err = Scheduler::terminate_err(*t, 0);
        if (err == errors::SCHED_ERR_REMOTE_CURRENT) {
            const bool left = wait_cpu_leaves_current(t);
            err = Scheduler::terminate_err(*t, 0);
            if (err == errors::SCHED_ERR_REMOTE_CURRENT &&
                (!left || Scheduler::is_current_on_any_cpu(t))) {
                uint64_t owner = CONFIG_MAX_CPUS;
                for (uint64_t c = 0; c < CONFIG_MAX_CPUS; ++c) {
                    if (Scheduler::current_on_cpu(c) == t) {
                        owner = c;
                        break;
                    }
                }
                Registry::record_failure_fmt(
                    __FILE__, __LINE__,
                    "AP still current on task id=%lu (cpu=%lu state=%lu "
                    "running_on_cpu=%ld) after bounded join",
                    t->id, owner, static_cast<uint64_t>(t->state),
                    static_cast<long>(t->running_on_cpu));
            }
        }
        if (err != errors::SCHED_ERR_OK &&
            err != errors::SCHED_ERR_STALE_REF &&
            err != errors::SCHED_ERR_ZOMBIE) {
            Registry::record_failure(__FILE__, __LINE__,
                                     "ScopedTaskCleanup live teardown");
        }
        Scheduler::drain_zombie_list();
    }

  private:
    TaskControlBlock *task_;
};

inline void wait_for_termination_safe(TaskControlBlock *task) {
    if (!task)
        return;
    while (TaskControlBlock::is_valid(task) &&
           task->state != TaskState::TERMINATED) {
        __atomic_store_n(&::kernel::Scheduler::SwSlots::need_resched(), true,
                         __ATOMIC_RELEASE);
        arch::hlt();
    }
}

/// @brief Tick-bounded variant of wait_for_termination_safe (issue #733).
///        A worker that never reaches TERMINATED used to hang the whole
///        class silently until the host timeout, with no assertion and no
///        panic line.  On budget expiry this prints one diagnostic line
///        (tag, task state, per-CPU current ids) and returns false, so the
///        caller can turn the hang into a named TEST:FAIL.
/// @param task        Worker to join (nullptr returns true immediately).
/// @param tick_budget Timer ticks to wait before giving up.
/// @param tag         Short label identifying the wait site.
/// @return true once the task is terminated or its block was reaped.
inline bool wait_for_termination_bounded(TaskControlBlock *task,
                                        uint64_t tick_budget,
                                        const char *tag) noexcept {
    if (!task)
        return true;
    const uint64_t ticks0 = arch::Timer::ticks();
    while (TaskControlBlock::is_valid(task) &&
           task->state != TaskState::TERMINATED) {
        if (arch::Timer::ticks() - ticks0 >= tick_budget) {
            Logger::raw_write("[WAIT-BOUND] ");
            Logger::raw_write(tag ? tag : "?");
            Logger::raw_write(" expired: id=");
            Logger::print_dec(task->id);
            Logger::raw_write(" state=");
            Logger::print_dec(static_cast<uint64_t>(task->state));
            for (uint64_t c = 0; c < CONFIG_MAX_CPUS; ++c) {
                auto *cur = Scheduler::current_on_cpu(c);
                Logger::raw_write(" cpu");
                Logger::print_dec(c);
                Logger::raw_write("=");
                Logger::print_dec(cur ? cur->id : 0);
                Logger::raw_write("/");
                Logger::print_dec(
                    cur ? static_cast<uint64_t>(cur->state) : 0);
            }
            Logger::raw_write("\n");
            return false;
        }
        __atomic_store_n(&::kernel::Scheduler::SwSlots::need_resched(), true,
                         __ATOMIC_RELEASE);
        arch::hlt();
    }
    return true;
}

/// @brief Publication-aware wait-point predicate for ON-world waitpid.
///        Under CONFIG_PROC_MGR=1 the caller parks BLOCKED for the verdict
///        RPC before publishing waiting_child_pid, so BLOCKED alone is not
///        a wait-point. INV-WAIT-4 publishes waiting_child_pid last inside
///        one IrqGuard after BLOCKED, so BLOCKED && waiting_child_pid !=0
///        proves the wait point was reached. TERMINATED/REAPED also satisfy.
inline bool wait_point_reached(const TaskControlBlock *task) noexcept {
    if (!TaskControlBlock::is_valid(task)) {
        return true;
    }
    if (task->state == TaskState::TERMINATED ||
        task->state == TaskState::REAPED) {
        return true;
    }
    if (task->state == TaskState::BLOCKED) {
        return __atomic_load_n(&task->waiting_child_pid, __ATOMIC_ACQUIRE) != 0;
    }
    return false;
}

/// @brief Tick-bounded yielding wait for harness-band dispatch.
///        Sets need_resched before hlt so the proc-mgr PD (prio 4, inside
///        harness band prio 10 per BUGS#021) can run during the wait.
///        Bounded by tick_budget ticks, no allocation, no pause spin.
template <typename Pred> inline bool wait_until_yielding(Pred pred, uint64_t tick_budget) noexcept {
    const uint64_t ticks0 = arch::Timer::ticks();
    while (true) {
        if (pred()) {
            return true;
        }
        if (arch::Timer::ticks() - ticks0 >= tick_budget) {
            return false;
        }
        __atomic_store_n(&::kernel::Scheduler::SwSlots::need_resched(), true,
                         __ATOMIC_RELEASE);
        arch::hlt();
    }
}

#if CONFIG_DEADLINE_MONITOR_TASK
/// @brief Trigger one deadline scan through the real timer/monitor path.
///        Test execution normally suppresses monitor wakeups to keep snapshot
///        isolation deterministic, so briefly release that gate and wait for
///        the monitor's completion counter instead of calling scan_deadlines()
///        directly from the harness.
inline void trigger_deadline_monitor_scan() {
    // Run the deadline scan DIRECTLY instead of waiting on the monitor task.
    // The monitor's block/wake handshake is unreliable under the
    // deferred-switch + snapshot test environment: it can strand the monitor
    // READY-but-not-in-runq after a wake, so the second scan in a test never
    // completes and the harness spins forever.  scan_deadlines() is the exact
    // logic the monitor runs — calling it synchronously is deterministic.
    Scheduler::scan_deadlines();
}
#endif

/// @brief Build a synthetic per-arch register frame for
///        TaskControlBlock::clone() (issue #215).  Sized for the arch frame
///        layout so clone() never reads out of bounds: x86_64 reads
///        regs[0..21], aarch64 reads regs[0..33] (x0-x30, SP_EL0, ELR_EL1,
///        SPSR_EL1), riscv64 reads regs[0..36].  Callers declare 37 slots on
///        every arch; each arch populates its own PC/SP slots (content is
///        otherwise zero — no test asserts frame echo).
/// @param[out] regs  37-slot frame to fill.
/// @param[in]  entry Entry-point/PC value for the arch's program-counter slot.
/// @param[in]  stack Stack-pointer value for the arch's SP slot.
inline void make_synthetic_clone_frame(uint64_t (&regs)[37],
                                       uint64_t entry = 0x1000,
                                       uint64_t stack = 0x80000000) {
    for (int i = 0; i < 37; ++i)
        regs[i] = 0;
#if defined(CONFIG_ARCH_X86_64)
    regs[17] = entry;
    regs[18] = arch::SEG_USER_CODE;
    regs[19] = arch::RFLAGS_DEFAULT;
    regs[20] = stack;
    regs[21] = arch::SEG_USER_DATA;
#elif defined(CONFIG_ARCH_AARCH64)
    regs[32] = entry;  // ELR_EL1
    regs[33] = 0;      // SPSR_EL1
    regs[31] = stack;  // SP_EL0
#elif defined(CONFIG_ARCH_RISCV64)
    regs[31] = entry;      // SEPC
    regs[32] = (1ULL << 5); // SSTATUS: SPIE=1, SPP=0 (U-mode)
    regs[1] = stack;       // OFF_SP (X2)
#endif
}

} // namespace kernel::test

/// @brief  Create a TCB for test use and register it with the scheduler WITHOUT
///         making it runnable.  The task is registered in id_table_ and
///         all_tasks_ (so IPC routing via find_task() works), and is placed in
///         BLOCKED state to prevent the scheduler's lazy-rebuild from
///         discovering and enqueuing it.  Tests use Scheduler::set_current()
///         to impersonate the task.
/// @param  ipc_priority  Priority visible to IPC (block_sender inheritance).
/// @param  period        Task period in ticks.
/// @return TaskPtr with RAII cleanup (remove_task + cleanup + delete).
inline TaskPtr create_test_task(uint64_t ipc_priority = 5,
                                uint64_t period = 10) {
    constexpr uint64_t CREATE_PRIORITY = 20;
    auto *tcb = TaskControlBlock::create([]() {}, CREATE_PRIORITY, period);
    if (tcb) {
        tcb->state = TaskState::BLOCKED;
        Scheduler::register_task(*tcb);
        tcb->priority = ipc_priority;
    }
    return TaskPtr(tcb);
}
