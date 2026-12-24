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

/// @file test_sched_model.cpp
/// @brief Model-based external invariant driver for #748: deterministic
///        seeded sequences over a small real task set (admit, block, wake,
///        re-prioritise, terminate, quiesce-window observation) checking the
///        state/transition invariants in prompts/sched-state-model.md after
///        every step. Zero production edits; ResourceTracker delta via the
///        harness snapshot_restore().

#include <test.hpp>
#include <logger.hpp>
#include <lib/scope_guard.hpp>
#include <kernel/arch/irq_guard.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/scheduler_lock_guard.hpp>
#include <kernel/task/task.hpp>
#include "test_sched_helpers.hpp"

using namespace kernel;

namespace {

constexpr size_t kModelTasks = 4;
struct ModelStepCounts {
    uint64_t admits = 0;
    uint64_t blocks = 0;
    uint64_t wakes = 0;
    uint64_t reprios = 0;
    uint64_t terminates = 0;
    uint64_t quiesce_observations = 0;
};

struct ModelState {
    TaskControlBlock *tasks[kModelTasks] = {};
    ModelStepCounts counts{};
};

uint64_t xorshift64(uint64_t &state) noexcept {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
}

void model_assert_invariants(const ModelState &model, uint64_t step) {
    arch::IrqGuard guard{};
    JARVIS_ASSERT_FMT(Scheduler::quiesce_depth() == 0,
                      "step %lu: quiesce_depth != 0", step);
    for (size_t i = 0; i < kModelTasks; ++i) {
        const TaskControlBlock *t = model.tasks[i];
        if (t == nullptr || !TaskControlBlock::is_valid(t)) {
            continue;
        }
        const bool on_rq = t->in_ready_queue_;
        const bool on_edf = t->in_edf_queue_;
        JARVIS_ASSERT_FMT(!(on_rq && on_edf),
                          "step %lu task %lu: double queue residence",
                          step, i);
        JARVIS_ASSERT_FMT((t->state == TaskState::READY) ==
                              (on_rq || on_edf),
                          "step %lu task %lu: state=%u vs rq=%u edf=%u",
                          step, i, static_cast<unsigned>(t->state),
                          on_rq, on_edf);
        if (on_rq || on_edf) {
            JARVIS_ASSERT_FMT(Scheduler::is_queued_on(*t, 0),
                              "step %lu task %lu: queued flag without link",
                              step, i);
        }
        const bool is_cur = Scheduler::is_current_on_any_cpu(t);
        JARVIS_ASSERT_FMT((t->state == TaskState::RUNNING) == is_cur,
                          "step %lu task %lu: RUNNING/current mismatch",
                          step, i);
        JARVIS_ASSERT_FMT(!is_cur ||
                              (t->state != TaskState::TERMINATED &&
                               t->state != TaskState::REAPED),
                          "step %lu task %lu: dead task is current",
                          step, i);
    }
    TaskControlBlock *zombies[CONFIG_MAX_TASKS] = {};
    const uint64_t zc =
        Scheduler::snapshot_zombies(zombies, CONFIG_MAX_TASKS);
    JARVIS_ASSERT_FMT(zc <= CONFIG_MAX_TASKS,
                      "step %lu: zombie snapshot overflow %lu", step, zc);
    JARVIS_ASSERT_FMT(zc == Scheduler::zombie_count(),
                      "step %lu: zombie count mismatch %lu vs %lu",
                      step, zc, Scheduler::zombie_count());
    for (uint64_t z = 0; z < zc; ++z) {
        TaskControlBlock *t = zombies[z];
        JARVIS_ASSERT(t != nullptr);
        JARVIS_ASSERT(TaskControlBlock::is_valid(t));
        size_t model_idx = kModelTasks;
        for (size_t i = 0; i < kModelTasks; ++i) {
            if (model.tasks[i] == t) {
                model_idx = i;
            }
        }
        JARVIS_ASSERT_FMT(t->state == TaskState::TERMINATED,
                          "step %lu: non-TERMINATED task on zombie list "
                          "(id=%lu state=%u gen=%u model_idx=%lu)",
                          step, t->id, static_cast<unsigned>(t->state),
                          t->generation, model_idx);
        JARVIS_ASSERT_FMT(!t->in_ready_queue_ && !t->in_edf_queue_,
                          "step %lu: queued task on zombie list", step);
        JARVIS_ASSERT_FMT(!Scheduler::is_current_on_any_cpu(t),
                          "step %lu: current task on zombie list", step);
    }
}

template <typename Predicate>
size_t pick_eligible(const ModelState &model, uint64_t &rnd,
                     Predicate pred) noexcept {
    size_t candidates[kModelTasks] = {};
    size_t count = 0;
    for (size_t i = 0; i < kModelTasks; ++i) {
        if (pred(model.tasks[i])) {
            candidates[count++] = i;
        }
    }
    if (count == 0) {
        return kModelTasks;
    }
    return candidates[static_cast<size_t>(xorshift64(rnd) % count)];
}

constexpr bool is_live(const TaskControlBlock *t) noexcept {
    return t != nullptr && TaskControlBlock::is_valid(t) &&
           t->state != TaskState::TERMINATED && t->state != TaskState::REAPED;
}

void model_reset_isolation() noexcept {
    Scheduler::reset_deferred_kills_for_test();
    Scheduler::reset_zombie_list();
}

void model_step(ModelState &model, uint64_t seed, uint64_t step) {
    uint64_t rnd = seed;
    // Round-robin op schedule with seeded eligible-task selection: every
    // transition class is exercised deterministically without PRNG luck.
    const uint64_t op = step % 6ULL;
    size_t idx = kModelTasks;
    if (op == 0) {
        idx = pick_eligible(model, rnd,
                            [](const TaskControlBlock *t) { return t == nullptr; });
    } else if (op == 1) {
        idx = pick_eligible(model, rnd, [](const TaskControlBlock *t) {
            return is_live(t) && t->state == TaskState::READY;
        });
    } else if (op == 2) {
        idx = pick_eligible(model, rnd, [](const TaskControlBlock *t) {
            return is_live(t) && t->state == TaskState::BLOCKED;
        });
    } else if (op == 3 || op == 4) {
        idx = pick_eligible(model, rnd, is_live);
    }
    if (idx == kModelTasks) {
        model_assert_invariants(model, step);
        ++model.counts.quiesce_observations;
        return;
    }
    TaskControlBlock *&t = model.tasks[idx];
    if (op == 0) {
        // Admit below harness priority (10) so the model controller stays
        // dispatched and observes a stable task set.
        const uint64_t prio = 3ULL + (xorshift64(rnd) % 6ULL);
        // Aperiodic fixture: avoids watchdog/deadline budget defer_kill
        // intents on the model tasks while keeping them below harness prio.
        t = TaskControlBlock::create([]() {}, prio, 0);
        JARVIS_ASSERT(t != nullptr);
        Scheduler::add_task(*t);
        ++model.counts.admits;
    } else if (op == 1) {
        {
            arch::IrqGuard irq{};
            SchedulerLockGuard lock(Scheduler::scheduler_lock_ref());
            t->state = TaskState::BLOCKED;
            Scheduler::dequeue_ready(*t);
        }
        ++model.counts.blocks;
    } else if (op == 2) {
        Scheduler::set_task_ready(*t);
        ++model.counts.wakes;
    } else if (op == 3) {
        const uint64_t prio = 3ULL + (xorshift64(rnd) % 6ULL);
        Scheduler::set_priority(*t, prio);
        ++model.counts.reprios;
    } else {
        const errors::SchedulerError err =
            Scheduler::terminate_err(*t, 0);
        JARVIS_ASSERT(err == errors::SCHED_ERR_OK ||
                      err == errors::SCHED_ERR_STALE_REF ||
                      err == errors::SCHED_ERR_ZOMBIE ||
                      err == errors::SCHED_ERR_REMOTE_CURRENT);
        Scheduler::drain_zombie_list();
        if (!is_live(t)) {
            t = nullptr;
        }
        ++model.counts.terminates;
    }
    model_assert_invariants(model, step);
}

void run_seeded_model(uint64_t seed, uint64_t steps) {
    model_reset_isolation();
    ModelState model{};
    auto guard = ScopeGuard([&]() {
        for (size_t i = 0; i < kModelTasks; ++i) {
            TaskControlBlock *t = model.tasks[i];
            if (t != nullptr && TaskControlBlock::is_valid(t)) {
                kernel::test::terminate_and_drain(*t);
            }
        }
        Scheduler::drain_zombie_list();
    });
    model_assert_invariants(model, 0);
    for (uint64_t step = 1; step <= steps; ++step) {
        uint64_t step_seed = seed ^ (step * 0x9E3779B97F4A7C15ULL);
        model_step(model, step_seed, step);
    }
    // Ensure the seeded sequence actually exercised every transition class.
    JARVIS_ASSERT(model.counts.admits > 0);
    JARVIS_ASSERT(model.counts.blocks > 0);
    JARVIS_ASSERT(model.counts.wakes > 0);
    JARVIS_ASSERT(model.counts.reprios > 0);
    JARVIS_ASSERT(model.counts.terminates > 0);
    JARVIS_ASSERT(model.counts.quiesce_observations > 0);
    JARVIS_TEST_PASS();
}

} // namespace

// Runmode: kernel
// Testidea: deterministic seeded sequence #1 (seed 0x19001, 48 steps) over
//           4 real tasks; assert INV-STATE-QUEUE, INV-QUEUE-PRESENCE,
//           INV-CURRENT-STATE, INV-ZOMBIE and INV-QUIESCATE after every step.
// Input: seeded xorshift64 op stream (admit/block/wake/reprio/terminate).
// Expect: zero invariant violations, every op class exercised.
// Depends: Scheduler, TaskControlBlock, prompts/sched-state-model.md
JARVIS_TEST(sched_model_seeded_sequence_a, "PRE: none | POST: none") {
    run_seeded_model(0x19001ULL, 48);
}

// Runmode: kernel
// Testidea: deterministic seeded sequence #2 (seed 0x74802, 64 steps) with
//           a distinct interleaving to cover repeated reap/re-admit cycles.
// Input: seeded xorshift64 op stream.
// Expect: zero invariant violations, every op class exercised.
// Depends: Scheduler, TaskControlBlock, prompts/sched-state-model.md
JARVIS_TEST(sched_model_seeded_sequence_b, "PRE: none | POST: none") {
    run_seeded_model(0x74802ULL, 64);
}

// Runmode: kernel
// Testidea: adversarial kill of a BLOCKED (dequeued) task; invariants must
//           hold after each transition: admit -> block -> terminate ->
//           zombie drain -> re-admit in the reclaimed slot.
// Input: one real kernel task with a real BLOCKED/dequeued window.
// Expect: TERMINATED never READY/current, zombie count balances, re-admit
//         reuses the slot cleanly with zero ResourceTracker delta.
// Depends: Scheduler::terminate_err, drain_zombie_list
JARVIS_TEST(sched_model_adversarial_kill_blocked_task,
            "PRE: none | POST: none") {
    model_reset_isolation();
    ModelState model{};
    auto guard = ScopeGuard([&]() {
        for (size_t i = 0; i < kModelTasks; ++i) {
            TaskControlBlock *t = model.tasks[i];
            if (t != nullptr && TaskControlBlock::is_valid(t)) {
                kernel::test::terminate_and_drain(*t);
            }
        }
        Scheduler::drain_zombie_list();
    });
    model_assert_invariants(model, 0);
    JARVIS_ASSERT_EQ(0ULL, Scheduler::zombie_count());
    auto *t = TaskControlBlock::create([]() {}, 5, 0);
    JARVIS_ASSERT(t != nullptr);
    model.tasks[0] = t;
    Scheduler::add_task(*t);
    model_assert_invariants(model, 1);
    {
        arch::IrqGuard irq{};
        SchedulerLockGuard lock(Scheduler::scheduler_lock_ref());
        t->state = TaskState::BLOCKED;
        Scheduler::dequeue_ready(*t);
    }
    model_assert_invariants(model, 2);
    JARVIS_ASSERT_FMT(Scheduler::find_task(t->id) == t,
                      "adversarial target id=%lu not registry occupant",
                      t->id);
    JARVIS_ASSERT_EQ(errors::SCHED_ERR_OK,
                     Scheduler::terminate_err(*t, 0));
    model_assert_invariants(model, 3);
    Scheduler::drain_zombie_list();
    model.tasks[0] = nullptr;
    model_assert_invariants(model, 4);
    auto *again = TaskControlBlock::create([]() {}, 6, 0);
    JARVIS_ASSERT(again != nullptr);
    model.tasks[1] = again;
    Scheduler::add_task(*again);
    model_assert_invariants(model, 5);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: quiesce-equivalent atomic observation window — with IRQs masked,
//           every invariant holds across a 16-iteration tick-advancing loop
//           and quiesce_depth remains 0 outside real quiesce.
// Input: 2 real tasks (one READY, one BLOCKED/dequeued).
// Expect: no invariant drift across ticks; ResourceTracker delta 0.
// Depends: Scheduler::quiesce_depth, IrqGuard, Arch::Timer
JARVIS_TEST(sched_model_quiesce_window_observations,
            "PRE: none | POST: none") {
    model_reset_isolation();
    ModelState model{};
    auto guard = ScopeGuard([&]() {
        for (size_t i = 0; i < kModelTasks; ++i) {
            TaskControlBlock *t = model.tasks[i];
            if (t != nullptr && TaskControlBlock::is_valid(t)) {
                kernel::test::terminate_and_drain(*t);
            }
        }
        Scheduler::drain_zombie_list();
    });
    model.tasks[0] = TaskControlBlock::create([]() {}, 4, 0);
    model.tasks[1] = TaskControlBlock::create([]() {}, 7, 0);
    JARVIS_ASSERT(model.tasks[0] != nullptr);
    JARVIS_ASSERT(model.tasks[1] != nullptr);
    Scheduler::add_task(*model.tasks[0]);
    Scheduler::add_task(*model.tasks[1]);
    {
        arch::IrqGuard irq{};
        SchedulerLockGuard lock(Scheduler::scheduler_lock_ref());
        model.tasks[1]->state = TaskState::BLOCKED;
        Scheduler::dequeue_ready(*model.tasks[1]);
    }
    for (uint64_t i = 0; i < 16; ++i) {
        model_assert_invariants(model, i);
        arch::hlt();
    }
    model_assert_invariants(model, 16);
    JARVIS_TEST_PASS();
}

void register_sched_model_tests() {
    Logger::info("Registering scheduler model tests");
    JARVIS_REGISTER_TEST(sched_model_seeded_sequence_a);
    JARVIS_REGISTER_TEST(sched_model_seeded_sequence_b);
    JARVIS_REGISTER_TEST(sched_model_adversarial_kill_blocked_task);
    JARVIS_REGISTER_TEST(sched_model_quiesce_window_observations);
}
