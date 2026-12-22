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

/// @file notify.cpp
/// @brief One-shot notification implementation — notify, wait, try_wait.

#include <kernel/sync/notify.hpp>
#include <kernel/sync/waiter_tag.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/sched_context.hpp>
#include <kernel/sync/spinlock_guard.hpp>
#include <kernel/sync/irq_spinlock_guard.hpp> // #718 holder-side IRQ safety
#include <kernel/sync/park_lock.hpp> // issue #546-B outermost takes park
#include <kernel/arch/hal/irq_guard.hpp> // IF=0-atomic BLOCKED flip+release
#include <kernel/arch/io.hpp>

namespace kernel {
namespace sync {

/// @brief Destructor — wakes any waiter before the object is freed.
Notify::~Notify() {
    IrqSpinLockGuard guard(lock_);
    if (waiter_) {
        // Wake only a live waiter with a matching generation: a cleaned-up
        // task is REAPED, not TERMINATED, and a recycled TCB now occupying
        // the slot must not be woken (ready-queue corruption / UAF).
        if (waiter_awakeable(waiter_, waiter_gen_)) {
            Scheduler::set_task_ready(*waiter_);
        }
        waiter_ = nullptr;
        waiter_gen_ = 0;
    }
    initialized_ = false;
}

/// @brief Initialise the notification object.
void Notify::init() {
    lock_.reset();
    notify_value_ = 0;
    waiter_ = nullptr;
    waiter_gen_ = 0;
    initialized_ = true;
}

/// @brief Initialise the notification object (error-returning overload).
errors::SyncError Notify::init_err() {
    if (initialized_) {
        return errors::SYNC_ERR_ALREADY_INITIALIZED;
    }
    notify_value_ = 0;
    waiter_ = nullptr;
    waiter_gen_ = 0;
    initialized_ = true;
    return errors::SYNC_ERR_OK;
}

/// @brief Signal a waiter with a value, waking it.
void Notify::notify(uint64_t value) {
    IrqSpinLockGuard guard(lock_);
    notify_value_ = value;
    if (waiter_) {
        if (waiter_awakeable(waiter_, waiter_gen_)) {
            Scheduler::set_task_ready(*waiter_);
        }
        waiter_ = nullptr;
        waiter_gen_ = 0;
    }
}

bool Notify::try_notify(uint64_t value) noexcept {
    // Issue #718: try-and-skip stays non-blocking; the IRQ-off scope makes
    // the winner's hold non-preemptible (a suspended holder under
    // scheduler_lock_ is the deadlock this closes).
    arch::IrqGuard irq_guard{};
    if (!lock_.try_lock()) {
        return false;
    }
    notify_value_ = value;
    if (waiter_) {
        if (waiter_awakeable(waiter_, waiter_gen_)) {
            Scheduler::set_task_ready(*waiter_);
        }
        waiter_ = nullptr;
        waiter_gen_ = 0;
    }
    lock_.unlock();
    return true;
}

/// @brief Signal a waiter with a value (error-returning overload).
errors::SyncError Notify::notify_err(uint64_t value) {
    IrqSpinLockGuard guard(lock_);
    notify_value_ = value;
    if (waiter_) {
        if (waiter_awakeable(waiter_, waiter_gen_)) {
            Scheduler::set_task_ready(*waiter_);
        }
        waiter_ = nullptr;
        waiter_gen_ = 0;
        return errors::SYNC_ERR_OK;
    }
    return errors::SYNC_ERR_NO_WAITER;
}

/// @brief Detach a task from the waiter slot (lock-safe).  Verifies
/// pointer AND generation match so a recycled TCB that now occupies
/// the slot is never removed.  Detach path for wake sources that
/// READY-flip a notify waiter outside notify() (sync-srv death wake,
/// issue #565 F12): without it the stale self-registration deadlocks
/// the next wait().  Mirrors EventGroup::remove_waiter.
bool Notify::remove_waiter(TaskControlBlock &task) {
    // Issue #718: bounded IRQ-off spin instead of a park - this runs under
    // scheduler_lock_ (terminate path), where parking is forbidden; every
    // holder is now IRQ-safe and holds the leaf only briefly.
    IrqSpinLockGuard guard(lock_);
    if (same_waiter(waiter_, waiter_gen_, task)) {
        waiter_ = nullptr;
        waiter_gen_ = 0;
        return true;
    }
    return false;
}

/// @brief Block until notified. Returns the notifier's value.
///
/// Waiter registered + BLOCKED under the lock, lock released before any
/// scheduler call, dequeued + reschedule outside it, then
/// scheduler-mediated spin until the notifier wakes it.  A value that
/// arrived before the first wait is consumed without blocking, so an ISR
/// notify is never lost; a foreign waiter retries instead of stealing it.
uint64_t Notify::wait() {
    auto *task = Scheduler::current_task();
    if (!task)
        return NOTIFY_INVALID;

    for (;;) {
        // The BLOCKED flip and the guard release below form one IF=0-atomic
        // unit: a tick preempting between them would observe a BLOCKED
        // holder, and the tick-side notify would spin/deny forever waiting
        // for a task that cannot run until the ISR returns (wedged tick,
        // silent hang — the holder must always be RUNNING or the lock
        // free).  ParkLockGuard alone cannot close this (it only owns the
        // lock, not preemption); the outer IrqGuard does.
        arch::IrqGuard irq_guard{};
        {
            ParkLockGuard guard(lock_, "notify:wait");
            if (waiter_ == nullptr) {
                if (notify_value_ != 0) {
                    uint64_t value = notify_value_;
                    notify_value_ = 0;
                    return value;
                }
                if (sched_context_forbids_blocking_wait(task)) {
                    return NOTIFY_INVALID;
                }
                waiter_ = task;
                waiter_gen_ = task->generation;
                task->state = TaskState::BLOCKED;
                Scheduler::note_block_transition("notify_wait", task);
                break;
            }
            // A waiter is already registered (re-entered wait while still
            // registered, or a foreign waiter): release the lock, yield,
            // and retry — never return without a reschedule (§11.3b).
        }
        Scheduler::reschedule();
        arch::pause();
    }

    // Block OUTSIDE the lock: never hold a spinlock across the deferred
    // switch — the ISR-side notify() would spin forever on it.
    // Dequeue so a BLOCKED task is never physically queued (a late switch
    // would otherwise live-lock release builds).  The on_tick
    // stranded-READY sweep re-queues if the wake lands while READY.
    Scheduler::dequeue_ready(*task);
    Scheduler::reschedule();

    // reschedule() parks a BLOCKED caller until woken (INV-4a); the
    // spin below is a no-op on that path and stays mandatory for
    // gate-denied contexts (mirrors Semaphore::wait).  If interrupts
    // are off the ISR cannot fire — roll back and leave without a value.
    if (arch::interrupts_enabled()) {
        while (task->state == TaskState::BLOCKED) {
            arch::pause();
        }
        IrqSpinLockGuard guard(lock_);
        uint64_t value = notify_value_;
        notify_value_ = 0;
        return value;
    }
    {
        IrqSpinLockGuard guard(lock_);
        if (same_waiter(waiter_, waiter_gen_, *task)) {
            waiter_ = nullptr;
            waiter_gen_ = 0;
        }
    }
    task->state = TaskState::RUNNING;
    Scheduler::enqueue_ready(*task);
    return NOTIFY_INVALID;
}

/// @brief Block until notified (error-returning overload).
///
/// Same Semaphore::wait_err() discipline as wait(): consume a pending
/// value without blocking, else register + BLOCKED under the lock and
/// block scheduler-mediated outside it.  A second waiter is rejected
/// with SYNC_ERR_ALREADY_WAITING; an interrupts-disabled caller rolls
/// back with SYNC_ERR_INTERRUPTED.
errors::SyncError Notify::wait_err(uint64_t *out_value) {
    auto *task = Scheduler::current_task();
    if (!task)
        return errors::SYNC_ERR_NO_TASK;

    {
        // Same IF=0-atomic flip+release discipline as wait(): a tick
        // preempting between the BLOCKED store and the guard release
        // would strand the holder (unwakeable, lock held) and wedge
        // every later tick-side notify.  See wait() above.
        arch::IrqGuard irq_guard{};
        ParkLockGuard guard(lock_, "notify:wait_err");
        if (waiter_ != nullptr)
            return errors::SYNC_ERR_ALREADY_WAITING;

        if (notify_value_ != 0) {
            if (out_value)
                *out_value = notify_value_;
            notify_value_ = 0;
            return errors::SYNC_ERR_OK;
        }
        if (sched_context_forbids_blocking_wait(task)) {
            return errors::SYNC_ERR_INTERRUPTED;
        }

        waiter_ = task;
        waiter_gen_ = task->generation;
        task->state = TaskState::BLOCKED;
        Scheduler::note_block_transition("notify_wait_err", task);
    } // lock released BEFORE reschedule (see wait())

    // Same lock-scope / dequeue discipline as wait().
    Scheduler::dequeue_ready(*task);
    Scheduler::reschedule();

    if (arch::interrupts_enabled()) {
        while (task->state == TaskState::BLOCKED) {
            arch::pause();
        }
        IrqSpinLockGuard guard(lock_);
        if (out_value)
            *out_value = notify_value_;
        notify_value_ = 0;
        return errors::SYNC_ERR_OK;
    }
    {
        IrqSpinLockGuard guard(lock_);
        if (same_waiter(waiter_, waiter_gen_, *task)) {
            waiter_ = nullptr;
            waiter_gen_ = 0;
        }
    }
    task->state = TaskState::RUNNING;
    Scheduler::enqueue_ready(*task);
    return errors::SYNC_ERR_INTERRUPTED;
}

/// @brief Check if notified without blocking.
bool Notify::try_wait(uint64_t *value) {
    IrqSpinLockGuard guard(lock_);
    if (waiter_ == nullptr && value && notify_value_ != 0) {
        *value = notify_value_;
        notify_value_ = 0;
        return true;
    }
    return false;
}

/// @brief Check if notified without blocking (error-returning overload).
errors::SyncError Notify::try_wait_err(uint64_t *value) {
    IrqSpinLockGuard guard(lock_);
    if (waiter_ == nullptr && value && notify_value_ != 0) {
        *value = notify_value_;
        notify_value_ = 0;
        return errors::SYNC_ERR_OK;
    }
    return errors::SYNC_ERR_BUFFER_EMPTY;
}

} // namespace sync
} // namespace kernel
