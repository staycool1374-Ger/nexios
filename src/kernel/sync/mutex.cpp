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

/// @file mutex.cpp
/// @brief Mutex implementation — lock, unlock, try_lock, priority inheritance.

#include <kernel/sync/mutex.hpp>
#include <kernel/sync/waiter_tag.hpp>
#include <kernel/sync/park_lock.hpp> // issue #546-B remove_waiter parks
#include <kernel/task/scheduler.hpp>
#include <kernel/task/sched_context.hpp>
#include <kernel/arch/hal/irq_guard.hpp>
#include <assert.hpp>

// PCP (Priority Ceiling Protocol) requires PI (Priority Inheritance) support.
#if CONFIG_PRIORITY_CEILING_PROTOCOL && !CONFIG_MUTEX_PIP
#error "CONFIG_PRIORITY_CEILING_PROTOCOL requires CONFIG_MUTEX_PIP"
#endif

namespace kernel {
namespace sync {

/// @brief Initialise the mutex to unlocked state.
void Mutex::init() {
    owner_ = nullptr;
    holder_priority_ = 0;
    lock_count_ = 0;
    wait_count_ = 0;
    priority_ceiling_ = 0;
}

/// @brief Initialise the mutex to unlocked state with PCP ceiling.
void Mutex::init(uint64_t ceiling) {
    owner_ = nullptr;
    holder_priority_ = 0;
    lock_count_ = 0;
    wait_count_ = 0;
    priority_ceiling_ = ceiling;
    // Set the flag so a later init_err() sees this object as initialized
    // (was never set by the void overload).
    initialized_ = true;
}

/// @brief Initialise the mutex (error-returning overload).
errors::SyncError Mutex::init_err() {
    if (initialized_) {
        return errors::SYNC_ERR_ALREADY_INITIALIZED;
    }
    initialized_ = true;
    owner_ = nullptr;
    holder_priority_ = 0;
    lock_count_ = 0;
    wait_count_ = 0;
    priority_ceiling_ = 0;
    return errors::SYNC_ERR_OK;
}

/// @brief Initialise the mutex (error-returning) with PCP ceiling.
errors::SyncError Mutex::init_err(uint64_t ceiling) {
    if (initialized_) {
        return errors::SYNC_ERR_ALREADY_INITIALIZED;
    }
    initialized_ = true;
    owner_ = nullptr;
    holder_priority_ = 0;
    lock_count_ = 0;
    wait_count_ = 0;
    priority_ceiling_ = ceiling;
    return errors::SYNC_ERR_OK;
}

/// @brief Add a task to the waiter array.
/// @return false if the array is full.
bool Mutex::add_waiter(TaskControlBlock &task) {
    for (size_t i = 0; i < wait_count_; ++i) {
        if (same_waiter(waiters_[i], waiter_gens_[i], task))
            return true;
    }
    if (wait_count_ >= MAX_WAITERS)
        return false;
    waiters_[wait_count_] = &task;
    waiter_gens_[wait_count_] = task.generation;
    task.waiting_on_mutex = this;
    ++wait_count_;
    return true;
}

/// @brief Detach a task from the waiter array (lock-safe).  Verifies pointer
///        AND generation match so a recycled TCB that now occupies the slot is
///        never removed.  Mirrors Queue::remove_send_waiter / Semaphore::remove_waiter.
/// @return true if the task was found and removed.
bool Mutex::remove_waiter(TaskControlBlock &task) {
    ParkLockGuard guard(lock_, "mutex:remove_waiter");
    for (size_t i = 0; i < wait_count_;) {
        if (same_waiter(waiters_[i], waiter_gens_[i], task)) {
            waiters_[i] = waiters_[--wait_count_];
            waiter_gens_[i] = waiter_gens_[wait_count_];
            task.waiting_on_mutex = nullptr;
            return true;
        }
        ++i;
    }
    return false;
}

size_t Mutex::select_best_waiter() const {
    size_t best = wait_count_;
    for (size_t i = 0; i < wait_count_; ++i) {
        if (!waiter_awakeable(waiters_[i], waiter_gens_[i]))
            continue; // stale or dead — TCB recycled or cleaned up
        if (best == wait_count_ ||
            waiters_[i]->priority > waiters_[best]->priority)
            best = i;
    }
    return best;
}

/// @brief Wake the highest-priority waiter.
void Mutex::wake_one() {
    size_t best = select_best_waiter();
    if (best >= wait_count_)
        return;

    waiters_[best]->waiting_on_mutex = nullptr;
    Scheduler::set_task_ready(*waiters_[best]);
    waiters_[best] = waiters_[--wait_count_];
    waiter_gens_[best] = waiter_gens_[wait_count_];
}

/// @brief Boost the owner's priority if the waiter has higher priority.
///        Scans all waiters to find the max priority (handles multiple
///        waiters at different priorities and transitive chains).
void Mutex::inherit_priority(TaskControlBlock &waiter) {
#if CONFIG_MUTEX_PIP
    if (!owner_)
        return;

    uint64_t max_prio = waiter.priority;
    for (size_t i = 0; i < wait_count_; ++i) {
        if (waiters_[i]->priority > max_prio)
            max_prio = waiters_[i]->priority;
    }

    if (max_prio > owner_->priority) {
        // S4 re-bucket (issue #402): the O(1) ready queue does not
        // re-derive position from tcb.priority — a boosted owner sitting
        // in the ready queue (preempted while holding) must move buckets
        // or the inversion is not fixed (mirrors Queue::boost_receiver).
        // IrqGuard excludes the timer ISR so the effective_priority
        // snapshots stay consistent.
        arch::IrqGuard irq_guard{};
        TaskControlBlock &owner_ref = *owner_;
        const uint64_t old_eff = Scheduler::effective_priority(&owner_ref);
        if (holder_priority_ == 0)
            holder_priority_ = owner_->priority;
        owner_->priority = max_prio;
        const uint64_t new_eff = Scheduler::effective_priority(&owner_ref);
        if (old_eff != new_eff && owner_ref.in_ready_queue_)
            Scheduler::move_priority(owner_ref, old_eff, new_eff);

        if (owner_->waiting_on_mutex)
            owner_->waiting_on_mutex->reevaluate();
    }
#else
    (void)waiter;
#endif
}

/// @brief Restore the owner's priority to its saved original value,
///        unless remaining waiters still need a boost.
void Mutex::restore_priority() {
#if CONFIG_MUTEX_PIP
    if (!owner_ || holder_priority_ == 0)
        return;

    uint64_t max_remaining = 0;
    for (size_t i = 0; i < wait_count_; ++i) {
        if (waiters_[i]->priority > max_remaining)
            max_remaining = waiters_[i]->priority;
    }

    // S4 re-bucket (issue #402): symmetric with inherit_priority — a
    // restored owner sitting in the ready queue must move buckets.
    arch::IrqGuard irq_guard{};
    TaskControlBlock &owner_ref = *owner_;
    const uint64_t old_eff = Scheduler::effective_priority(&owner_ref);
    if (max_remaining > holder_priority_) {
        owner_->priority = max_remaining;
    } else {
        owner_->priority = holder_priority_;
        holder_priority_ = 0;
    }
    const uint64_t new_eff = Scheduler::effective_priority(&owner_ref);
    if (old_eff != new_eff && owner_ref.in_ready_queue_)
        Scheduler::move_priority(owner_ref, old_eff, new_eff);
#endif
}

/// @brief Re-evaluate the owner's priority based on all current waiters.
///        Called when a waiter's priority changes (e.g. transitively boosted
///        by another mutex further down the chain).
void Mutex::reevaluate() {
#if CONFIG_MUTEX_PIP
    if (!owner_ || wait_count_ == 0)
        return;

    uint64_t max_prio = 0;
    for (size_t i = 0; i < wait_count_; ++i) {
        if (waiters_[i]->priority > max_prio)
            max_prio = waiters_[i]->priority;
    }

    if (max_prio > owner_->priority) {
        // S4 re-bucket (issue #402): transitive boost — same queued-owner
        // rule as inherit_priority.
        arch::IrqGuard irq_guard{};
        TaskControlBlock &owner_ref = *owner_;
        const uint64_t old_eff = Scheduler::effective_priority(&owner_ref);
        if (holder_priority_ == 0)
            holder_priority_ = owner_->priority;
        owner_->priority = max_prio;
        const uint64_t new_eff = Scheduler::effective_priority(&owner_ref);
        if (old_eff != new_eff && owner_ref.in_ready_queue_)
            Scheduler::move_priority(owner_ref, old_eff, new_eff);

        if (owner_->waiting_on_mutex)
            owner_->waiting_on_mutex->reevaluate();
    }
#endif
}

/// @brief Acquire the mutex, blocking until available (supports recursion).
/// NOTE (issue #546-B): the entry take stays a raw lock_.lock() call
/// rather than a ParkLockGuard. The function body performs an explicit
/// unlock/relock dance whose unlock sites pair with different takes per
/// loop iteration, so a single-shot guard cannot own the take: the first
/// guard.release() would disown it and every later raw take would leak
/// its matching unlock (or the dtor would double-unlock). The raw take
/// still goes through the contended-spin hook (bounded spin + park when
/// allowed), which is the plan's actual requirement for outermost takes.
void Mutex::lock() {
    lock_.lock();
    auto *task = Scheduler::current_task();
    if (!task) {
        lock_.unlock();
        return;
    }

    if (owner_ == task) {
        ++lock_count_;
        lock_.unlock();
        return;
    }

    size_t _pcp_retry = 0;
    for (; _pcp_retry < MAX_WAITERS + 1; ++_pcp_retry) {

        // Direct ownership transfer from unlock: unlock set owner_ to the
        // next waiter so it can acquire immediately without lock stealing.
        if (owner_ == task) {
            ++lock_count_;
            lock_.unlock();
            return;
        }
#if CONFIG_PRIORITY_CEILING_PROTOCOL
        if (priority_ceiling_ > 0 && task->system_ceiling_ > 0 &&
            task->priority <= task->system_ceiling_) {
            // Never ENSURE on waiter-table-full (reachable exhaustion).
            if (sched_context_forbids_blocking_wait(task)) {
                lock_.unlock();
                return;
            }
            if (!add_waiter(*task)) {
                lock_.unlock();
                Scheduler::reschedule();
                lock_.lock();
                continue;
            }
            task->waiting_on_mutex = this;
            lock_.unlock();
            task->state = TaskState::BLOCKED;
            Scheduler::note_block_transition("mutex_lock_ceiling", task);
            Scheduler::reschedule();
            // INV-4 wait for the deferred switch (see the non-ceiling path
            // below) — never burn the retry budget spinning for it.
            while (Scheduler::current_task()->state == TaskState::BLOCKED)
                arch::pause();
            lock_.lock();
            if (owner_ == task) {
                ++lock_count_;
                lock_.unlock();
                return;
            }
            continue;
        }
#endif
        if (owner_ == nullptr) {
            owner_ = task;
            lock_count_ = 1;
#if CONFIG_PRIORITY_CEILING_PROTOCOL
            if (priority_ceiling_ > 0 &&
                task->held_ceiling_depth_ < CONFIG_MAX_HELD_CEILINGS) {
                task->held_ceilings_[task->held_ceiling_depth_++] =
                    priority_ceiling_;
                if (priority_ceiling_ > task->system_ceiling_)
                    task->system_ceiling_ = priority_ceiling_;
            }
#endif
            lock_.unlock();
            return;
        }

        if (sched_context_forbids_blocking_wait(task)) {
            lock_.unlock();
            return;
        }
        inherit_priority(*task);

        // A void blocking API must NOT ENSURE on waiter-table-full —
        // reachable resource exhaustion under contention saturation.
        // Yield and retry (the table drains as waiters wake).
        if (!add_waiter(*task)) {
            lock_.unlock();
            Scheduler::reschedule();
            lock_.lock();
            continue;
        }
        task->waiting_on_mutex = this;

        lock_.unlock();

        task->state = TaskState::BLOCKED;
        Scheduler::note_block_transition("mutex_lock", task);
        Scheduler::reschedule();
        // INV-4a: reschedule() parks a BLOCKED caller until woken and
        // returns immediately otherwise.  Do NOT re-enter
        // the retry loop here — the task would burn the PCP retry budget
        // spinning for the switch (observed panic "Mutex::lock() exhausted
        // PCP retry budget" in priority_inheritance).  Wait until woken
        // (state != BLOCKED); unlock/transfer wakes us with ownership ours.
        // The loop below is a no-op on the park path and stays mandatory
        // for gate-denied contexts.
        while (Scheduler::current_task()->state == TaskState::BLOCKED)
            arch::pause();
        lock_.lock();
    }

    lock_.unlock();
    // Safety net: architecturally impossible with direct ownership
    // transfer — the waiter always acquires on first wake-up.
    panic("Mutex::lock() exhausted PCP retry budget");
}

/// @brief Acquire the mutex (error-returning overload).
/// NOTE (issue #546-B): same single-shot-guard reasoning as lock() above:
/// the entry take stays a raw lock_.lock() (hook-covered); the manual
/// unlock/relock dance cannot be owned by one guard object.
errors::SyncError Mutex::lock_err() {
    lock_.lock();
    auto *task = Scheduler::current_task();
    if (!task) {
        lock_.unlock();
        return errors::SYNC_ERR_NO_TASK;
    }

    if (owner_ == task) {
        ++lock_count_;
        lock_.unlock();
        return errors::SYNC_ERR_OK;
    }

    size_t _pcp_retry = 0;
    for (; _pcp_retry < MAX_WAITERS + 1; ++_pcp_retry) {
        if (owner_ == task) {
            ++lock_count_;
            lock_.unlock();
            return errors::SYNC_ERR_OK;
        }
#if CONFIG_PRIORITY_CEILING_PROTOCOL
        if (priority_ceiling_ > 0 && task->system_ceiling_ > 0 &&
            task->priority <= task->system_ceiling_) {
            if (sched_context_forbids_blocking_wait(task)) {
                lock_.unlock();
                return errors::SYNC_ERR_INTERRUPTED;
            }
            if (wait_count_ >= MAX_WAITERS) {
                lock_.unlock();
                return errors::SYNC_ERR_MAX_WAITERS;
            }
            bool added = add_waiter(*task);
            ENSURE(added);
            task->waiting_on_mutex = this;
            lock_.unlock();
            task->state = TaskState::BLOCKED;
            Scheduler::note_block_transition("mutex_lock_err_ceiling", task);
            Scheduler::reschedule();
            // INV-4 wait for the deferred switch (see the non-ceiling path
            // below) — never burn the retry budget spinning for it.
            while (Scheduler::current_task()->state == TaskState::BLOCKED)
                arch::pause();
            lock_.lock();
            if (owner_ == task) {
                ++lock_count_;
                lock_.unlock();
                return errors::SYNC_ERR_OK;
            }
            continue;
        }
#endif
        if (owner_ == nullptr) {
            owner_ = task;
            lock_count_ = 1;
#if CONFIG_PRIORITY_CEILING_PROTOCOL
            if (priority_ceiling_ > 0 &&
                task->held_ceiling_depth_ < CONFIG_MAX_HELD_CEILINGS) {
                task->held_ceilings_[task->held_ceiling_depth_++] =
                    priority_ceiling_;
                if (priority_ceiling_ > task->system_ceiling_)
                    task->system_ceiling_ = priority_ceiling_;
            }
#endif
            lock_.unlock();
            return errors::SYNC_ERR_OK;
        }

        if (sched_context_forbids_blocking_wait(task)) {
            lock_.unlock();
            return errors::SYNC_ERR_INTERRUPTED;
        }
        if (wait_count_ >= MAX_WAITERS) {
            lock_.unlock();
            return errors::SYNC_ERR_MAX_WAITERS;
        }

        inherit_priority(*task);

        bool added = add_waiter(*task);
        ENSURE(added);
        task->waiting_on_mutex = this;

        lock_.unlock();

        task->state = TaskState::BLOCKED;
        Scheduler::note_block_transition("mutex_lock_err", task);
        Scheduler::reschedule();
        // INV-4a: reschedule() parks a BLOCKED caller until woken and
        // returns immediately otherwise.  Do NOT re-enter
        // the retry loop here — the task would burn the PCP retry budget
        // spinning for the switch (observed panic "Mutex::lock() exhausted
        // PCP retry budget" in priority_inheritance).  Wait until woken
        // (state != BLOCKED); unlock/transfer wakes us with ownership ours.
        // The loop below is a no-op on the park path and stays mandatory
        // for gate-denied contexts.
        while (Scheduler::current_task()->state == TaskState::BLOCKED)
            arch::pause();
        lock_.lock();
    }

    lock_.unlock();
    // lock_err returns SYNC_ERR_INTERRUPTED on budget exhaustion regardless
    // of interrupt state — callers handle errors gracefully.
    return errors::SYNC_ERR_INTERRUPTED;
}

/// @brief Attempt to acquire without blocking.
bool Mutex::try_lock() {
    lock_.lock();
    auto *task = Scheduler::current_task();
    if (!task) {
        lock_.unlock();
        return false;
    }

    if (owner_ == task) {
        ++lock_count_;
        lock_.unlock();
        return true;
    }

    if (owner_ == nullptr) {
        owner_ = task;
        lock_count_ = 1;
        lock_.unlock();
        return true;
    }

    lock_.unlock();
    return false;
}

/// @brief Attempt to acquire without blocking (error-returning overload).
errors::SyncError Mutex::try_lock_err() {
    lock_.lock();
    auto *task = Scheduler::current_task();
    if (!task) {
        lock_.unlock();
        return errors::SYNC_ERR_NO_TASK;
    }

    if (owner_ == task) {
        ++lock_count_;
        lock_.unlock();
        return errors::SYNC_ERR_OK;
    }

    if (owner_ == nullptr) {
        owner_ = task;
        lock_count_ = 1;
        lock_.unlock();
        return errors::SYNC_ERR_OK;
    }

    lock_.unlock();
    return errors::SYNC_ERR_NOT_OWNER;
}

/// @brief Helper: pop the mutex's ceiling from the owner's held ceiling stack
///        and recalculate system_ceiling_.
static void pop_ceiling(TaskControlBlock *owner, uint64_t ceiling) {
#if CONFIG_PRIORITY_CEILING_PROTOCOL
    if (!owner || ceiling == 0 || owner->held_ceiling_depth_ == 0)
        return;
    // Find and remove the matching ceiling entry
    bool found = false;
    for (size_t i = 0; i < owner->held_ceiling_depth_; ++i) {
        if (!found && owner->held_ceilings_[i] == ceiling) {
            found = true;
        }
        if (found && i + 1 < owner->held_ceiling_depth_) {
            owner->held_ceilings_[i] = owner->held_ceilings_[i + 1];
        }
    }
    if (found) {
        owner->held_ceiling_depth_--;
    }
    // Recalculate system ceiling
    owner->system_ceiling_ = 0;
    for (size_t i = 0; i < owner->held_ceiling_depth_; ++i) {
        if (owner->held_ceilings_[i] > owner->system_ceiling_)
            owner->system_ceiling_ = owner->held_ceilings_[i];
    }
#else
    (void)owner;
    (void)ceiling;
#endif
}

/// @brief Release the mutex, waking the next highest-priority waiter.
void Mutex::unlock() {
    lock_.lock();
    auto *task = Scheduler::current_task();
    if (!task || owner_ != task) {
        lock_.unlock();
        return;
    }

    if (lock_count_ > 1) {
        --lock_count_;
        lock_.unlock();
        return;
    }

    uint64_t released_ceiling = priority_ceiling_;

    if (wait_count_ > 0) {
        // Direct ownership transfer: find the highest-priority waiter,
        // remove it from the list, THEN restore priority based on
        // remaining waiters (not the one being woken).  This matches
        // the original wake_one()+restore_priority ordering (pre-#022)
        // where the woken waiter's priority is not counted in the
        // remaining-boost calculation.
        size_t best = select_best_waiter();
        if (best < wait_count_) {
            auto *next = waiters_[best];
            next->waiting_on_mutex = nullptr;
            waiters_[best] = waiters_[--wait_count_];
            waiter_gens_[best] = waiter_gens_[wait_count_];
            restore_priority();
            pop_ceiling(task, released_ceiling);
            owner_ = next;
            lock_count_ = 0;
            Scheduler::set_task_ready(*next);
            lock_.unlock();
            return;
        }
    }

    restore_priority();

    owner_ = nullptr;
    lock_count_ = 0;

    pop_ceiling(task, released_ceiling);

    lock_.unlock();
}

/// @brief Release the mutex (error-returning overload).
errors::SyncError Mutex::unlock_err() {
    lock_.lock();
    auto *task = Scheduler::current_task();
    if (!task) {
        lock_.unlock();
        return errors::SYNC_ERR_NO_TASK;
    }
    if (owner_ != task) {
        lock_.unlock();
        return errors::SYNC_ERR_NOT_OWNER;
    }
    if (lock_count_ == 0) {
        lock_.unlock();
        return errors::SYNC_ERR_NOT_LOCKED;
    }

    if (lock_count_ > 1) {
        --lock_count_;
        lock_.unlock();
        return errors::SYNC_ERR_OK;
    }

    uint64_t released_ceiling = priority_ceiling_;

    // SYNC-01: Direct ownership transfer — same as unlock() above.
    // Remove the waiter first, then restore priority based on remaining
    // waiters (not the one being woken).
    if (wait_count_ > 0) {
        size_t best = select_best_waiter();
        if (best < wait_count_) {
            auto *next = waiters_[best];
            next->waiting_on_mutex = nullptr;
            waiters_[best] = waiters_[--wait_count_];
            waiter_gens_[best] = waiter_gens_[wait_count_];
            restore_priority();
            pop_ceiling(task, released_ceiling);
            owner_ = next;
            lock_count_ = 0;
            Scheduler::set_task_ready(*next);
            lock_.unlock();
            return errors::SYNC_ERR_OK;
        }
    }

    restore_priority();

    owner_ = nullptr;
    lock_count_ = 0;

    pop_ceiling(task, released_ceiling);

    lock_.unlock();
    return errors::SYNC_ERR_OK;
}

} // namespace sync
} // namespace kernel
