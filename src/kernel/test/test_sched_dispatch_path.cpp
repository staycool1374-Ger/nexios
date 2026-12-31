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

/// @file test_sched_dispatch_path.cpp
/// @brief Dispatch-path segment tests (issue #347 Slice B): reschedule()
///        arm + next_task() select segments driven for real; skip-one-step
///        negative via the debug fault-injection mask. switch_to_task()'s
///        apply segment is file-static — exercised by the suite (observe
///        only) and covered by inspection. Every driven call is unwound
///        (arm cleared, dequeued candidate re-enqueued, tasks drained).

#include <test.hpp>
#include <logger.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/task/scheduler_path.hpp>
#include <kernel/core/path_tracer.hpp>
#include "test_sched_helpers.hpp"

using namespace kernel;
using namespace kernel::test;

namespace {

/// @brief Create + add two kernel tasks (low-prio current, high-prio peer).
/// @return True when both tasks are live and queued.
static bool make_dispatch_pair(TaskControlBlock *&out_current,
                               TaskControlBlock *&out_next) {
    // Priorities must stay within CONFIG_PRIORITY_CEILING (127) —
    // enqueue() indexes the level array directly (no clamp). Higher
    // number = higher priority (prio-11 starves prio-10, #242).
    out_current = TaskControlBlock::create(forever_entry, 10,
                                           TaskControlBlock::NO_PERIOD);
    out_next = TaskControlBlock::create(forever_entry, 100,
                                        TaskControlBlock::NO_PERIOD);
    if (out_current == nullptr || out_next == nullptr) {
        return false;
    }
    Scheduler::add_task(*out_current);
    Scheduler::add_task(*out_next);
    return true;
}

/// @brief Re-enqueue a candidate stolen by next_task() (never the idle task).
static void restore_dispatch_candidate(TaskControlBlock *picked) {
    if (picked != nullptr && picked != Scheduler::own_idle() &&
        TaskControlBlock::is_valid(picked)) {
        Scheduler::set_task_ready(*picked);
    }
}

static void test_sched_dispatch_arm_segment() {
    TaskControlBlock *t_cur = nullptr;
    TaskControlBlock *t_next = nullptr;
    JARVIS_ASSERT(make_dispatch_pair(t_cur, t_next));
    bool arm_chained = false;
    {
        ScopedCurrentTask cur(*t_cur);
        path_reset();
        Scheduler::reschedule();
        arm_chained = path_validate(k_dispatch_arm_expected);
        __atomic_store_n(&Scheduler::SwSlots::need_resched(), false,
                         __ATOMIC_RELEASE);
    }
    terminate_and_drain(*t_cur);
    terminate_and_drain(*t_next);
    path_reset();
    JARVIS_ASSERT(arm_chained);
}

static void test_sched_dispatch_select_segment() {
    TaskControlBlock *t_cur = nullptr;
    TaskControlBlock *t_next = nullptr;
    JARVIS_ASSERT(make_dispatch_pair(t_cur, t_next));
    bool select_chained = false;
    {
        ScopedCurrentTask cur(*t_cur);
        path_reset();
        TaskControlBlock *picked = Scheduler::next_task();
        select_chained = (picked != nullptr) &&
                         path_validate(k_dispatch_select_expected);
        restore_dispatch_candidate(picked);
        if (!t_cur->in_ready_queue_ && t_cur->state == TaskState::READY) {
            Scheduler::set_task_ready(*t_cur);
        }
    }
    terminate_and_drain(*t_cur);
    terminate_and_drain(*t_next);
    path_reset();
    JARVIS_ASSERT(select_chained);
}

static void test_sched_dispatch_skip_detected() {
#if defined(CONFIG_DEBUG)
    TaskControlBlock *t_cur = nullptr;
    TaskControlBlock *t_next = nullptr;
    JARVIS_ASSERT(make_dispatch_pair(t_cur, t_next));
    bool skip_detected = false;
    {
        ScopedCurrentTask cur(*t_cur);
        g_test_skip_dispatch_step = static_cast<uint64_t>(
            to_underlying(SchedDispatchSteps::Dequeue));
        path_reset();
        TaskControlBlock *picked = Scheduler::next_task();
        skip_detected =
            (picked != nullptr) &&
            !path_validate(k_dispatch_select_expected) &&
            path_validate(path_expected(SchedDispatchSteps::Select));
        g_test_skip_dispatch_step = 0;
        restore_dispatch_candidate(picked);
        if (!t_cur->in_ready_queue_ && t_cur->state == TaskState::READY) {
            Scheduler::set_task_ready(*t_cur);
        }
    }
    terminate_and_drain(*t_cur);
    terminate_and_drain(*t_next);
    path_reset();
    JARVIS_ASSERT(skip_detected);
#else
    // Release builds compile this TU too (mk/rules.mk SRC_CXX is
    // build-type independent) but g_test_skip_dispatch_step exists only
    // under CONFIG_DEBUG - the skip cannot be injected, so pass trivially
    // and keep the 4-test count row stable in both builds
    // (cf. test_release_build.cpp preprocessor-branch pattern).
    JARVIS_TEST_PASS();
#endif
}

static void test_sched_dispatch_registry_math() {
    JARVIS_ASSERT_EQ(
        path_expected(SchedDispatchSteps::Arm), k_dispatch_arm_expected);
    JARVIS_ASSERT_EQ(
        path_expected(SchedDispatchSteps::Select, SchedDispatchSteps::Dequeue),
        k_dispatch_select_expected);
    JARVIS_ASSERT_EQ(
        path_expected(SchedDispatchSteps::Validate,
                      SchedDispatchSteps::ChargeStamp,
                      SchedDispatchSteps::OwnerResolve,
                      SchedDispatchSteps::FrameGuard,
                      SchedDispatchSteps::Publish,
                      SchedDispatchSteps::ArmSwitch),
        k_dispatch_apply_expected);
    // Order sensitivity: swapping Select/Dequeue changes the value.
    JARVIS_ASSERT(k_dispatch_select_expected !=
                  path_expected(SchedDispatchSteps::Dequeue,
                                SchedDispatchSteps::Select));
}

/// @brief Create + add one queued task at @p prio (null on failure).
static TaskControlBlock *make_queued_task(uint64_t prio) {
    TaskControlBlock *t = TaskControlBlock::create(
        forever_entry, prio, TaskControlBlock::NO_PERIOD);
    if (t != nullptr) {
        Scheduler::add_task(*t);
    }
    return t;
}

/// @brief Re-queue the harness if a driven next_task() dropped it as the
///        current-task candidate (loop dequeues current before breaking).
static void restore_harness_queue(TaskControlBlock *harness) {
    if (harness != nullptr && !harness->in_ready_queue_ &&
        harness->state == TaskState::READY) {
        Scheduler::set_task_ready(*harness);
    }
}

static void test_yield_to_exempts_only_target() {
    // #801 INV-801-TOKEN-1: request_yield_to(target) keeps the floor for
    // every other bitmap candidate — the floored stray stays queued while
    // the exact target is dispatched via the fallback. The real harness
    // (prio 10) is the current task; a synthetic current in the queue
    // would itself head the bitmap and mask the stray.
    TaskControlBlock *harness = Scheduler::current_task();
    JARVIS_ASSERT(harness != nullptr);
    const uint64_t floor_prio = Scheduler::effective_priority(harness);
    JARVIS_ASSERT(floor_prio >= 10);
    TaskControlBlock *stray = make_queued_task(floor_prio - 5);
    TaskControlBlock *target = make_queued_task(floor_prio - 8);
    JARVIS_ASSERT(stray != nullptr && target != nullptr);
    JARVIS_ASSERT(Scheduler::set_sched_policy(*stray, SchedPolicy::FIXED));
    JARVIS_ASSERT(Scheduler::set_sched_policy(*target, SchedPolicy::FIXED));
    TaskControlBlock *picked = nullptr;
    bool stray_queued = false;
    {
        arch::IrqGuard guard{};
        picked = Scheduler::next_task(floor_prio, target->id);
        stray_queued = stray->in_ready_queue_ &&
                       stray->state == TaskState::READY;
    }
    const bool ok = (picked == target) && stray_queued;
    restore_harness_queue(harness);
    restore_dispatch_candidate(picked);
    terminate_and_drain(*stray);
    terminate_and_drain(*target);
    JARVIS_ASSERT(ok);
}

static void test_yield_to_fallback_when_head_floored() {
    // #801 INV-801-FALLBACK-1: with several floored heads above the target,
    // next_task() returns the exact target and leaves every head queued.
    TaskControlBlock *harness = Scheduler::current_task();
    JARVIS_ASSERT(harness != nullptr);
    const uint64_t floor_prio = Scheduler::effective_priority(harness);
    JARVIS_ASSERT(floor_prio >= 10);
    TaskControlBlock *head1 = make_queued_task(floor_prio - 4);
    TaskControlBlock *head2 = make_queued_task(floor_prio - 5);
    TaskControlBlock *target = make_queued_task(floor_prio - 8);
    JARVIS_ASSERT(head1 != nullptr && head2 != nullptr &&
                  target != nullptr);
    TaskControlBlock *picked = nullptr;
    bool heads_queued = false;
    {
        arch::IrqGuard guard{};
        picked = Scheduler::next_task(floor_prio, target->id);
        heads_queued = head1->in_ready_queue_ && head2->in_ready_queue_;
    }
    const bool ok = (picked == target) && heads_queued;
    restore_harness_queue(harness);
    restore_dispatch_candidate(picked);
    terminate_and_drain(*head1);
    terminate_and_drain(*head2);
    terminate_and_drain(*target);
    JARVIS_ASSERT(ok);
}

static void test_yield_any_zeroes_floor() {
    // #801: a pending request_yield_any() makes the tick pass floor 0
    // (scheduler_tick.cpp INV-TICK-FLOOR-1), so the highest bitmap head —
    // here below the current prio — is dispatched.
    TaskControlBlock *harness = Scheduler::current_task();
    JARVIS_ASSERT(harness != nullptr);
    const uint64_t floor_prio = Scheduler::effective_priority(harness);
    JARVIS_ASSERT(floor_prio >= 10);
    TaskControlBlock *stray = make_queued_task(floor_prio - 5);
    JARVIS_ASSERT(stray != nullptr);
    TaskControlBlock *picked = nullptr;
    {
        arch::IrqGuard guard{};
        picked = Scheduler::next_task(0, 0);
    }
    const bool ok = (picked == stray);
    restore_harness_queue(harness);
    restore_dispatch_candidate(picked);
    terminate_and_drain(*stray);
    JARVIS_ASSERT(ok);
}

static void test_yield_token_survives_unconsumed_tick() {
    // #801 INV-YIELD-LATCH-1: the handoff token is cleared only at the RMS
    // tail (consume_need_resched); a bare next_task() pick must not eat it.
    TaskControlBlock *harness = Scheduler::current_task();
    JARVIS_ASSERT(harness != nullptr);
    const uint64_t floor_prio = Scheduler::effective_priority(harness);
    JARVIS_ASSERT(floor_prio >= 10);
    TaskControlBlock *target = make_queued_task(floor_prio - 8);
    JARVIS_ASSERT(target != nullptr);
    bool survived = false;
    bool cleared = false;
    TaskControlBlock *picked = nullptr;
    {
        arch::IrqGuard guard{};
        Scheduler::SwSlots::request_yield_to(target->id);
        picked = Scheduler::next_task(floor_prio, target->id);
        survived = Scheduler::SwSlots::yield_target() == target->id &&
                   Scheduler::SwSlots::need_resched();
        // RMS-tail consume (scheduler_tick.cpp): the only clearing site.
        __atomic_store_n(&Scheduler::SwSlots::need_resched(), false,
                         __ATOMIC_RELEASE);
        __atomic_store_n(&Scheduler::SwSlots::yield_any(), false,
                         __ATOMIC_RELEASE);
        __atomic_store_n(&Scheduler::SwSlots::yield_target(), 0ULL,
                         __ATOMIC_RELEASE);
        cleared = !Scheduler::SwSlots::need_resched() &&
                  Scheduler::SwSlots::yield_target() == 0;
    }
    const bool ok = (picked == target) && survived && cleared;
    restore_harness_queue(harness);
    restore_dispatch_candidate(picked);
    terminate_and_drain(*target);
    JARVIS_ASSERT(ok);
}

} // namespace

void register_sched_dispatch_path_tests() {
    JARVIS_REGISTER_TEST(sched_dispatch_arm_segment);
    JARVIS_REGISTER_TEST(sched_dispatch_select_segment);
    JARVIS_REGISTER_TEST(sched_dispatch_skip_detected);
    JARVIS_REGISTER_TEST(sched_dispatch_registry_math);
    JARVIS_REGISTER_TEST(yield_to_exempts_only_target);
    JARVIS_REGISTER_TEST(yield_to_fallback_when_head_floored);
    JARVIS_REGISTER_TEST(yield_any_zeroes_floor);
    JARVIS_REGISTER_TEST(yield_token_survives_unconsumed_tick);
}
