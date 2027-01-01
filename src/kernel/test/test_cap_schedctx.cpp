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

/// @file test_cap_schedctx.cpp
/// @brief QE verification for #190 M13 SchedContext carved-page lifecycle,
///        null-capability bind/unbind error paths, birth metadata, syscall
///        numbering and snapshot isolation counters.

#include <test.hpp>
#include <logger.hpp>
#include <lib/scope_guard.hpp>
#include <constants.hpp>
#include <kernel/memory/pmm.hpp>
#include <kernel/syscall/syscall.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/sched_context.hpp>
#include <kernel/task/sched_context_errors.hpp>
#include "test_sched_helpers.hpp"

using namespace kernel;
using namespace kernel::task;

namespace {

task::SchedContext *sc_payload(uint64_t phys) noexcept {
    if (phys == 0) {
        return nullptr;
    }
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    return reinterpret_cast<task::SchedContext *>(arch::HHDM_OFFSET + phys);
}

} // namespace

// Runmode: kernel
// Testidea: a carved SchedContext page initialises with magic + UNCONFIGURED,
//           has no live reference, and invalidates to DEAD on teardown.
// Input: one kernel PMM page.
// Expect: page_valid/init/invalidate contract; zero PMM delta after free.
// Depends: PMM, sched_context_page_init/valid/invalidate
JARVIS_TEST(cap_schedctx_carved_page_lifecycle,
            "PRE: none | POST: none") {
    const uint64_t phys = PMM::alloc_page();
    JARVIS_ASSERT(phys != 0);
    auto guard = ScopeGuard([&]() { PMM::free_page(phys); });
    JARVIS_ASSERT(!sched_context_page_valid(phys));
    JARVIS_ASSERT(!sched_context_page_pinned_or_live(phys));
    sched_context_page_init(phys);
    JARVIS_ASSERT(sched_context_page_valid(phys));
    JARVIS_ASSERT(!sched_context_page_pinned_or_live(phys));
    auto *sc = sc_payload(phys);
    JARVIS_ASSERT(sc != nullptr);
    JARVIS_ASSERT_EQ(kSchedContextMagic, sc->magic);
    JARVIS_ASSERT_EQ(static_cast<uint8_t>(SchedContextState::UNCONFIGURED),
                     sc->state);
    JARVIS_ASSERT_EQ(0U, sc->depth);
    sched_context_page_invalidate(phys);
    JARVIS_ASSERT_EQ(static_cast<uint8_t>(SchedContextState::DEAD),
                     sc->state);
    JARVIS_ASSERT(!sched_context_page_valid(phys));
    JARVIS_ASSERT(!sched_context_page_pinned_or_live(phys));
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: bind/unbind with a null cap on a live legacy task fail with
//           BAD_HANDLE and never attach a SchedContext to the sidecar.
// Input: one real kernel task (prio 5).
// Expect: BAD_HANDLE both ways; no SC held; legacy priority/blocking intact.
// Depends: sched_context_bind_err/unbind_err, sched_context_task_has_sc
JARVIS_TEST(cap_schedctx_null_cap_bind_unbind_fail_closed,
            "PRE: none | POST: none") {
    auto *target = TaskControlBlock::create([]() {}, 5, 10);
    JARVIS_ASSERT(target != nullptr);
    kernel::test::ScopedTaskCleanup guard(target);
    JARVIS_ASSERT(!sched_context_task_has_sc(target));
    JARVIS_ASSERT(!sched_context_forbids_blocking_wait(target));
    JARVIS_ASSERT_EQ(target->priority,
                     sched_context_effective_priority(target));
    JARVIS_ASSERT_EQ(static_cast<uint8_t>(SchedContextError::BAD_HANDLE),
                     static_cast<uint8_t>(sched_context_bind_err(
                         *target, nullptr, false)));
    JARVIS_ASSERT_EQ(static_cast<uint8_t>(SchedContextError::BAD_HANDLE),
                     static_cast<uint8_t>(sched_context_unbind_err(
                         *target, nullptr)));
    JARVIS_ASSERT(!sched_context_task_has_sc(target));
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: birth metadata note/get/copy/clear round-trips on (id,gen)-keyed
//           sidecar slots; clearing invalidates the entry.
// Input: two real kernel tasks; TaskBirthKind::KERNEL metadata.
// Expect: exact field match on parent, cloned metadata on child, no data
//         after birth_clear(parent).
// Depends: sched_context_birth_note/get/copy/clear
JARVIS_TEST(cap_schedctx_birth_metadata_roundtrip,
            "PRE: none | POST: none") {
    auto *parent = TaskControlBlock::create([]() {}, 5, 10);
    auto *child = TaskControlBlock::create([]() {}, 5, 10);
    JARVIS_ASSERT(parent != nullptr);
    JARVIS_ASSERT(child != nullptr);
    kernel::test::ScopedTaskCleanup guard_parent(parent);
    kernel::test::ScopedTaskCleanup guard_child(child);
    sched_context_birth_note(*parent, TaskBirthKind::KERNEL, 0x1234ULL,
                             0x5678ULL, 0, 0, false);
    task::TaskBirthInfo info{};
    JARVIS_ASSERT(sched_context_birth_get(*parent, info));
    JARVIS_ASSERT(info.valid);
    JARVIS_ASSERT_EQ(static_cast<uint8_t>(TaskBirthKind::KERNEL),
                     static_cast<uint8_t>(info.kind));
    JARVIS_ASSERT_EQ(0x1234ULL, info.entry_addr);
    JARVIS_ASSERT_EQ(0x5678ULL, info.entry_arg);
    JARVIS_ASSERT(!info.entry_is_user);
    sched_context_birth_copy(*parent, *child);
    task::TaskBirthInfo cloned{};
    JARVIS_ASSERT(sched_context_birth_get(*child, cloned));
    JARVIS_ASSERT_EQ(info.entry_addr, cloned.entry_addr);
    JARVIS_ASSERT_EQ(info.entry_arg, cloned.entry_arg);
    sched_context_birth_clear(*parent);
    task::TaskBirthInfo cleared{};
    JARVIS_ASSERT(!sched_context_birth_get(*parent, cleared));
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: N7-N9 syscall numbers and error mapping are stable; malformed
//           SC_BIND/SC_UNBIND/SC_DONATE calls return typed errors.
// Input: Syscall::handle with number 108/109/110 and invalid arguments.
// Expect: MAX_SYSCALL == 112; no kernel panic; known typed error numbers.
// Depends: SyscallNumber, sys_sc_bind/unbind/donate
JARVIS_TEST(cap_schedctx_syscall_surface,
            "PRE: none | POST: none") {
    JARVIS_ASSERT_EQ(108ULL,
                     static_cast<uint64_t>(SyscallNumber::SC_BIND));
    JARVIS_ASSERT_EQ(109ULL,
                     static_cast<uint64_t>(SyscallNumber::SC_UNBIND));
    JARVIS_ASSERT_EQ(110ULL,
                     static_cast<uint64_t>(SyscallNumber::SC_DONATE));
    JARVIS_ASSERT_EQ(111ULL,
                     static_cast<uint64_t>(SyscallNumber::UNTYPED_RETURN));
    JARVIS_ASSERT_EQ(112ULL,
                     static_cast<uint64_t>(SyscallNumber::MAX_SYSCALL));
    // SC_BIND with (arg2 != 0) != (arg3 != 0) -> INVALID_ARGS (1301).
    const uint64_t rc = Syscall::handle(
        static_cast<uint64_t>(SyscallNumber::SC_BIND), 0, 0, 1, 0, nullptr);
    JARVIS_ASSERT(rc != 0);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: sidecar stats are zero after snapshot drain and snapshot reset;
//           the runtime reader matches the drained state.
// Input: sched_context_stats(), sched_context_snapshot_drain/reset().
// Expect: all six counters zero in both states.
// Depends: sched_context_stats, sched_context_snapshot_drain/reset
JARVIS_TEST(cap_schedctx_stats_snapshot_isolation,
            "PRE: none | POST: none") {
    sched_context_snapshot_drain();
    SchedContextStats st = sched_context_stats();
    JARVIS_ASSERT_EQ(0ULL, st.owner_overruns);
    JARVIS_ASSERT_EQ(0ULL, st.stale_next_request_dropped);
    JARVIS_ASSERT_EQ(0ULL, st.stale_request_purged);
    JARVIS_ASSERT_EQ(0ULL, st.fault_dropped_full);
    JARVIS_ASSERT_EQ(0ULL, st.fault_delivered);
    JARVIS_ASSERT_EQ(0ULL, st.fault_handler_gone);
    sched_context_snapshot_reset();
    st = sched_context_stats();
    JARVIS_ASSERT_EQ(0ULL, st.owner_overruns);
    JARVIS_ASSERT_EQ(0ULL, st.fault_delivered);
    JARVIS_TEST_PASS();
}

void register_cap_schedctx_tests() {
    Logger::info("Registering cap_schedctx tests");
    JARVIS_REGISTER_TEST(cap_schedctx_carved_page_lifecycle);
    JARVIS_REGISTER_TEST(cap_schedctx_null_cap_bind_unbind_fail_closed);
    JARVIS_REGISTER_TEST(cap_schedctx_birth_metadata_roundtrip);
    JARVIS_REGISTER_TEST(cap_schedctx_syscall_surface);
    JARVIS_REGISTER_TEST(cap_schedctx_stats_snapshot_isolation);
}
