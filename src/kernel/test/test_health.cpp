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

/// @file test_health.cpp
/// @brief Health-status syscall + /proc/health test suite (issue #712).

#include <test.hpp>
#include <logger.hpp>
#include <kernel/syscall/syscall.hpp>
#include <kernel/syscall/syscall_errors.hpp>
#include <kernel/health/health_status.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/vfs/procfs.hpp>
#include <kernel/vfs/vfs.hpp>
#include <string.hpp>
#include "test_sched_helpers.hpp"

using namespace kernel;

namespace {

constexpr uint64_t kHealthNr =
    static_cast<uint64_t>(SyscallNumber::HEALTH_STATUS);
constexpr uint64_t kHealthSize = sizeof(health::HealthMetrics);

/// @brief Create a REAL kernel task (prio >= 11), dispatch it, and wait for
///        genuine termination, so syscall_task()/current_task() resolve to it.
TaskControlBlock *run_health_task(void (*entry)()) {
    auto *t = TaskControlBlock::create(entry, 11, 10);
    if (t == nullptr) {
        return nullptr;
    }
    Scheduler::add_task(*t);
    Scheduler::reschedule();
    kernel::test::wait_for_termination_safe(t);
    return t;
}

/// @brief Parse "key=<decimal>" out of @p text; UINT64_MAX when absent.
uint64_t parse_kv(const char *text, const char *key) {
    const uint64_t key_len = strlen(key);
    for (const char *p = text; *p != '\0'; ++p) {
        if (memcmp(p, key, key_len) != 0) {
            continue;
        }
        p += key_len;
        uint64_t value = 0;
        while (*p >= '0' && *p <= '9') {
            value = value * 10U + static_cast<uint64_t>(*p - '0');
            ++p;
        }
        return value;
    }
    return UINT64_MAX;
}

uint64_t g_health_ret = 0;
uint64_t g_health_ret_badsize = 0;
uint64_t g_health_ret_arg2 = 0;
uint64_t g_health_ret_arg3 = 0;
uint64_t g_health_ret_null = 0;
health::HealthMetrics g_health_metrics{};

void health_metrics_entry() {
    health::HealthMetrics buf{};
    const uint64_t addr = reinterpret_cast<uint64_t>(&buf);
    g_health_ret = Syscall::handle(kHealthNr, addr, kHealthSize, 0, 0,
                                  nullptr);
    g_health_metrics = buf;
    g_health_ret_badsize =
        Syscall::handle(kHealthNr, addr, kHealthSize - 1, 0, 0, nullptr);
    g_health_ret_arg2 =
        Syscall::handle(kHealthNr, addr, kHealthSize, 1, 0, nullptr);
    g_health_ret_arg3 =
        Syscall::handle(kHealthNr, addr, kHealthSize, 0, 1, nullptr);
    g_health_ret_null = Syscall::handle(kHealthNr, 0, kHealthSize, 0, 0,
                                       nullptr);
}

uint64_t g_inv_user = 0;
uint64_t g_inv_unmapped = 0;
uint64_t g_inv_noncanon = 0;
health::HealthMetrics g_fields_metrics{};

void health_fields_entry() {
    health::HealthMetrics buf{};
    (void)Syscall::handle(kHealthNr, reinterpret_cast<uint64_t>(&buf),
                          kHealthSize, 0, 0, nullptr);
    g_fields_metrics = buf;
    g_inv_user = Syscall::handle(kHealthNr, 0x1000, kHealthSize, 0, 0,
                                 nullptr);
    g_inv_unmapped = Syscall::handle(kHealthNr, 0xFFFF8000DEADB000ULL,
                                     kHealthSize, 0, 0, nullptr);
    g_inv_noncanon = Syscall::handle(kHealthNr, 0xDEADBEEFCAFEBABEULL,
                                     kHealthSize, 0, 0, nullptr);
}

health::HealthMetrics g_mono1{};
health::HealthMetrics g_mono2{};

void health_monotonic_entry() {
    health::HealthMetrics first{};
    health::HealthMetrics second{};
    (void)Syscall::handle(kHealthNr, reinterpret_cast<uint64_t>(&first),
                          kHealthSize, 0, 0, nullptr);
    (void)Syscall::handle(kHealthNr, reinterpret_cast<uint64_t>(&second),
                          kHealthSize, 0, 0, nullptr);
    g_mono1 = first;
    g_mono2 = second;
}

uint64_t g_user_ret = 0;
uint64_t g_user_null_ret = 0;
uint64_t g_user_restored_ret = 1;

void health_privilege_entry() {
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return;
    }
    health::HealthMetrics buf{};
    cur->is_user_ = true;
    g_user_ret = Syscall::handle(kHealthNr, reinterpret_cast<uint64_t>(&buf),
                                 kHealthSize, 0, 0, nullptr);
    // The gate precedes argument inspection: even a null buffer is EACCES.
    g_user_null_ret = Syscall::handle(kHealthNr, 0, kHealthSize, 0, 0,
                                     nullptr);
    cur->is_user_ = false;
    g_user_restored_ret =
        Syscall::handle(kHealthNr, reinterpret_cast<uint64_t>(&buf),
                        kHealthSize, 0, 0, nullptr);
}

uint64_t g_proc_user_read = 0;
bool g_proc_user_read_done = false;

void health_proc_gate_entry() {
    auto *cur = Scheduler::current_task();
    vfs::Vnode *root = vfs::proc_fs.get_root();
    vfs::Vnode *node =
        (root != nullptr) ? root->ops->lookup(*root, "health") : nullptr;
    if (cur == nullptr || node == nullptr) {
        return;
    }
    uint8_t buf[8] = {};
    cur->is_user_ = true;
    g_proc_user_read = static_cast<uint64_t>(
        node->ops->read(*node, buf, sizeof(buf), 0));
    cur->is_user_ = false;
    g_proc_user_read_done = true;
}

} // namespace

// Runmode: kernel
// Testidea: SYS_HEALTH_STATUS accepts a valid buffer and rejects every
//           malformed argument with its named errno.
// Input: dispatched kernel task calls the syscall with a stack
//        HealthMetrics buffer, then with size-1, arg2=1, arg3=1, null.
// Expect: 0 with version 1 / struct_size 48; -EINVAL x3; -EFAULT for null.
// Depends: SYS_HEALTH_STATUS (#712)
JARVIS_TEST(health_syscall_returns_metrics, "PRE: none | POST: none") {
    auto *t = run_health_task(health_metrics_entry);
    JARVIS_ASSERT(t != nullptr);
    JARVIS_ASSERT_EQ(0ULL, g_health_ret);
    JARVIS_ASSERT_EQ(health::kHealthMetricsVersion,
                     static_cast<uint32_t>(g_health_metrics.version));
    JARVIS_ASSERT_EQ(static_cast<uint32_t>(kHealthSize),
                     g_health_metrics.struct_size);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(-errors::SYS_ERR_EINVAL),
                     g_health_ret_badsize);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(-errors::SYS_ERR_EINVAL),
                     g_health_ret_arg2);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(-errors::SYS_ERR_EINVAL),
                     g_health_ret_arg3);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(-errors::SYS_ERR_EFAULT),
                     g_health_ret_null);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: ABI struct layout is pinned and every invalid buffer is
//           refused with EFAULT (no kernel fault).
// Input: compile-time size/offset asserts; valid call; then user-half,
//        unmapped kernel-half and non-canonical buffer pointers.
// Expect: reserved/ deadlock fields 0; -EFAULT for all three probes.
// Depends: HealthMetrics ABI, buffer validation
JARVIS_TEST(health_metrics_fields, "PRE: none | POST: none") {
    static_assert(sizeof(health::HealthMetrics) == 48,
                  "HealthMetrics is 48 bytes");
    static_assert(__builtin_offsetof(health::HealthMetrics, version) == 0);
    static_assert(__builtin_offsetof(health::HealthMetrics, struct_size) == 4);
    static_assert(__builtin_offsetof(health::HealthMetrics,
                                     deadlock_count) == 8);
    static_assert(__builtin_offsetof(health::HealthMetrics,
                                     recovered_count) == 16);
    static_assert(__builtin_offsetof(health::HealthMetrics,
                                     watchdog_firings) == 24);
    static_assert(__builtin_offsetof(health::HealthMetrics, reserved0) == 32);
    static_assert(__builtin_offsetof(health::HealthMetrics, reserved1) == 40);
    auto *t = run_health_task(health_fields_entry);
    JARVIS_ASSERT(t != nullptr);
    JARVIS_ASSERT_EQ(0ULL, g_fields_metrics.deadlock_count); // no detector (#42)
    JARVIS_ASSERT_EQ(0ULL, g_fields_metrics.reserved0);
    JARVIS_ASSERT_EQ(0ULL, g_fields_metrics.reserved1);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(-errors::SYS_ERR_EFAULT),
                     g_inv_user);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(-errors::SYS_ERR_EFAULT),
                     g_inv_unmapped);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(-errors::SYS_ERR_EFAULT),
                     g_inv_noncanon);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: The latched counters are monotonic across consecutive calls.
// Input: two valid calls from one dispatched task.
// Expect: every field of the second is >= the first; deadlock stays 0.
// Depends: health latches (never reset, not snapshot-rewound)
JARVIS_TEST(health_counters_monotonic, "PRE: none | POST: none") {
    auto *t = run_health_task(health_monotonic_entry);
    JARVIS_ASSERT(t != nullptr);
    JARVIS_ASSERT(g_mono2.deadlock_count >= g_mono1.deadlock_count);
    JARVIS_ASSERT(g_mono2.recovered_count >= g_mono1.recovered_count);
    JARVIS_ASSERT(g_mono2.watchdog_firings >= g_mono1.watchdog_firings);
    JARVIS_ASSERT_EQ(0ULL, g_mono1.deadlock_count);
    JARVIS_ASSERT_EQ(0ULL, g_mono2.deadlock_count);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: An unprivileged caller is denied before any argument is read.
// Input: dispatched task sets its own is_user_ flag (synthetic-user idiom).
// Expect: -EACCES with a valid buffer AND with a null buffer; 0 after the
//         flag is restored.
// Depends: health::task_is_privileged gate
JARVIS_TEST(health_privileged_only, "PRE: none | POST: none") {
    auto *t = run_health_task(health_privilege_entry);
    JARVIS_ASSERT(t != nullptr);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(-errors::SYS_ERR_EACCES),
                     g_user_ret);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(-errors::SYS_ERR_EACCES),
                     g_user_null_ret);
    JARVIS_ASSERT_EQ(0ULL, g_user_restored_ret);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: /proc/health exposes the same metrics human-readable, with the
//           same privilege gate as the syscall.
// Input: syscall + lookup("health") + fstat + full read + parse, then a
//        second syscall; write/lseek probes; a synthetic-user task read.
// Expect: S_IFREG, st_size == nread, version=1 and each parsed count within
//         the [before, after] bracket; write VFS_INVALID; SEEK_END == size;
//         unprivileged read VFS_INVALID.
// Depends: vfs::proc_fs, health format_text, SYS_HEALTH_STATUS
JARVIS_TEST(health_proc_filesystem, "PRE: vfsd, iocd | POST: none") {
    health::HealthMetrics before{};
    health::HealthMetrics after{};
    JARVIS_ASSERT_EQ(0ULL,
                     Syscall::handle(kHealthNr,
                                     reinterpret_cast<uint64_t>(&before),
                                     kHealthSize, 0, 0, nullptr));
    vfs::Vnode *root = vfs::proc_fs.get_root();
    JARVIS_ASSERT(root != nullptr);
    vfs::Vnode *node = root->ops->lookup(*root, "health");
    JARVIS_ASSERT(node != nullptr);
    vfs::VfsStat st{};
    JARVIS_ASSERT_EQ(0, node->ops->fstat(*node, st));
    JARVIS_ASSERT((st.st_mode & vfs::S_IFREG) != 0);
    JARVIS_ASSERT(st.st_size > 0);
    uint8_t buf[256] = {};
    const int64_t nread = node->ops->read(*node, buf, sizeof(buf) - 1, 0);
    JARVIS_ASSERT(nread > 0);
    buf[nread] = '\0';
    const auto *text = reinterpret_cast<const char *>(buf);
    JARVIS_ASSERT_EQ(static_cast<int64_t>(st.st_size), nread);
    JARVIS_ASSERT_EQ(1ULL, parse_kv(text, "version="));
    const uint64_t deadlock = parse_kv(text, "deadlock_count=");
    const uint64_t recovered = parse_kv(text, "recovered_count=");
    const uint64_t watchdog = parse_kv(text, "watchdog_firings=");
    JARVIS_ASSERT_EQ(0ULL, deadlock);
    JARVIS_ASSERT_EQ(0ULL,
                     Syscall::handle(kHealthNr,
                                     reinterpret_cast<uint64_t>(&after),
                                     kHealthSize, 0, 0, nullptr));
    JARVIS_ASSERT(recovered >= before.recovered_count);
    JARVIS_ASSERT(recovered <= after.recovered_count);
    JARVIS_ASSERT(watchdog >= before.watchdog_firings);
    JARVIS_ASSERT(watchdog <= after.watchdog_firings);
    uint8_t junk[4] = {0};
    JARVIS_ASSERT_EQ(static_cast<int64_t>(vfs::VFS_INVALID),
                     node->ops->write(*node, junk, sizeof(junk), 0));
    uint64_t seek_end = 0;
    JARVIS_ASSERT_EQ(static_cast<int64_t>(st.st_size),
                     node->ops->lseek(*node, 0, vfs::SEEK_END, &seek_end));
    JARVIS_ASSERT_EQ(st.st_size, seek_end);
    auto *t = run_health_task(health_proc_gate_entry);
    JARVIS_ASSERT(t != nullptr);
    JARVIS_ASSERT(g_proc_user_read_done);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(vfs::VFS_INVALID),
                     g_proc_user_read);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Registers all health status unit tests with the test framework.
// Input: None
// Expect: All health tests registered via JARVIS_REGISTER_TEST
// Depends: kernel test framework
void register_health_tests() {
    Logger::info("Registering health status tests");
    JARVIS_REGISTER_TEST(health_syscall_returns_metrics);
    JARVIS_REGISTER_TEST(health_metrics_fields);
    JARVIS_REGISTER_TEST(health_counters_monotonic);
    JARVIS_REGISTER_TEST(health_privileged_only);
    JARVIS_REGISTER_TEST(health_proc_filesystem);
}
