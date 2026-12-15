/*
 * NexIOS RTOS — SMP waitpid timing supplement (#590)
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

/// @file test_smp_waitpid.cpp
/// @brief #590 SMP waitpid timing supplement (x86_64 only, -smp 2):
///        N~200 loop, parent CPU0, child pinned CPU1, child
///        self-terminates after a varying spin, parent waits. Timing
///        supplement only — never replaces the deterministic tests.

#if defined(CONFIG_ARCH_X86_64)

#include <test.hpp>
#include <logger.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/arch/x86_64/hal/smp.hpp>
#include <kernel/arch/cpu_context.hpp>
#include <kernel/arch/timer.hpp>
#include <kernel/arch/io.hpp>
#include <kernel/arch/irq_guard.hpp>
#include <kernel/syscall/syscall.hpp>
#include "test_sched_helpers.hpp"

using namespace kernel;

namespace {

struct PinnedWpCtx {
    uint64_t child_id_ = 0;
    uint64_t status_ = 0;
    uint64_t result_ = 0;
    uint64_t child_on_ = 0xFFFFFFFF;
    uint64_t child_spin_ = 0;
};

PinnedWpCtx g_wp{};

void pinned_wp_child_entry() {
    for (uint64_t i = 0; i < g_wp.child_spin_; ++i) {
        arch::pause();
    }
    g_wp.child_on_ = arch::cpu_index();
}

void pinned_wp_parent_entry() {
    const uint64_t ret = Syscall::handle(
        static_cast<uint64_t>(SyscallNumber::WAITPID), g_wp.child_id_,
        reinterpret_cast<uint64_t>(&g_wp.status_), 0, 0, nullptr);
    g_wp.result_ = (ret == g_wp.child_id_) ? 1 : 0;
}

}  // namespace

// Runmode: kernel
// Testidea: #590 SMP timing supplement — parent CPU0 waits while a
//        CPU1-pinned child self-terminates after a varying spin;
//        return == child id, status correct, parent not stranded.
// Input: 200-iteration loop, affinity-pinned pair, spin grows per iter.
// Expect: Correct collect each iteration (result 1, status 0); child
//         ran on CPU1 with -smp 2 (CPU0 without an AP); no stranding.
// Depends: set_affinity, waitpid collect, self-terminate
JARVIS_TEST(smp_waitpid_pinned_collect, "PRE: smp2 | POST: none") {
    const bool has_ap = smp::ap_count() > 0;
    const uint64_t want_on = has_ap ? 1 : 0;
    constexpr uint64_t kIters = 200;
    for (uint64_t it = 0; it < kIters; ++it) {
        g_wp = PinnedWpCtx{};
        g_wp.child_spin_ = it * 500;
        auto *parent =
            TaskControlBlock::create(pinned_wp_parent_entry, 20, 10);
        JARVIS_ASSERT_FMT(parent != nullptr,
                          "iter %lu: parent alloc failed", it);
        auto *child =
            TaskControlBlock::create(pinned_wp_child_entry, 11, 10);
        JARVIS_ASSERT_FMT(child != nullptr,
                          "iter %lu: child alloc failed", it);
        parent->add_child(child);
        g_wp.child_id_ = child->id;
        Scheduler::set_affinity(*parent, 0x1);
        Scheduler::set_affinity(*child, has_ap ? 0x2 : 0x1);
        {
            arch::IrqGuard guard;
            Scheduler::add_task(*parent);
            Scheduler::add_task(*child);
        }
        Scheduler::reschedule();
        kernel::test::wait_for_termination_safe(parent);
        kernel::test::terminate_and_drain2(parent, child);
        JARVIS_ASSERT_FMT(g_wp.result_ == 1,
                          "iter %lu: not collected", it);
        JARVIS_ASSERT_FMT(g_wp.status_ == 0,
                          "iter %lu: status %lu", it, g_wp.status_);
        JARVIS_ASSERT_FMT(g_wp.child_on_ == want_on,
                          "iter %lu: ran on %lu want %lu", it,
                          g_wp.child_on_, want_on);
        JARVIS_ASSERT_FMT(Scheduler::find_task(g_wp.child_id_) ==
                              nullptr,
                          "iter %lu: child not reaped", it);
    }
    JARVIS_TEST_PASS();
}

void register_smp_waitpid_tests() {
    Logger::info("Registering smp_waitpid tests");
    JARVIS_REGISTER_TEST(smp_waitpid_pinned_collect);
}

#endif // defined(CONFIG_ARCH_X86_64)
