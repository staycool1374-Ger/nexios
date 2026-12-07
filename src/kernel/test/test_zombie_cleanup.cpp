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

/// @file test_zombie_cleanup.cpp
/// @brief ZombieList deferred cleanup tests.

#include <test.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/scheduler_integrity.hpp>
#include <kernel/task/task.hpp>
#include <kernel/task/scheduler_errors.hpp>
#include <kernel/arch/timer.hpp>
#include <kernel/arch/io.hpp>
#include <kernel/arch/irq_guard.hpp>
#include <kernel/arch/cpu_context.hpp>
#include <kernel/ipc/death_notify.hpp>
#include <logger.hpp>

#include "test_sched_helpers.hpp"

using namespace kernel;
using namespace kernel::test;
using kernel::sched_verify::late_corpse_release_count;
using kernel::sched_verify::stale_task_ref_count;

// --- self-terminating entry ---
static void self_term_entry() {
    Scheduler::terminate(*Scheduler::current_task(), 42);
    for (;;) arch::hlt();
}

// Runmode: kernel
// Testidea: A task that explicitly self-terminates reaches the zombie list
// and idle cleanup frees it.  Tests the self-termination path in
// Scheduler::terminate() which calls release_zombie() before switch_away.
// Input: Create task that calls terminate(self, 42).  Wait for it to run.
// Expect: task state == TERMINATED, exit_code == 42, zombie_count incremented.
// Depends: Scheduler terminate self-path, TaskControlBlock, release_zombie
JARVIS_TEST(test_release_zombie_self, "PRE: none | POST: none") {
    auto *task = TaskControlBlock::create(self_term_entry, 20, 10);
    JARVIS_ASSERT(task != nullptr);
    // Pinned FIXED (issue #19): dispatches by priority exactly as pre-EDF
    // (20 > harness 10); EDF would also dispatch it but the zombie-count
    // asserts below assume no mid-test double-append races.
    JARVIS_ASSERT(Scheduler::set_sched_policy(*task, SchedPolicy::FIXED));
    Scheduler::add_task(*task);

    for (int h = 0; h < 50 && task->state != TaskState::TERMINATED; ++h) {
        Scheduler::reschedule();
        arch::hlt();
    }

    JARVIS_ASSERT(task->state == TaskState::TERMINATED);
    JARVIS_ASSERT(task->exit_code == 42);
    JARVIS_ASSERT(Scheduler::zombie_count() > 0);

    Scheduler::drain_zombie_list();
    JARVIS_ASSERT(Scheduler::zombie_count() == 0);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: When zombie_count exceeds CONFIG_ZOMBIE_STARVATION_LIMIT,
// the on_tick watchdog force-flushes a batch.
// Input: Create LIMIT+2 tasks, terminate all.  Spin-wait >100 ticks.
// Expect: zombie_count drops below the initial count after watchdog fires.
// Depends: Scheduler on_tick watchdog, flush_zombies
JARVIS_TEST(test_zombie_starvation_watchdog, "PRE: none | POST: none") {
    uint64_t const COUNT = CONFIG_ZOMBIE_STARVATION_LIMIT + 2;
    TaskControlBlock *tasks[COUNT];
    for (uint64_t i = 0; i < COUNT; ++i) {
        tasks[i] = TaskControlBlock::create([]() {}, 5, 10);
        JARVIS_ASSERT(tasks[i] != nullptr);
        // Pinned FIXED (issue #19): counting fixtures must not dispatch
        // mid-loop (see zombie_drain_multiple above).
        JARVIS_ASSERT(
            Scheduler::set_sched_policy(*tasks[i], SchedPolicy::FIXED));
        Scheduler::add_task(*tasks[i]);
    }
    for (uint64_t i = 0; i < COUNT; ++i)
        Scheduler::terminate(*tasks[i], 0);

    uint64_t initial = Scheduler::zombie_count();
    JARVIS_ASSERT(initial == COUNT);

    // Wait 300+ ticks so the watchdog fires at least twice
    // (fires every 100 ticks, flushes up to LIMIT/2 per shot).
    for (int h = 0; h < 300; ++h)
        arch::hlt();

    uint64_t remaining = Scheduler::zombie_count();
    JARVIS_ASSERT_FMT(remaining < initial,
                      "Watchdog did not flush: %lu remaining (initial %lu)",
                      remaining, initial);

    Scheduler::drain_zombie_list();
    JARVIS_ASSERT(Scheduler::zombie_count() == 0);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Terminate a task and verify idle cleanup_step frees its resources.
// Input: Create a kernel task, add to scheduler, terminate.
// Expect: clean_step pops the zombie, cleanup + MemPool::free runs.
// Depends: Scheduler, TaskControlBlock, MemPool, PMM
JARVIS_TEST(zombie_cleanup_step_frees_resources, "PRE: none | POST: none") {
    auto *task = TaskControlBlock::create([]() {}, 5, 10);
    JARVIS_ASSERT(task != nullptr);
    // Pinned FIXED (same hazard as zombie_drain_multiple): the default EDF
    // policy lets a tick dispatch the task mid-test; it would self-terminate
    // and the explicit terminate() below would double-append the zombie
    // (release_zombie has no idempotency guard), so cleanup_step's single
    // pop leaves zombie_count()==1. FIXED keeps the task queued below the
    // prio-10 harness, so no tick can dispatch it before terminate().
    JARVIS_ASSERT(Scheduler::set_sched_policy(*task, SchedPolicy::FIXED));
    Scheduler::add_task(*task);

    Scheduler::terminate(*task, 0);

    // The zombie is in the zombie list.  Simulate idle cleanup.
    Scheduler::cleanup_step();

    // After cleanup_step, the TCB's resources should be returned to PMM.
    // The TCB itself (one MemPool block) is freed, but MemPool keeps it
    // internally — PMM pages freed by cleanup (kernel stack, page tables)
    // are the observable change.
    JARVIS_ASSERT(Scheduler::zombie_count() == 0);

    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Verify that drain_zombie_list frees multiple zombies at once.
// Input: Create 3 tasks, terminate them all.
// Expect: drain_zombie_list frees all 3; zombie count reaches 0.
// Depends: Scheduler, TaskControlBlock
JARVIS_TEST(zombie_drain_multiple, "PRE: none | POST: none") {
    TaskControlBlock *tasks[3];
    for (uint64_t i = 0; i < 3; ++i) {
        tasks[i] = TaskControlBlock::create([]() {}, 5, 10);
        JARVIS_ASSERT(tasks[i] != nullptr);
        // Pinned FIXED (issue #19): counting fixtures must not dispatch
        // mid-loop (an EDF dispatch would self-terminate them and the
        // loop's terminate() would double-append zombies).
        JARVIS_ASSERT(
            Scheduler::set_sched_policy(*tasks[i], SchedPolicy::FIXED));
        Scheduler::add_task(*tasks[i]);
    }

    for (uint64_t i = 0; i < 3; ++i)
        Scheduler::terminate(*tasks[i], 0);

    JARVIS_ASSERT(Scheduler::zombie_count() == 3);

    Scheduler::drain_zombie_list();
    JARVIS_ASSERT(Scheduler::zombie_count() == 0);

    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #593 terminate_err refusal is side-effect-free —
//        planting the target as current on a spare CPU makes the
//        funnel refuse with REMOTE_CURRENT and leave the target
//        untouched: state READY, still queued, still registered.
// Input: Live queued spare; remote-current plant; terminate_err.
// Expect: REMOTE_CURRENT; READY + queued + findable, unchanged.
// Depends: is_current_on_any_cpu gate, terminate_err
// Pseudocode: add spare (READY); plant cpu1.current; refuse;
// assert untouched; restore slot; terminate + drain.
JARVIS_TEST(terminate_err_refusal_leaves_target_untouched, "PRE: none | POST: none") {
    static uint64_t g_ret = 0;
    static uint64_t g_ready = 0;
    static uint64_t g_queued = 0;
    static uint64_t g_found = 0;
    g_ret = g_ready = g_queued = g_found = 0;

    auto *spare = TaskControlBlock::create(
        []() {
            for (;;)
                arch::hlt();
        },
        20, 10);
    if (!spare)
        return;
    {
        // Whole sequence under IF=0: no tick can dispatch the spare
        // between add and assert (it would leave the ready queue and
        // make the queued assertion racy).
        arch::IrqGuard guard{};
        Scheduler::add_task(*spare);
        // Plant as current-on-CPU1 (UP box: CPU1 never runs, so the
        // slot is inert except for the spare-any-current scan).
        auto &c1 = kernel::cpu_ctx(1);
        TaskControlBlock *saved = c1.current;
        c1.current = spare;
        g_ret = static_cast<uint64_t>(Scheduler::terminate_err(
            *spare, 0, kernel::ipc::DeathCause::Admin));
        g_ready = (spare->state == TaskState::READY) ? 1ULL : 0ULL;
        // Queued means bitmap OR EDF list (periodic targets route to
        // the EDF list exclusively — no bitmap flag).
        g_queued = (spare->in_ready_queue_ || spare->in_edf_queue_)
                       ? 1ULL
                       : 0ULL;
        g_found = (Scheduler::find_task(spare->id) == spare) ? 1ULL
                                                             : 0ULL;
        c1.current = saved;
    }
    Scheduler::terminate(*spare, 0);
    Scheduler::drain_zombie_list();

    JARVIS_ASSERT_EQ(
        static_cast<uint64_t>(errors::SCHED_ERR_REMOTE_CURRENT), g_ret);
    JARVIS_ASSERT_EQ(1ULL, g_ready);
    JARVIS_ASSERT_EQ(1ULL, g_queued);
    JARVIS_ASSERT_EQ(1ULL, g_found);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: A TERMINATED-but-unreleased corpse (sys_exit marked it, never
//           ran release_zombie) handed to terminate_err is released exactly
//           once by the #672 late-corpse leg, with no refusal WARN.
// Input: create_forever_task; force state = TERMINATED (models sys_exit's
//        mark); record late_corpse_release_count / stale_task_ref_count bases.
// Expect: terminate_err == OK; late latch +1; stale latch UNCHANGED
//         (INV-672-7); snapshot_zombies == 1; a second terminate_err ==
//         STALE_REF and zombies STILL 1 (no double push); after
//         drain_zombie_list the TCB block is invalid (reaped) and the
//         ResourceTracker delta is 0 (snapshot/restore).
// Depends: terminate_err late-corpse leg (#672), release_zombie idempotency
//          (#614), zombie list, MemPool
// Pseudocode: t = create_forever_task; base = latches();
//             t->state = TERMINATED;   // sys_exit shape, no release
//             assert terminate_err(t, 7) == OK;
//             assert late == base + 1; assert stale == stale_base;
//             assert snapshot_zombies(buf, 4) == 1;
//             assert terminate_err(t, 7) == STALE_REF;
//             assert snapshot_zombies(buf, 4) == 1;  // no double push
//             drain_zombie_list();
//             assert !is_valid(t);  // freed + poisoned
JARVIS_TEST(terminate_late_corpse_releases, "PRE: none | POST: none") {
    TaskControlBlock *corpse = create_forever_task(20, 10);
    JARVIS_ASSERT(corpse != nullptr);
    TaskControlBlock *zombies[4]{};
    const uint64_t late_base = late_corpse_release_count();
    const uint64_t stale_base = stale_task_ref_count();
    // Model sys_exit: the TERMINATED mark WITHOUT release_zombie.
    corpse->state = TaskState::TERMINATED;

    const errors::SchedulerError first_err =
        Scheduler::terminate_err(*corpse, 7);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(errors::SCHED_ERR_OK),
                     static_cast<uint64_t>(first_err));
    JARVIS_ASSERT_EQ(late_base + 1, late_corpse_release_count());
    // INV-672-7: a legal late release is INFO, never a refusal.
    JARVIS_ASSERT_EQ(stale_base, stale_task_ref_count());
    JARVIS_ASSERT_EQ(1ULL, Scheduler::snapshot_zombies(zombies, 4));

    // Idempotent re-entry: the corpse is unregistered now, so the funnel
    // refuses and never re-appends to the zombie list.
    const errors::SchedulerError second_err =
        Scheduler::terminate_err(*corpse, 7);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(errors::SCHED_ERR_STALE_REF),
                     static_cast<uint64_t>(second_err));
    JARVIS_ASSERT_EQ(1ULL, Scheduler::snapshot_zombies(zombies, 4));

    Scheduler::drain_zombie_list();
    JARVIS_ASSERT(!TaskControlBlock::is_valid(corpse));
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: A REAPED corpse reference is refused fail-closed with zero
//           mutation (cleanup owns that block) and never counts as a
//           late-corpse release.
// Input: create_forever_task; force state = REAPED; record latch bases.
// Expect: terminate_err == ZOMBIE; late latch unchanged; stale latch +1;
//         snapshot_zombies == 0 (nothing appended).  Fixture then restored
//         to READY and terminated + drained so it cannot leak.
// Depends: terminate_err #668/#672 classification, note_stale_task_ref
// Pseudocode: t = create_forever_task; t->state = REAPED;
//             assert terminate_err(t, 0) == ZOMBIE;
//             assert late unchanged; assert stale + 1;
//             assert snapshot_zombies(buf, 4) == 0;
//             t->state = READY; terminate_and_drain(t);
JARVIS_TEST(terminate_reaped_corpse_refused, "PRE: none | POST: none") {
    TaskControlBlock *reaped = create_forever_task(20, 10);
    JARVIS_ASSERT(reaped != nullptr);
    TaskControlBlock *zombies[4]{};
    const uint64_t late_base = late_corpse_release_count();
    const uint64_t stale_base = stale_task_ref_count();
    reaped->state = TaskState::REAPED;

    const errors::SchedulerError err = Scheduler::terminate_err(*reaped, 0);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(errors::SCHED_ERR_ZOMBIE),
                     static_cast<uint64_t>(err));
    JARVIS_ASSERT_EQ(late_base, late_corpse_release_count());
    JARVIS_ASSERT_EQ(stale_base + 1, stale_task_ref_count());
    JARVIS_ASSERT_EQ(0ULL, Scheduler::snapshot_zombies(zombies, 4));

    // Fixture cleanup: restore to a live state, then terminate + drain.
    reaped->state = TaskState::READY;
    terminate_and_drain(*reaped);
    JARVIS_TEST_PASS();
}

void register_zombie_cleanup_tests() {
    Logger::info("Registering zombie cleanup tests");
    JARVIS_REGISTER_TEST(zombie_cleanup_step_frees_resources);
    JARVIS_REGISTER_TEST(zombie_drain_multiple);
    JARVIS_REGISTER_TEST(test_release_zombie_self);
    JARVIS_REGISTER_TEST(test_zombie_starvation_watchdog);
    JARVIS_REGISTER_TEST(terminate_err_refusal_leaves_target_untouched);
    JARVIS_REGISTER_TEST(terminate_late_corpse_releases);
    JARVIS_REGISTER_TEST(terminate_reaped_corpse_refused);
}
