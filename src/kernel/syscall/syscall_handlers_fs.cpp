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

/// @file syscall_handlers_fs.cpp
/// @brief Syscall handlers for file-system operations: open, read, write,
/// close, stat, etc.  #476 S5-A: path operations route solely through the
/// VFSD channel client (or fail closed); special fds live in cap/fd_table.

#include <kernel/syscall/syscall.hpp>
#include <kernel/syscall/syscall_errors.hpp>
#include <kernel/syscall/syscall_helpers.hpp>
#include <kernel/task/task.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/cap/cap_broker.hpp>
#include <kernel/ipc/vfs_types.hpp>
#include <kernel/ipc/vfs_client.hpp>
#include <kernel/ipc/vfs_channel_client.hpp>
#include <kernel/cap/fd_table.hpp>
#include <kernel/ipc/pd_registry.hpp>
#include <kernel/ipc/ipc.hpp>
#include <kernel/memory/checked_ptr.hpp>
#include <kernel/test/test_isolate.hpp>
#include <string.hpp>

namespace kernel {

#if CONFIG_CAP_BROKER && CONFIG_CAP_BROKER_ENFORCE
[[gnu::always_inline]] static inline bool broker_allows_vfs() {
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return false;
    }
    return cap_broker::policy_gate(static_cast<uint64_t>(cur->id),
                                   cur->generation,
                                   cap_broker::kCapBrokerAllowVfs);
}
#else
[[gnu::always_inline]] static inline bool broker_allows_vfs() {
    return true;
}
#endif

// Legacy authorization ABI (op 100..113): VFSD dispatches it before the
// VfsRpc control header path; kept for broker/vfsd user-path authorization.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
static bool vfsd_authorize(uint64_t op_type, uint64_t pid, const char *path,
                           uint64_t ino = 0) {
    auto *cur = kernel::Scheduler::current_task();
    if (cur && !cur->is_user_)
        return true;
#if CONFIG_VFS_SRV
    vfs_channel_client::note_auth();
#endif
    if (!broker_allows_vfs())
        return false;
    uint64_t vfsd_pid = vfs_client::get_pid();
    if (vfsd_pid == 0)
        return false;
    if (syscall_task() != nullptr && syscall_task()->id == vfsd_pid)
        return true;
    vfsd::Msg msg{};
    msg.sender_id = pid;
    msg.type = op_type;
    msg.arg0 = 0;
    msg.arg1 = ino;
    size_t i = 0;
    if (path) {
        while (path[i] && i < sizeof(msg.path) - 1) {
            msg.path[i] = path[i];
            ++i;
        }
    }
    msg.path[i] = '\0';
    Message send_msg{};
    send_msg.sender_id = pid;
    send_msg.type = op_type;
    send_msg.data_size = sizeof(vfsd::Msg);
    __builtin_memcpy(send_msg.data, &msg, sizeof(vfsd::Msg));
    Message reply_msg{};
#if CONFIG_VFS_SRV
    vfs_channel_client::note_block_call();
#endif
    if (!IPC::send_sync(vfsd_pid, send_msg, reply_msg))
        return false;
    if (reply_msg.data_size < sizeof(vfsd::Reply))
        return false;
    vfsd::Reply reply{};
    __builtin_memcpy(&reply, reply_msg.data, sizeof(vfsd::Reply));
    return reply.result >= 0;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
static bool vfsd_authorize_fd_op(uint64_t op_type, uint64_t pid, int fd) {
    char fd_str[16] = {0};
    int len = 0;
    int n = fd;
    if (n == 0) {
        fd_str[len++] = '0';
    } else {
        char tmp[16];
        int tmp_len = 0;
        while (n > 0) {
            tmp[tmp_len++] = static_cast<char>('0' + (n % 10));
            n /= 10;
        }
        for (int j = tmp_len - 1; j >= 0; --j)
            fd_str[len++] = tmp[j];
    }
    fd_str[len] = '\0';
    auto *cur = kernel::Scheduler::current_task();
    if (cur && !cur->is_user_)
        return true;
#if CONFIG_VFS_SRV
    vfs_channel_client::note_auth();
#endif
    if (!broker_allows_vfs())
        return false;
    uint64_t vfsd_pid = vfs_client::get_pid();
    if (vfsd_pid == 0)
        return false;
    if (syscall_task() != nullptr && syscall_task()->id == vfsd_pid)
        return true;
    vfsd::Msg msg{};
    msg.sender_id = pid;
    msg.type = op_type;
    msg.arg0 = static_cast<uint64_t>(fd);
    size_t i = 0;
    while (fd_str[i] && i < sizeof(msg.path) - 1) {
        msg.path[i] = fd_str[i];
        ++i;
    }
    msg.path[i] = '\0';
    Message send_msg{};
    send_msg.sender_id = pid;
    send_msg.type = op_type;
    send_msg.data_size = sizeof(vfsd::Msg);
    __builtin_memcpy(send_msg.data, &msg, sizeof(vfsd::Msg));
    Message reply_msg{};
#if CONFIG_VFS_SRV
    vfs_channel_client::note_block_call();
#endif
    if (!IPC::send_sync(vfsd_pid, send_msg, reply_msg))
        return false;
    if (reply_msg.data_size < sizeof(vfsd::Reply))
        return false;
    vfsd::Reply reply{};
    __builtin_memcpy(&reply, reply_msg.data, sizeof(vfsd::Reply));
    return reply.result >= 0;
}

static bool copy_stat_out(uint64_t arg1, const vfs::VfsStat &kst) {
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto st = checked(reinterpret_cast<vfs::VfsStat *>(arg1));
    if (syscall_is_user_task() && !st.valid())
        return false;
    if (syscall_is_user_task()) {
        if (!safe_copy_to_user(st.unsafe_ptr(), &kst, 1))
            return false;
    } else {
        *st.unsafe_ptr() = kst;
    }
    return true;
}

uint64_t Syscall::sys_open(uint64_t arg0, uint64_t arg1, uint64_t, uint64_t,
                           uint64_t *) {
    kernel::test::mark_vfs_touched();
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    const char *user_path = reinterpret_cast<const char *>(arg0);
    auto *cur = syscall_task();
    if (cur == nullptr)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    uint64_t pid = cur->id;
    char path_buf[SYSCALL_MAX_PATH];
    const char *path = user_path;
    if (syscall_is_user_task()) {
        if (!strncpy_from_user(path_buf, user_path, SYSCALL_MAX_PATH))
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
        path = path_buf;
    }
#if CONFIG_VFS_SRV
    const int64_t routed = vfs_channel_client::open(*cur, path, arg1);
    if (routed >= 0)
        return static_cast<uint64_t>(routed);
    if (routed != vfs_channel_client::kRouteKernelLocal)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    // Kernel-local special device: broker/vfsd authorize, then install.
    if (!vfsd_authorize(vfsd::VFS_OPEN, pid, path, 0))
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    const int fd = syscall_open_special(path, arg1);
    return fd >= 0 ? static_cast<uint64_t>(fd)
                   : static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
#else
    (void)pid;
    (void)arg1;
    (void)path;
    return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
#endif
}

uint64_t Syscall::sys_read(uint64_t arg0, uint64_t arg1, uint64_t arg2,
                           uint64_t, uint64_t *) {
    kernel::test::mark_vfs_touched();
    auto *cur = syscall_task();
    if (!cur)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    if (!vfsd_authorize_fd_op(vfsd::VFS_READ, cur->id,
                              static_cast<int>(arg0)))
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    auto *f = cur->fd_table.get(static_cast<int>(arg0));
    if (!f)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    uint64_t count = arg2;
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto buf = checked(reinterpret_cast<uint8_t *>(arg1), count);
    if (syscall_is_user_task() && !buf.valid())
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    if (is_timerfd_fd(*f)) {
        const bool nonblock = (f->flags & vfs::O_NONBLOCK) != 0;
        return timerfd_read_entry(f->offset, buf.unsafe_ptr(), count,
                                  nonblock);
    }
#if CONFIG_VFS_SRV
    if (f->open_id != 0) {
        const int64_t routed =
            vfs_channel_client::read(*f, *cur, buf.unsafe_ptr(), count);
        if (routed >= 0)
            return static_cast<uint64_t>(routed);
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
#endif
    if (!cap::fd_is_special_kind(*f))
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    int64_t read_result{};
    if (!syscall_is_user_task()) {
        read_result = cap::fd_special_read(*f, buf.unsafe_ptr(), count);
    } else {
        g_user_access_recover_ip = reinterpret_cast<uint64_t>(&&recover_read);
        NEXIOS_FAULT_RECOVERY_KEEP(recover_read);
        arch::stac();
        read_result = cap::fd_special_read(*f, buf.unsafe_ptr(), count);
        arch::clac();
        g_user_access_recover_ip = 0;
    }
    if (read_result > 0)
        f->offset += static_cast<uint64_t>(read_result);
    return static_cast<uint64_t>(read_result >= 0 ? read_result : -1);

recover_read:
    arch::clac();
    g_user_access_recover_ip = 0;
    return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
}

uint64_t Syscall::sys_close(uint64_t arg0, uint64_t, uint64_t, uint64_t,
                            uint64_t *) {
    kernel::test::mark_vfs_touched();
    auto *cur = syscall_task();
    if (!cur)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    if (!vfsd_authorize_fd_op(vfsd::VFS_CLOSE, cur->id,
                              static_cast<int>(arg0)))
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    cur->fd_table.free(static_cast<int>(arg0));
    return static_cast<uint64_t>(errors::SYS_ERR_OK);
}

uint64_t Syscall::sys_fstat(uint64_t arg0, uint64_t arg1, uint64_t, uint64_t,
                            uint64_t *) {
    kernel::test::mark_vfs_touched();
    auto *cur = syscall_task();
    if (!cur)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    if (!vfsd_authorize_fd_op(vfsd::VFS_FSTAT, cur->id,
                              static_cast<int>(arg0)))
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    auto *f = cur->fd_table.get(static_cast<int>(arg0));
    if (!f)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    vfs::VfsStat kst{};
#if CONFIG_VFS_SRV
    if (f->open_id != 0) {
        if (!vfs_channel_client::fstat(*f, kst))
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    } else
#endif
    {
        if (!cap::fd_local_fstat(cur->fd_table, static_cast<int>(arg0),
                                 kst))
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
    if (!copy_stat_out(arg1, kst))
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    return static_cast<uint64_t>(errors::SYS_ERR_OK);
}

uint64_t Syscall::sys_write(uint64_t arg0, uint64_t arg1, uint64_t arg2,
                            uint64_t, uint64_t *) {
    kernel::test::mark_vfs_touched();
    auto *cur = syscall_task();
    if (!cur)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    if (!vfsd_authorize_fd_op(vfsd::VFS_WRITE, cur->id,
                              static_cast<int>(arg0)))
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    auto *f = cur->fd_table.get(static_cast<int>(arg0));
    if (!f)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    if (cap::fd_is_kind(*f, cap::FdKind::TIMERFD))
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    uint64_t count = arg2;
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto buf = checked(reinterpret_cast<const uint8_t *>(arg1), count);
    if (syscall_is_user_task() && !buf.valid())
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    if (count == 0)
        return static_cast<uint64_t>(errors::SYS_ERR_OK);
#if CONFIG_VFS_SRV
    if (f->open_id != 0) {
        const int64_t routed = vfs_channel_client::write(
            *f, *cur, buf.unsafe_ptr(), count);
        return static_cast<uint64_t>(routed >= 0 ? routed : 0);
    }
#endif
    if (!cap::fd_is_special_kind(*f))
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    int64_t written{};
    if (!syscall_is_user_task()) {
        written = cap::fd_special_write(*f, buf.unsafe_ptr(), count);
    } else {
        g_user_access_recover_ip = reinterpret_cast<uint64_t>(&&recover_write);
        NEXIOS_FAULT_RECOVERY_KEEP(recover_write);
        arch::stac();
        written = cap::fd_special_write(*f, buf.unsafe_ptr(), count);
        arch::clac();
        g_user_access_recover_ip = 0;
    }
    if (written > 0)
        f->offset += static_cast<uint64_t>(written);
    return static_cast<uint64_t>(written >= 0 ? written : 0);

recover_write:
    arch::clac();
    g_user_access_recover_ip = 0;
    return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
}

uint64_t Syscall::sys_lseek(uint64_t arg0, uint64_t arg1, uint64_t arg2,
                            uint64_t, uint64_t *) {
    kernel::test::mark_vfs_touched();
    auto *cur = syscall_task();
    if (!cur)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    auto *f = cur->fd_table.get(static_cast<int>(arg0));
    if (!f)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
#if CONFIG_VFS_SRV
    if (f->open_id != 0) {
        uint64_t pos = 0;
        const int64_t routed = vfs_channel_client::lseek(
            *f, static_cast<int64_t>(arg1), static_cast<int>(arg2), pos);
        if (routed < 0)
            return static_cast<uint64_t>(-1);
        return static_cast<uint64_t>(routed);
    }
#endif
    // Special fds: only /dev/null is seekable (devfs semantics).
    if (!cap::fd_is_kind(*f, cap::FdKind::DEV_NULL))
        return static_cast<uint64_t>(-1);
    const int64_t r = cap::fd_local_lseek(
        cur->fd_table, static_cast<int>(arg0), static_cast<int64_t>(arg1),
        static_cast<int>(arg2));
    return static_cast<uint64_t>(r >= 0 ? r : -1);
}

uint64_t Syscall::sys_ioctl(uint64_t arg0, uint64_t, uint64_t arg2,
                            uint64_t, uint64_t *) {
    kernel::test::mark_vfs_touched();
    auto *cur = syscall_task();
    if (cur == nullptr)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    auto *f = cur->fd_table.get(static_cast<int>(arg0));
    if (f == nullptr)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    (void)arg2;
    if (cap::fd_is_kind(*f, cap::FdKind::DEV_NULL) ||
        cap::fd_is_special_kind(*f))
        return static_cast<uint64_t>(static_cast<int64_t>(vfs::VFS_INVALID));
    return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
}

uint64_t Syscall::sys_readdir(uint64_t arg0, uint64_t arg1, uint64_t arg2,
                              uint64_t, uint64_t *) {
    kernel::test::mark_vfs_touched();
    auto *cur = syscall_task();
    if (!cur)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    auto *f = cur->fd_table.get(static_cast<int>(arg0));
    if (!f)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto pos_chk = checked(reinterpret_cast<uint64_t *>(arg1));
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto dent_chk = checked(reinterpret_cast<vfs::Dirent *>(arg2));
    if (syscall_is_user_task() && (!pos_chk.valid() || !dent_chk.valid()))
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    uint64_t position = 0;
    if (syscall_is_user_task())
        position = pos_chk.read();
    else
        position = *pos_chk.unsafe_ptr();
#if CONFIG_VFS_SRV
    if (f->open_id != 0) {
        vfs::Dirent kdent{};
        const int64_t routed = vfs_channel_client::readdir(
            *cur, static_cast<int>(arg0), position, kdent);
        if (routed != 0)
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
        if (syscall_is_user_task()) {
            if (!safe_copy_to_user(dent_chk.unsafe_ptr(), &kdent, 1))
                return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
            pos_chk.write(position);
        } else {
            *dent_chk.unsafe_ptr() = kdent;
            *pos_chk.unsafe_ptr() = position;
        }
        return static_cast<uint64_t>(errors::SYS_ERR_OK);
    }
#else
    (void)position;
#endif
    return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
}

uint64_t Syscall::sys_stat(uint64_t arg0, uint64_t arg1, uint64_t, uint64_t,
                           uint64_t *) {
    kernel::test::mark_vfs_touched();
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    const char *user_path = reinterpret_cast<const char *>(arg0);
    auto *cur = syscall_task();
    if (cur == nullptr)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    char path_buf[SYSCALL_MAX_PATH];
    const char *path = user_path;
    if (syscall_is_user_task()) {
        if (!strncpy_from_user(path_buf, user_path, SYSCALL_MAX_PATH))
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
        path = path_buf;
    }
#if CONFIG_VFS_SRV
    vfs::VfsStat kst{};
    const int64_t routed = vfs_channel_client::stat_path(*cur, path, kst);
    if (routed == vfs_channel_client::kRouteKernelLocal &&
        path != nullptr && path[0] == '/' && path[1] == 'd' &&
        path[2] == 'e' && path[3] == 'v' && path[4] == '/' &&
        path[5] != '\0') {
        kst.st_size = 0;
        kst.st_mode = static_cast<uint64_t>(vfs::S_IFCHR);
    } else if (routed != 0) {
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
    if (!copy_stat_out(arg1, kst))
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    return static_cast<uint64_t>(errors::SYS_ERR_OK);
#else
    (void)path;
    (void)arg1;
    return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
#endif
}

uint64_t Syscall::sys_dup(uint64_t arg0, uint64_t, uint64_t, uint64_t,
                          uint64_t *) {
    kernel::test::mark_vfs_touched();
    auto *cur = syscall_task();
    if (!cur)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    int old_fd = static_cast<int>(arg0);
    auto *old = cur->fd_table.get(old_fd);
    if (!old)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    int new_fd = cur->fd_table.alloc();
    if (new_fd < 0)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    cap::fd_share(cur->fd_table.fds[old_fd], cur->fd_table.fds[new_fd]);
    vfs_channel_client::note_dup();
    return static_cast<uint64_t>(new_fd);
}

uint64_t Syscall::sys_chdir(uint64_t arg0, uint64_t, uint64_t, uint64_t,
                            uint64_t *) {
    kernel::test::mark_vfs_touched();
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    const char *user_path = reinterpret_cast<const char *>(arg0);
    auto *cur = syscall_task();
    if (cur == nullptr)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    uint64_t pid = cur->id;
    char path_buf[SYSCALL_MAX_PATH];
    const char *path = user_path;
    if (syscall_is_user_task()) {
        if (!strncpy_from_user(path_buf, user_path, SYSCALL_MAX_PATH))
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
        path = path_buf;
    }
#if CONFIG_VFS_SRV
    vfs::VfsStat kst{};
    const int64_t routed = vfs_channel_client::stat_path(*cur, path, kst);
    bool is_dir = false;
    if (routed == vfs_channel_client::kRouteKernelLocal) {
        // Kernel-local devfs root is a directory; no VFSD path exists.
        is_dir = strcmp(path, "/dev") == 0;
    } else if (routed == 0) {
        is_dir = (kst.st_mode & vfs::S_IFDIR) != 0;
    } else {
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
    if (!is_dir)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    if (!vfsd_authorize(vfsd::VFS_CHDIR, pid, path, 0))
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    cur->cwd_lock_.lock();
    cap::cwd_set_handle(cur->cwd, path, 0, 0);
    cur->cwd_lock_.unlock();
    return static_cast<uint64_t>(errors::SYS_ERR_OK);
#else
    (void)pid;
    (void)path;
    return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
#endif
}

uint64_t Syscall::sys_pipe(uint64_t arg0, uint64_t, uint64_t, uint64_t,
                           uint64_t *) {
    kernel::test::mark_vfs_touched();
    auto *cur = syscall_task();
    if (cur == nullptr)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    int fds[2] = {-1, -1};
    if (cap::fd_pipe_create(cur->fd_table, fds) < 0)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *out = reinterpret_cast<int *>(arg0);
    if (syscall_is_user_task()) {
        auto fds_buf = checked(out, 2);
        if (!fds_buf.valid())
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
        if (!fds_buf.write(fds[0], 0))
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
        if (!fds_buf.write(fds[1], 1))
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    } else {
        out[0] = fds[0];
        out[1] = fds[1];
    }
    return static_cast<uint64_t>(errors::SYS_ERR_OK);
}

uint64_t Syscall::sys_dup2(uint64_t arg0, uint64_t arg1, uint64_t, uint64_t,
                           uint64_t *) {
    kernel::test::mark_vfs_touched();
    int old_fd = static_cast<int>(arg0);
    int new_fd = static_cast<int>(arg1);
    auto *t = syscall_task();
    if (!t)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    auto *old_desc = t->fd_table.get(old_fd);
    if (!old_desc)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    if (old_fd == new_fd)
        return static_cast<uint64_t>(new_fd);
    if (new_fd < 0 || static_cast<size_t>(new_fd) >= cap::kMaxFds)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    t->fd_table.free(new_fd);
    // fd_share adds the ResourceTracker fd accounting on the unused->used
    // transition; trailing used=true is a no-op.
    cap::fd_share(*old_desc, t->fd_table.fds[new_fd]);
    t->fd_table.fds[new_fd].used = true;
    vfs_channel_client::note_dup();
    return static_cast<uint64_t>(new_fd);
}

uint64_t Syscall::sys_mkdir(uint64_t arg0, uint64_t arg1, uint64_t, uint64_t,
                            uint64_t *) {
    kernel::test::mark_vfs_touched();
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    const char *user_path = reinterpret_cast<const char *>(arg0);
    auto *cur = syscall_task();
    if (cur == nullptr)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    char path_buf[SYSCALL_MAX_PATH];
    const char *path = user_path;
    if (syscall_is_user_task()) {
        if (!strncpy_from_user(path_buf, user_path, SYSCALL_MAX_PATH))
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
        path = path_buf;
    }
#if CONFIG_VFS_SRV
    const int64_t routed = vfs_channel_client::mkdir(
        *cur, path, static_cast<uint16_t>(arg1));
    if (routed != vfs_channel_client::kRouteKernelLocal)
        return routed == 0
                   ? static_cast<uint64_t>(errors::SYS_ERR_OK)
                   : static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
#else
    (void)path;
    (void)arg1;
#endif
    return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
}

uint64_t Syscall::sys_unlink(uint64_t arg0, uint64_t, uint64_t, uint64_t,
                             uint64_t *) {
    kernel::test::mark_vfs_touched();
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    const char *user_path = reinterpret_cast<const char *>(arg0);
    auto *cur = syscall_task();
    if (cur == nullptr)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    char path_buf[SYSCALL_MAX_PATH];
    const char *path = user_path;
    if (syscall_is_user_task()) {
        if (!strncpy_from_user(path_buf, user_path, SYSCALL_MAX_PATH))
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
        path = path_buf;
    }
#if CONFIG_VFS_SRV
    const int64_t routed = vfs_channel_client::unlink(*cur, path, false);
    if (routed != vfs_channel_client::kRouteKernelLocal)
        return routed == 0
                   ? static_cast<uint64_t>(errors::SYS_ERR_OK)
                   : static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
#else
    (void)path;
#endif
    return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
}

uint64_t Syscall::sys_rmdir(uint64_t arg0, uint64_t, uint64_t, uint64_t,
                            uint64_t *) {
    kernel::test::mark_vfs_touched();
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    const char *user_path = reinterpret_cast<const char *>(arg0);
    auto *cur = syscall_task();
    if (cur == nullptr)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    char path_buf[SYSCALL_MAX_PATH];
    const char *path = user_path;
    if (syscall_is_user_task()) {
        if (!strncpy_from_user(path_buf, user_path, SYSCALL_MAX_PATH))
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
        path = path_buf;
    }
#if CONFIG_VFS_SRV
    const int64_t routed = vfs_channel_client::unlink(*cur, path, true);
    if (routed != vfs_channel_client::kRouteKernelLocal)
        return routed == 0
                   ? static_cast<uint64_t>(errors::SYS_ERR_OK)
                   : static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
#else
    (void)path;
#endif
    return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
}

} // namespace kernel

namespace kernel::vfs_channel_client {

bool authorize(uint64_t op, uint64_t pid, const char *path, uint64_t ino) {
    return vfsd_authorize(op, pid, path, ino);
}

} // namespace kernel::vfs_channel_client
