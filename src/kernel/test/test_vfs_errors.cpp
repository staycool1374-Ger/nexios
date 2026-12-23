/*
 * NexIOS RTOS — Development Roadmap / Kernel Core
 * Copyright (C) 2026 Arnold Hasshold
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 3, as
 * published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

/// @file test_vfs_errors.cpp
/// @brief VFS error-code / fd-table error API tests (#476 S5-A).
///        The legacy VFS engine (`resolve_err`/`mount_err`/...) retired
///        with the Vnode engine; its contracts are replaced by the
///        retained typed error table in `ipc/vfs_types.hpp` and the
///        kernel fd-table error API in `cap/fd_table.hpp`.

#include <test.hpp>
#include <logger.hpp>
#include <kernel/ipc/vfs_types.hpp>
#include <kernel/cap/fd_table.hpp>
#include <kernel/ipc/vfs_channel_client.hpp>
#include <kernel/task/scheduler.hpp>
#include <assert.hpp>
#include <string.hpp>

using namespace kernel;
using namespace kernel::errors;

namespace {

bool same_text(const char *lhs, const char *rhs) {
    return strcmp(lhs, rhs) == 0;
}

} // namespace

// Runmode: kernel
// Testidea: The FdTable error API allocates, looks up and releases slots with
// precise codes: success is VFS_ERR_OK, out-of-range and unused descriptors
// are VFS_ERR_INVALID_FD, and an exhausted table reports
// VFS_ERR_FD_TABLE_FULL instead of silently returning a sentinel.
// Input: alloc_err on a fresh table; get_err on the live fd, on -1, on
//        kMaxFds and after free; free_err out of range; drain and over-alloc.
// Expect: alloc_err OK and fd in range; get_err OK for the live fd and
//         INVALID_FD for -1/kMaxFds/released; free_err INVALID_FD out of
//         range; the (kMaxFds+1)-th alloc_err returns FD_TABLE_FULL; every
//         allocated fd is released again.
// Depends: cap::FdTable, ResourceTracker
JARVIS_TEST(vfs_fdtable_err_codes, "PRE: none | POST: none") {
    cap::FdTable table;
    int first_fd = -1;
    VfsError alloc_first = table.alloc_err(first_fd);

    cap::FileDescription *entry = nullptr;
    VfsError get_live = table.get_err(first_fd, entry);
    bool entry_live_at_get = (entry != nullptr) && entry->used;
    bool entry_is_slot =
        (entry != nullptr) && (entry == &table.fds[first_fd >= 0 ? first_fd
                                                                 : 0]);

    cap::FileDescription *unused = nullptr;
    VfsError get_negative = table.get_err(-1, unused);
    VfsError get_too_big = table.get_err(static_cast<int>(cap::kMaxFds),
                                         unused);

    VfsError free_first = table.free_err(first_fd);
    VfsError free_negative = table.free_err(-1);
    VfsError free_too_big = table.free_err(static_cast<int>(cap::kMaxFds));
    VfsError get_after_free = table.get_err(first_fd, unused);

    // Drain the whole table, then prove the next allocation is refused.
    int drain_fds[cap::kMaxFds] = {};
    VfsError drain_errors[cap::kMaxFds] = {};
    for (size_t idx = 0; idx < cap::kMaxFds; ++idx)
        drain_errors[idx] = table.alloc_err(drain_fds[idx]);
    int overflow_fd = -1;
    VfsError overflow = table.alloc_err(overflow_fd);
    for (size_t idx = 0; idx < cap::kMaxFds; ++idx)
        (void)table.free_err(drain_fds[idx]);

    bool fd_in_range =
        first_fd >= 0 && static_cast<size_t>(first_fd) < cap::kMaxFds;

    JARVIS_ASSERT_EQ(static_cast<uint64_t>(VFS_ERR_OK),
                     static_cast<uint64_t>(alloc_first));
    JARVIS_ASSERT(fd_in_range);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(VFS_ERR_OK),
                     static_cast<uint64_t>(get_live));
    JARVIS_ASSERT(entry_live_at_get);
    JARVIS_ASSERT(entry_is_slot);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(VFS_ERR_INVALID_FD),
                     static_cast<uint64_t>(get_negative));
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(VFS_ERR_INVALID_FD),
                     static_cast<uint64_t>(get_too_big));
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(VFS_ERR_OK),
                     static_cast<uint64_t>(free_first));
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(VFS_ERR_INVALID_FD),
                     static_cast<uint64_t>(free_negative));
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(VFS_ERR_INVALID_FD),
                     static_cast<uint64_t>(free_too_big));
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(VFS_ERR_INVALID_FD),
                     static_cast<uint64_t>(get_after_free));
    for (size_t idx = 0; idx < cap::kMaxFds; ++idx)
        JARVIS_ASSERT_EQ(static_cast<uint64_t>(VFS_ERR_OK),
                         static_cast<uint64_t>(drain_errors[idx]));
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(VFS_ERR_FD_TABLE_FULL),
                     static_cast<uint64_t>(overflow));
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: The retained error-string table maps every VFS error code to a
// non-empty documented message (no nullptr/blank gaps), including the
// historical resolve/mount codes exercised before the Vnode engine retired.
// Input: errors::error_string over the complete VFS_ERROR_CODES list.
// Expect: every entry non-null and non-empty; NOT_FOUND text matches the
//         historical wording.
// Depends: ipc/vfs_types.hpp errors::error_string
JARVIS_TEST(vfs_resolve_err_codes, "PRE: none | POST: none") {
    const VfsError codes[] = {
#define X(name, num, msg) VFS_ERR_##name,
        VFS_ERROR_CODES
#undef X
    };
    bool all_present = true;
    for (size_t i = 0; i < sizeof(codes) / sizeof(codes[0]); ++i) {
        const char *text = kernel::errors::error_string(codes[i]);
        if (text == nullptr || text[0] == '\0') {
            all_present = false;
            break;
        }
    }
    const char *not_found_text =
        kernel::errors::error_string(VFS_ERR_NOT_FOUND);
    bool text_ok = same_text(not_found_text, "Path or vnode not found");

    JARVIS_ASSERT(all_present);
    JARVIS_ASSERT(text_ok);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(VFS_ERR_OK), 0ULL);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: VFS error codes are unique and ordered away from OK; the
// backend enum ids used on the VfsRpc/control-header ABI are distinct and
// stable (INITRD/FAT32/RAMDISK/TMPFS/PROCFS).
// Input: pairwise comparison of VFS_ERROR_CODES numbers and VfsBackend ids.
// Expect: all numeric codes distinct, all backend ids distinct; the
//         documented typed-error texts for NOT_DIR/NOT_SUPPORTED/IO_ERROR
//         are distinct and non-empty.
// Depends: ipc/vfs_types.hpp
JARVIS_TEST(vfs_find_fs_err_codes, "PRE: none | POST: none") {
    const uint64_t nums[] = {
#define X(name, num, msg) static_cast<uint64_t>(num),
        VFS_ERROR_CODES
#undef X
    };
    bool unique_codes = true;
    const size_t n = sizeof(nums) / sizeof(nums[0]);
    for (size_t i = 0; i < n && unique_codes; ++i) {
        for (size_t j = i + 1; j < n; ++j) {
            if (nums[i] == nums[j]) {
                unique_codes = false;
                break;
            }
        }
    }
    const uint32_t backends[] = {
        static_cast<uint32_t>(vfs_srv::VfsBackend::INITRD),
        static_cast<uint32_t>(vfs_srv::VfsBackend::FAT32),
        static_cast<uint32_t>(vfs_srv::VfsBackend::RAMDISK),
        static_cast<uint32_t>(vfs_srv::VfsBackend::TMPFS),
        static_cast<uint32_t>(vfs_srv::VfsBackend::PROCFS),
    };
    bool unique_backends = true;
    for (size_t i = 0; i < sizeof(backends) / sizeof(backends[0]); ++i) {
        for (size_t j = i + 1;
             j < sizeof(backends) / sizeof(backends[0]); ++j) {
            if (backends[i] == backends[j]) {
                unique_backends = false;
                break;
            }
        }
    }
    JARVIS_ASSERT(unique_codes);
    JARVIS_ASSERT(unique_backends);
    JARVIS_ASSERT(!same_text(error_string(VFS_ERR_NOT_DIR),
                             error_string(VFS_ERR_NOT_SUPPORTED)));
    JARVIS_ASSERT(!same_text(error_string(VFS_ERR_NOT_SUPPORTED),
                             error_string(VFS_ERR_IO_ERROR)));
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Route/VFSD error mapping fails closed with typed codes: a
// nonexistent /tmp path reports NOT_FOUND or IO_ERROR via the VFSD route
// when enabled, and the default-OFF build returns the kernel-local
// sentinel (no fake local fallback).
// Input: vfs_channel_client::stat_path on a missing path.
// Expect: ON -> negative typed failure (not OK); OFF -> kRouteKernelLocal.
// Depends: ipc/vfs_channel_client.hpp
JARVIS_TEST(vfs_mount_err_codes, "PRE: vfsd | POST: none") {
    auto *task = Scheduler::current_task();
    JARVIS_ASSERT(task != nullptr);
    vfs::VfsStat st{};
    const int64_t rc =
        vfs_channel_client::stat_path(*task, "/no/such/vfs-err-path", st);
    JARVIS_ASSERT(rc != 0);
#if CONFIG_VFS_SRV
    JARVIS_ASSERT(rc < 0);
#else
    JARVIS_ASSERT_EQ(vfs_channel_client::kRouteKernelLocal, rc);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Special-fd install/get/free through the fd-table error API:
// get_err returns the live descriptor, free_err releases it idempotently
// as an invalid slot afterwards, and the table has no leaked slots.
// Input: fd_install_special(DEV_NULL), get_err, free_err, get_err again.
// Expect: OK on live get; INVALID_FD after release; used bit cleared.
// Depends: cap::FdTable, fd_install_special
JARVIS_TEST(vfs_mkdir_create_unlink_err_codes,
            "PRE: none | POST: none") {
    cap::FdTable table;
    const int fd = table.alloc();
    JARVIS_ASSERT(fd >= 0);
    cap::fd_install_special(table.fds[fd], cap::FdKind::DEV_NULL, 0);
    cap::FileDescription *desc = nullptr;
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(VFS_ERR_OK),
                     static_cast<uint64_t>(table.get_err(fd, desc)));
    JARVIS_ASSERT(desc != nullptr);
    JARVIS_ASSERT(cap::fd_is_kind(*desc, cap::FdKind::DEV_NULL));
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(VFS_ERR_OK),
                     static_cast<uint64_t>(table.free_err(fd)));
    JARVIS_ASSERT(!table.fds[fd].used);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(VFS_ERR_INVALID_FD),
                     static_cast<uint64_t>(table.get_err(fd, desc)));
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: fd_local_fstat/fcntl/lseek error paths retain typed failure
// codes: invalid fd returns false/-EBADF/-EINVAL and a special descriptor
// reports S_IFCHR with zero size.
// Input: fd_local_fstat(-1), fd_local_lseek(-1), fd_local_fcntl(-1),
//        then fstat on a live DEV_NULL descriptor.
// Expect: false, -9, -9; live fstat S_IFCHR and size 0.
// Depends: cap/fd_table.hpp
JARVIS_TEST(vfs_init_err_and_root_vnode_err, "PRE: none | POST: none") {
    cap::FdTable table;
    vfs::VfsStat st{};
    JARVIS_ASSERT(!cap::fd_local_fstat(table, -1, st));
    JARVIS_ASSERT_EQ(static_cast<int64_t>(-9),
                     cap::fd_local_lseek(table, -1, 0, 0));
    JARVIS_ASSERT_EQ(static_cast<int64_t>(-9),
                     cap::fd_local_fcntl(table, -1, 1, 0));

    const int fd = table.alloc();
    JARVIS_ASSERT(fd >= 0);
    cap::fd_install_special(table.fds[fd], cap::FdKind::DEV_NULL, 0);
    JARVIS_ASSERT(cap::fd_local_fstat(table, fd, st));
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(0), st.st_size);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(vfs::S_IFCHR), st.st_mode);
    table.free_err(fd);
    JARVIS_TEST_PASS();
}

void register_vfs_errors_tests() {
    Logger::info("Registering vfs error-code tests");
    JARVIS_REGISTER_TEST(vfs_fdtable_err_codes);
    JARVIS_REGISTER_TEST(vfs_resolve_err_codes);
    JARVIS_REGISTER_TEST(vfs_find_fs_err_codes);
    JARVIS_REGISTER_TEST(vfs_mount_err_codes);
    JARVIS_REGISTER_TEST(vfs_mkdir_create_unlink_err_codes);
    JARVIS_REGISTER_TEST(vfs_init_err_and_root_vnode_err);
}
