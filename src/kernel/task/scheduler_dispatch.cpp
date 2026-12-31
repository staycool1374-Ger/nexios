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

/// @file scheduler_dispatch.cpp
/// @brief Dispatch decision core for Scheduler (#323): preemption + pick.

#include <kernel/task/scheduler.hpp>
#include <kernel/task/scheduler_queue_internal.hpp>
#include <kernel/task/scheduler_path.hpp>

namespace kernel {

using sched_queue::edf_preempt_candidate;
using sched_queue::edf_remove;

bool Scheduler::needs_switch() noexcept {
    if (all_tasks_.size() <= 1)
        return false;
    auto *current = current_task();
    if (!current || current->magic != TaskControlBlock::TCB_MAGIC)
        return false;
    if (current == own_idle())
        return false;

    // A blocked/terminated current must always yield (INV-801-READY-1).
    if (current->state != TaskState::READY &&
        current->state != TaskState::RUNNING)
        return true;

    // #19: EDF preemption adds a preemption source; cross-class stays RMS.
    if (edf_preempt_candidate() != nullptr)
        return true;

    uint64_t cur_eff = effective_priority(current);
    // O(1): check if any higher-priority task exists in the ready queue
    uint64_t highest_ready = rq_own().highest_ready_priority();
    return highest_ready > cur_eff;
}

TaskControlBlock *Scheduler::next_task(uint64_t floor_prio,
                                       uint64_t yield_target_id) noexcept {
    if (all_tasks_.size() <= 1) [[unlikely]]
        return own_idle();

    // #19: EDF candidate wins first (agrees with needs_switch).
    if (auto *edf_next = edf_preempt_candidate()) [[unlikely]] {
        edf_remove(*edf_next, sched_cpu());
        return edf_next;
    }
    // #667 INV-EDF-1/3: consume yield-release once; null head falls through.
    if (edf_yield_release_take(sched_cpu())) {
        if (auto *rel = sched_queue::edf_release_candidate()) {
            edf_remove(*rel, sched_cpu());
            kernel::dispatch_step(kernel::SchedDispatchSteps::Select);
            kernel::dispatch_step(kernel::SchedDispatchSteps::Dequeue);
            return rel;
        }
    }

    {
        // #25 C1: own queue only, no stealing.
        while (auto *candidate = rq_own().peek_highest()) {
            if (candidate == current_task() ||
                (candidate->state != TaskState::READY &&
                 candidate->state != TaskState::RUNNING) ||
                queue_target(*candidate) != sched_cpu()) [[unlikely]] {
            rq_own().dequeue_highest();
            continue;
        }
            // #801: reject lower head without dequeue; break to target fallback.
            if (floor_prio != 0 &&
                candidate->id != yield_target_id &&
                effective_priority(candidate) < floor_prio)
                break;
            kernel::dispatch_step(kernel::SchedDispatchSteps::Select);
            rq_own().dequeue_highest();
            kernel::dispatch_step(kernel::SchedDispatchSteps::Dequeue);
            return candidate;
        }
    }

    // #801: floored head stays queued; retry only the exact target (bitmap).
    TaskControlBlock *t =
        yield_target_id != 0 ? find_task(yield_target_id) : nullptr;
    if (t && TaskControlBlock::is_valid(t) && t != current_task() &&
        t->in_ready_queue_ && t->sched_policy != SchedPolicy::EDF &&
        (t->state == TaskState::READY || t->state == TaskState::RUNNING) &&
        queue_target(*t) == sched_cpu()) {
        kernel::dispatch_step(kernel::SchedDispatchSteps::Select);
        dequeue_ready(*t);
        kernel::dispatch_step(kernel::SchedDispatchSteps::Dequeue);
        return t;
    }
    return own_idle();
}

TaskControlBlock *Scheduler::next_task_below(uint64_t top) noexcept {
    // #598: lowest eligible non-idle READY level under top; mirrors next_task
    // eligibility, dropping ineligible heads; each iteration unlinks a node
    // or clears a bitmap bit, so the loop is finite.
    while (rq_own().has_ready()) {
        uint64_t lvl =
            rq_own().bitmap().lowest_starvable_below(top);
        if (lvl == PriorityMap::STARVABLE_NONE) {
            return nullptr;
        }
        TaskControlBlock *candidate = rq_own().dequeue_level(lvl);
        if (!candidate) {
            continue;
        }
        if (candidate == current_task() ||
            (candidate->state != TaskState::READY &&
             candidate->state != TaskState::RUNNING) ||
            queue_target(*candidate) != sched_cpu()) {
            continue;
        }
        return candidate;
    }
    // Unreachable under held scheduler_lock_; caller falls back to strict pick.
    return nullptr;
}

}  // namespace kernel
