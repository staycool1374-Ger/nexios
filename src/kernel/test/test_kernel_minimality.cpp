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

/// @file test_kernel_minimality.cpp
/// @brief #49 WP1 kernel minimality acceptance tests (issue #802):
///        `core_footprint` and `no_kernel_fs`, both TF_RELEASE so they run
///        on every debug and release leg of the 2x3 matrix.
///
/// The authoritative profile matrix is tools/meson/release-profile.tsv
/// (machine-checked against src/kernel/nexios_config.h header defaults by
/// tools/meson/tests/test_release_profile_gate.py).  These guest tests
/// enforce the live build's profile constants, the mechanism boundary,
/// and fail-closed filesystem behaviour with the VFSD daemon absent.

#include <test.hpp>
#include <logger.hpp>
#include <kernel/nexios_config.h>
#include <kernel/ipc/block_client.hpp>
#include <kernel/ipc/pd_registry.hpp>
#include <kernel/ipc/vfs_client.hpp>
#include <kernel/ipc/vfs_types.hpp>
#include <kernel/proc/proc_mgr_proxy.hpp>
#include <kernel/sync/sync_srv.hpp>
#include <kernel/syscall/syscall.hpp>
#include <kernel/syscall/syscall_errors.hpp>
#include <kernel/task/boot_sdf.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/time/timer_srv.hpp>
#include <kernel/test/resource_tracker.hpp>
#include <kernel/test/test_isolate.hpp>

using namespace kernel;

namespace {

struct ProfileRole {
    sdf::PdRole role;
    bool enabled;
};

constexpr ProfileRole kProfileRoles[] = {
    {sdf::PdRole::SERIAL, CONFIG_DRIVER_PD_SERIAL != 0},
    {sdf::PdRole::KBD, CONFIG_DRIVER_PD_KBD != 0},
    {sdf::PdRole::RTC, CONFIG_DRIVER_PD_RTC != 0},
    {sdf::PdRole::FB, CONFIG_DRIVER_PD_FB != 0},
    {sdf::PdRole::BLOCK, CONFIG_DRIVER_PD_BLOCK != 0},
    {sdf::PdRole::NET, CONFIG_DRIVER_PD_NET != 0},
    {sdf::PdRole::VFS_SRV, CONFIG_VFS_SRV != 0},
    {sdf::PdRole::BLOCK_SRV, CONFIG_BLOCK_SRV != 0},
    {sdf::PdRole::TERM_SRV, false},
    {sdf::PdRole::LOG_SRV, CONFIG_LOG_SRV != 0},
    {sdf::PdRole::CAP_BROKER, CONFIG_CAP_BROKER != 0},
    {sdf::PdRole::WDOG_MON, CONFIG_WDOG_MON != 0},
    {sdf::PdRole::PROCFS_SRV, CONFIG_PROCFS_SRV != 0},
    {sdf::PdRole::PROC_MGR, CONFIG_PROC_MGR != 0},
    {sdf::PdRole::TIMER_SRV, CONFIG_TIMER_SRV != 0},
    {sdf::PdRole::SUPERVISOR, CONFIG_SUPERVISOR != 0},
    {sdf::PdRole::SYNC_SRV, CONFIG_SYNC_SRV != 0},
    {sdf::PdRole::SHM_MGR, CONFIG_SHM_MGR != 0},
    {sdf::PdRole::ENTROPY_SRV, CONFIG_ENTROPY_SRV != 0},
    {sdf::PdRole::SCHED_POLICY_SRV, CONFIG_SCHED_POLICY_SRV != 0},
    {sdf::PdRole::MEM_MGR,
     CONFIG_MEM_MGR_BOOTSTRAP != 0 || CONFIG_MEM_MGR_SRV != 0},
};
static_assert(sizeof(kProfileRoles) / sizeof(kProfileRoles[0]) ==
                  sdf::kPdRoleCount,
              "profile-role map must cover every SDF role row");

bool task_name_equals(const char *actual, const char *expected) {
    if (actual == nullptr || expected == nullptr) {
        return false;
    }
    size_t i = 0;
    while (actual[i] != '\0' && expected[i] != '\0') {
        if (actual[i] != expected[i]) {
            return false;
        }
        ++i;
    }
    return actual[i] == '\0' && expected[i] == '\0';
}

uint64_t supervisor_task_pid() {
    for (auto *task = Scheduler::all_tasks().first_ptr(); task != nullptr;
         task = Scheduler::all_tasks().next_ptr(task)) {
        if (task->magic == TaskControlBlock::TCB_MAGIC &&
            task_name_equals(task->name, "supervisor") &&
            task->state != TaskState::TERMINATED &&
            task->state != TaskState::REAPED) {
            return task->id;
        }
    }
    return 0;
}

uint64_t profile_role_pid(sdf::PdRole role) {
    switch (role) {
    case sdf::PdRole::VFS_SRV:
        return vfs_client::get_pid();
    case sdf::PdRole::BLOCK_SRV:
        return block_srv::get_block_srv_pid();
    case sdf::PdRole::PROC_MGR:
#if CONFIG_PROC_MGR
        return proc::proc_mgr_proxy::get_proc_mgr_pid();
#else
        return 0;
#endif
    case sdf::PdRole::TIMER_SRV:
        return time::timer_srv::get_timer_srv_pid();
    case sdf::PdRole::SUPERVISOR:
        return supervisor_task_pid();
    case sdf::PdRole::SYNC_SRV:
#if CONFIG_SYNC_SRV
        return sync::sync_srv::get_sync_srv_pid();
#else
        return 0;
#endif
    default:
        return pd_registry::role_pid(role);
    }
}

uint64_t used_fd_count(const TaskControlBlock *task) {
    if (task == nullptr) {
        return 0;
    }
    uint64_t count = 0;
    for (size_t i = 0; i < cap::kMaxFds; ++i) {
        if (task->fd_table.fds[i].used) {
            ++count;
        }
    }
    return count;
}

struct VfsIdentityRestore {
    vfs_srv::VfsSrvIdentity identity;
    bool armed = true;

    ~VfsIdentityRestore() {
        if (armed) {
            vfs_client::restore_identity(identity);
        }
    }

    void restore() {
        if (armed) {
            vfs_client::restore_identity(identity);
            armed = false;
        }
    }
};

} // namespace

#if defined(CONFIG_DEBUG)
#define PROFILE_EXPECTED(debug_value, release_value) debug_value
#else
#define PROFILE_EXPECTED(debug_value, release_value) release_value
#endif
#define ASSERT_PROFILE_VALUE(knob, debug_value, release_value)                 \
    JARVIS_ASSERT_EQ(PROFILE_EXPECTED(debug_value, release_value),             \
                     static_cast<int>(knob))

// Runmode: kernel
// Testidea: core_footprint — compare every manifest knob against the active
//           build default, validate every enabled SDF role row and live task,
//           and ensure the retired TERM_SRV knob is absent. ResourceTracker
//           and test isolation must remain clean.
// Input: Compile-time profile knobs and live PD role registry.
// Expect: Manifest literals match, enabled role PIDs resolve to live tasks,
//         disabled rows have no PID, snapshot_restore clean, zero delta.
// Depends: release-profile.tsv, kernel/nexios_config.h, boot_sdf, pd_registry
JARVIS_TEST(kernel_minimality_core_footprint,
            "PRE: none | POST: none") {
    test::ResourceCounters base{};
    test::ResourceTracker::instance().capture(base);

#ifdef CONFIG_TERM_SRV
#error "CONFIG_TERM_SRV is a HARD_ERROR knob and must remain absent"
#endif

    // ENFORCED rows: these values are identical in debug and release except
    // for the architecture-scoped keyboard PD.
    ASSERT_PROFILE_VALUE(CONFIG_TIMER_SRV, 1, 1);
    ASSERT_PROFILE_VALUE(CONFIG_VFS_SRV, 1, 1);
    ASSERT_PROFILE_VALUE(CONFIG_BLOCK_SRV, 1, 1);
    ASSERT_PROFILE_VALUE(CONFIG_SERIAL_TX_SHM, 1, 1);
    ASSERT_PROFILE_VALUE(CONFIG_DRIVER_PD_SERIAL, 1, 1);
    ASSERT_PROFILE_VALUE(CONFIG_DRIVER_PD_RTC, 1, 1);
    ASSERT_PROFILE_VALUE(CONFIG_DRIVER_PD_FB, 1, 1);
    ASSERT_PROFILE_VALUE(CONFIG_DRIVER_PD_NET, 1, 1);
#if defined(CONFIG_ARCH_X86_64)
    ASSERT_PROFILE_VALUE(CONFIG_DRIVER_PD_KBD, 1, 1);
#else
    ASSERT_PROFILE_VALUE(CONFIG_DRIVER_PD_KBD, 0, 0);
#endif
    ASSERT_PROFILE_VALUE(CONFIG_DRIVER_PD_BLOCK, 0, 0);

    // All 20 PENDING rows currently in release-profile.tsv. The issue text
    // says 19; keep the executable test aligned with the authoritative table.
    ASSERT_PROFILE_VALUE(CONFIG_MEM_MGR_BOOTSTRAP, 0, 0);
    ASSERT_PROFILE_VALUE(CONFIG_STATIC_POOLS_ONLY, 0, 0);
    ASSERT_PROFILE_VALUE(CONFIG_MEM_MGR_SRV, 0, 0);
    ASSERT_PROFILE_VALUE(CONFIG_PROC_MGR, 1, 0);
    ASSERT_PROFILE_VALUE(CONFIG_PROC_MGR_CARVE_FORK, 1, 0);
    ASSERT_PROFILE_VALUE(CONFIG_SUPERVISOR, 1, 0);
    ASSERT_PROFILE_VALUE(CONFIG_DAEMON_CRASH_RESTART, 0, 0);
    ASSERT_PROFILE_VALUE(CONFIG_SYNC_SRV, 1, 0);
    ASSERT_PROFILE_VALUE(CONFIG_SHM_MGR, 0, 0);
    ASSERT_PROFILE_VALUE(CONFIG_SHM_MGR_ENFORCE, 0, 0);
    ASSERT_PROFILE_VALUE(CONFIG_ENTROPY_SRV, 0, 0);
    ASSERT_PROFILE_VALUE(CONFIG_ENTROPY_SRV_ENFORCE, 0, 0);
    ASSERT_PROFILE_VALUE(CONFIG_SCHED_POLICY_SRV, 0, 0);
    ASSERT_PROFILE_VALUE(CONFIG_SCHED_POLICY_SRV_ENFORCE, 0, 0);
    ASSERT_PROFILE_VALUE(CONFIG_LOG_SRV, 0, 0);
    ASSERT_PROFILE_VALUE(CONFIG_LOG_SRV_ENFORCE, 0, 0);
    ASSERT_PROFILE_VALUE(CONFIG_CAP_BROKER, 0, 0);
    ASSERT_PROFILE_VALUE(CONFIG_CAP_BROKER_ENFORCE, 0, 0);
    ASSERT_PROFILE_VALUE(CONFIG_PROCFS_SRV, 0, 0);
    ASSERT_PROFILE_VALUE(CONFIG_WDOG_MON, 0, 0);

    // TEST_ONLY fault-injection rows are disabled in both shipped builds.
    ASSERT_PROFILE_VALUE(CONFIG_TIMER_SRV_FAULT_INJECT, 0, 0);
    ASSERT_PROFILE_VALUE(CONFIG_VFS_SRV_FAULT_INJECT, 0, 0);
    ASSERT_PROFILE_VALUE(CONFIG_BLOCK_SRV_FAULT_INJECT, 0, 0);
    ASSERT_PROFILE_VALUE(CONFIG_DRIVER_PD_FAULT_INJECT, 0, 0);
    ASSERT_PROFILE_VALUE(CONFIG_PROC_MGR_FAULT_INJECT, 0, 0);
    ASSERT_PROFILE_VALUE(CONFIG_SYNC_SRV_FAULT_INJECT, 0, 0);
    ASSERT_PROFILE_VALUE(CONFIG_SHM_MGR_FAULT_INJECT, 0, 0);
    ASSERT_PROFILE_VALUE(CONFIG_ENTROPY_SRV_FAULT_INJECT, 0, 0);
    ASSERT_PROFILE_VALUE(CONFIG_SCHED_POLICY_SRV_FAULT_INJECT, 0, 0);
    ASSERT_PROFILE_VALUE(CONFIG_LOG_SRV_FAULT_INJECT, 0, 0);

    uint64_t expected_role_count = 0;
    uint64_t live_role_count = 0;
    for (const auto &entry : kProfileRoles) {
        const uint64_t pid = profile_role_pid(entry.role);
        if (pid != 0) {
            ++live_role_count;
        }
        if (entry.enabled) {
            ++expected_role_count;
            JARVIS_ASSERT_FMT(pid != 0, "enabled SDF role %u has no task PID",
                              static_cast<unsigned>(entry.role));
            auto *task = Scheduler::find_task(pid);
            JARVIS_ASSERT_FMT(task != nullptr &&
                                  task->state != TaskState::TERMINATED &&
                                  task->state != TaskState::REAPED,
                              "enabled SDF role %u has no live task",
                              static_cast<unsigned>(entry.role));
        } else {
            JARVIS_ASSERT_EQ(0ULL, pid);
        }
    }
    JARVIS_ASSERT_EQ(expected_role_count, live_role_count);

    test::ResourceCounters now{};
    test::ResourceTracker::instance().capture(now);
    JARVIS_ASSERT(!test::counters_differ(base, now));
    // run_one() performs the single snapshot_restore boundary for this test.
    JARVIS_TEST_PASS();
}

#undef ASSERT_PROFILE_VALUE
#undef PROFILE_EXPECTED

// Runmode: kernel
// Testidea: no_kernel_fs — with the VFSD daemon absent, control RPC, open,
//           and stat fail with the typed syscall error; no kernel filesystem
//           fallback descriptor appears. Restore the live identity on every
//           exit path, then require clean test isolation and zero delta.
// Input: Live VFSD identity, then vfs_client::set_pid(0) to model absence.
// Expect: No server RPC, failed open/stat, unchanged fd table and resources,
//         restored identity, snapshot_restore clean.
// Depends: kernel::vfs_client, kernel::vfs_channel_client, syscall handlers
JARVIS_TEST(kernel_minimality_no_kernel_fs, "PRE: vfsd | POST: none") {
    test::ResourceCounters base{};
    test::ResourceTracker::instance().capture(base);

    JARVIS_ASSERT_EQ(0, static_cast<int>(CONFIG_MEM_MGR_SRV));
    TaskControlBlock *current = Scheduler::current_task();
    JARVIS_ASSERT(current != nullptr);
    const uint64_t fd_count_before = used_fd_count(current);

    const uint64_t live_pid = vfs_client::get_pid();
    JARVIS_ASSERT_FMT(live_pid != 0, "vfsd identity must be registered");
    JARVIS_ASSERT(vfs_client::alive());

    VfsIdentityRestore identity_restore{vfs_client::capture_identity()};
    vfs_client::set_pid(0);
    JARVIS_ASSERT_EQ(0ULL, vfs_client::get_pid());
    JARVIS_ASSERT(!vfs_client::alive());

    vfs_srv::VfsRpc req{};
    vfs_srv::VfsRpc reply{};
    req.op = static_cast<uint8_t>(vfs_srv::VfsSrvOp::STAT);
    req.owner_id = current == nullptr ? 0 : static_cast<uint32_t>(current->id);
    JARVIS_ASSERT(!vfs_client::rpc(req, reply));

    // Exercise the public syscall boundary on a non-device path: neither
    // operation may be served by a retained kernel VFS fallback.
    constexpr char kPath[] = "/__qe_no_kernel_fs__/missing";
    vfs::VfsStat stat{};
    const uint64_t stat_result = Syscall::handle(
        static_cast<uint64_t>(SyscallNumber::STAT),
        reinterpret_cast<uint64_t>(kPath), reinterpret_cast<uint64_t>(&stat),
        0, 0);
    const uint64_t open_result = Syscall::handle(
        static_cast<uint64_t>(SyscallNumber::OPEN),
        reinterpret_cast<uint64_t>(kPath), 0, 0, 0);
    const uint64_t typed_failure =
        static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    JARVIS_ASSERT_EQ(typed_failure, stat_result);
    JARVIS_ASSERT_EQ(typed_failure, open_result);
    JARVIS_ASSERT_EQ(fd_count_before, used_fd_count(current));

    // Restore before snapshot_restore so the harness daemon identity is intact.
    identity_restore.restore();
    JARVIS_ASSERT_EQ(live_pid, vfs_client::get_pid());
    JARVIS_ASSERT(vfs_client::alive());

    test::ResourceCounters now{};
    test::ResourceTracker::instance().capture(now);
    JARVIS_ASSERT(!test::counters_differ(base, now));
    // run_one() performs the single snapshot_restore boundary for this test.
    JARVIS_TEST_PASS();
}

void register_kernel_minimality_tests() {
    Logger::info("Registering kernel-minimality tests (issue #802)");
    JARVIS_REGISTER_TEST_FLAGS(kernel_minimality_core_footprint,
                               kernel::test::TF_RELEASE);
    JARVIS_REGISTER_TEST_FLAGS(kernel_minimality_no_kernel_fs,
                               kernel::test::TF_RELEASE);
}
