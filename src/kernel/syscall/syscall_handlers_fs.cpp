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
/// close, stat, etc.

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
#if CONFIG_VFS_SRV
#endif
#include <kernel/ipc/ipc.hpp>
#include <kernel/memory/checked_ptr.hpp>
#include <kernel/memory/mempool.hpp>
#include <kernel/memory/vmm.hpp>
#include <kernel/test/test_isolate.hpp>
#include <string.hpp>

namespace kernel {

#if CONFIG_CAP_BROKER && CONFIG_CAP_BROKER_ENFORCE
/// @brief Issue #515 VFS consult: advisory pre-flip (absent entry
/// allows, FALLBACK-3); an explicit broker deny refuses. Runs after the
/// kernel-task bypass and before any vfsd IPC so a deny costs no RPC.
/// always_inline: the OFF/ENFORCE=0 leg must emit zero code (I1).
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

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
static bool vfsd_authorize(uint64_t op_type, uint64_t pid, const char *path,
                           uint64_t ino = 0) {
    // Kernel tasks (is_user_ == false) are trusted — bypass IPC authorization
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
    // VULN-C4: carry the resolved object's inode so vfsd authorizes against
    // the specific resolved object, not just the path string.  `arg1` is
    // unused by every existing vfsd handler and by userspace/vfsd.c, so no
    // layout change is required on either side.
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

    // Kernel tasks (is_user_ == false) are trusted — bypass IPC authorization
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

/// @brief Resolve-first authorization for path syscalls (VULN-C4).
/// Resolves the target BEFORE the (blocking) vfsd_authorize IPC, captures the
/// resolved object's identity (ino + fs-instance), authorizes, then re-resolves
/// and compares identity.  If the object changed while the CPU was yielded to
/// vfsd, the syscall fails instead of operating on a different object.
/// @param op_type vfsd operation type (VFS_OPEN, VFS_STAT, ...).
/// @param pid Sender task id.
/// @param path Path to authorize + operate on.
/// @param[out] out_vn The re-validated resolved vnode on success.
/// @return true if authorized AND object identity unchanged.
static bool resolve_then_authorize(uint64_t op_type, uint64_t pid,
                                   const char *path, vfs_client::LocalNode *&out_vn) {
    vfs_client::LocalNode *vn = vfs_client::local_resolve(path);
    if (!vn)
        return false;
    uint64_t ino = vfs_client::local_ino(vn);
    if (!vfsd_authorize(op_type, pid, path, ino)) {
        vfs_client::local_release(vn); // issue #268
        return false;
    }
    vfs_client::LocalNode *vn2 = vfs_client::local_resolve(path);
    // Compare BEFORE releasing (vn may be freed by the release below).
    // Identity covers per-lookup vnodes over read-only images (#332).
    bool ok = vfs_client::local_identity_match(vn, vn2, ino);
    vfs_client::local_release(vn);
    if (!ok) {
        vfs_client::local_release(vn2);
        return false;
    }
    out_vn = vn2;
    return true;
}

/// @brief Resolve-first authorization for create/mkdir/unlink/rmdir, which
/// operate on the parent directory + leaf name.
static bool resolve_parent_then_authorize(uint64_t op_type, uint64_t pid,
                                          const char *path, const char *&out_name,
                                          vfs_client::LocalNode *&out_parent) {
    const char *name = nullptr;
    vfs_client::LocalNode *parent = vfs_client::local_resolve_parent(path, name);
    if (!parent || !name || !*name) {
        vfs_client::local_release(parent); // issue #268 (null-safe)
        return false;
    }
    uint64_t ino = vfs_client::local_ino(parent);
    if (!vfsd_authorize(op_type, pid, path, ino)) {
        vfs_client::local_release(parent);
        return false;
    }
    const char *name2 = nullptr;
    vfs_client::LocalNode *parent2 = vfs_client::local_resolve_parent(path, name2);
    // Compare BEFORE releasing (parent may be freed by the release below).
    bool ok = (vfs_client::local_identity_match(parent, parent2, ino) && name2 &&
               *name2 != '\0');
    vfs_client::local_release(parent);
    if (!ok) {
        vfs_client::local_release(parent2);
        return false;
    }
    out_name = name2;
    out_parent = parent2;
    return true;
}

uint64_t Syscall::sys_open(uint64_t arg0, uint64_t arg1, uint64_t, uint64_t,
                           uint64_t *) {
    kernel::test::mark_vfs_touched();
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    const char *user_path = reinterpret_cast<const char *>(arg0);
    uint64_t pid = syscall_task() ? syscall_task()->id : 0;
    char path_buf[SYSCALL_MAX_PATH];
    const char *path = user_path;
    if (syscall_is_user_task()) {
        if (!strncpy_from_user(path_buf, user_path, SYSCALL_MAX_PATH))
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
        path = path_buf;
    }
#if CONFIG_VFS_SRV
    if (auto *route_task = syscall_task()) {
        const int64_t routed =
            vfs_channel_client::open(*route_task, path, arg1);
        if (routed != vfs_channel_client::kRouteKernelLocal) {
            if (routed < 0)
                return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
            return static_cast<uint64_t>(routed);
        }
    }
#endif
    vfs_client::LocalNode *vn = nullptr;
    if (resolve_then_authorize(vfsd::VFS_OPEN, pid, path, vn)) {
        // Ownership transfers to the fd slot on success; release when
        // the table is full (issue #268).
        int fd = syscall_task_open(vn, arg1);
        if (fd < 0)
            vfs_client::local_release(vn);
        return static_cast<uint64_t>(fd);
    }
    if (arg1 & vfs::O_CREAT) {
        // Target does not exist yet — authorize + create in the parent dir.
        // Create-intent op (issue #341): the daemon cannot approve this
        // under VFS_OPEN (its open of a missing path always fails), so
        // the O_CREAT branch authorizes as VFS_OPEN_CREATE (sole caller).
        const char *name = nullptr;
        vfs_client::LocalNode *parent = nullptr;
        if (resolve_parent_then_authorize(vfsd::VFS_OPEN_CREATE, pid, path,
                                          name, parent)) {
            if (vfs_client::local_create_child(parent, name, vfs::S_IFREG) ==
                0) {
                vfs_client::LocalNode *created = vfs_client::local_resolve(path);
                if (created) {
                    int fd = syscall_task_open(created, arg1);
                    if (fd < 0)
                        vfs_client::local_release(created);
                    vfs_client::local_release(parent);
                    return static_cast<uint64_t>(fd);
                }
            }
            vfs_client::local_release(parent); // issue #268
        }
    }
    return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
}

uint64_t Syscall::sys_read(uint64_t arg0, uint64_t arg1, uint64_t arg2,
                           uint64_t, uint64_t *) {
    kernel::test::mark_vfs_touched();
    auto *cur = syscall_task();
    if (!cur)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    if (!vfsd_authorize_fd_op(vfsd::VFS_READ, cur->id, static_cast<int>(arg0)))
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    auto *f = cur->fd_table.get(static_cast<int>(arg0));
    if (!f)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    uint64_t count = arg2;
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto buf = checked(reinterpret_cast<uint8_t *>(arg1), count);
    if (syscall_is_user_task() && !buf.valid())
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    // Issue #76: timerfd read bypasses the vnode ops table (the counter
    // lives in the PosixTime registry, not in a filesystem backend).
    // S4: timerfd descriptors are vnode-less FdKind::TIMERFD; check them
    // before the null-vnode VFSD channel route so they never go to VFSD.
    if (is_timerfd_fd(*f)) {
        const bool nonblock = (f->flags & vfs::O_NONBLOCK) != 0;
        return timerfd_read_entry(f->offset, buf.unsafe_ptr(), count,
                                  nonblock);
    }
#if CONFIG_VFS_SRV
    if (cap::fd_local_node(*f) == nullptr) {
        const int64_t routed =
            vfs_channel_client::read(*f, *cur, buf.unsafe_ptr(), count);
        if (routed >= 0)
            return static_cast<uint64_t>(routed);
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
#endif
    auto *local_node = reinterpret_cast<vfs_client::LocalNode *>(
        cap::fd_local_node(*f));
    if (local_node == nullptr || !vfs_client::local_has_read(local_node))
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    // MP-4 (SMAP): ops->read writes user memory directly (generic vnode code
    // uses kernel buffers elsewhere, so stac cannot live inside the op).
    // Arm fault recovery + stac around the call so a #PF on the user buffer
    // returns -1 instead of panicking, and AC is cleared on every path.
    // Split above the keep-alive edge: the goto below must not cross a
    // non-vacuous initialization (issue #149).
    int64_t read_result{};
    g_user_access_recover_ip = reinterpret_cast<uint64_t>(&&recover_read);
    NEXIOS_FAULT_RECOVERY_KEEP(recover_read);
    arch::stac();
    read_result = vfs_client::local_read(local_node, buf.unsafe_ptr(),
                                         count, f->offset);
    arch::clac();
    g_user_access_recover_ip = 0;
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
    if (!vfsd_authorize_fd_op(vfsd::VFS_CLOSE, cur->id, static_cast<int>(arg0)))
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    int fd = static_cast<int>(arg0);
    cur->fd_table.free(fd);
    return static_cast<uint64_t>(errors::SYS_ERR_OK);
}

uint64_t Syscall::sys_fstat(uint64_t arg0, uint64_t arg1, uint64_t, uint64_t,
                            uint64_t *) {
    kernel::test::mark_vfs_touched();
    auto *cur = syscall_task();
    if (!cur)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    if (!vfsd_authorize_fd_op(vfsd::VFS_FSTAT, cur->id, static_cast<int>(arg0)))
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    auto *f = cur->fd_table.get(static_cast<int>(arg0));
    if (!f)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    // Issue #476 S4: timerfd descriptors are vnode-less; serve the local
    // TIMERFD stat before both the VFSD channel route and the vnode path.
    if (is_timerfd_fd(*f)) {
        vfs::VfsStat kst{};
        if (!cap::fd_local_fstat(cur->fd_table, static_cast<int>(arg0), kst))
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        auto st = checked(reinterpret_cast<vfs::VfsStat *>(arg1));
        if (syscall_is_user_task() && !st.valid())
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
        if (syscall_is_user_task()) {
            if (!safe_copy_to_user(st.unsafe_ptr(), &kst, 1))
                return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
        } else {
            *st.unsafe_ptr() = kst;
        }
        return static_cast<uint64_t>(errors::SYS_ERR_OK);
    }
#if CONFIG_VFS_SRV
    if (cap::fd_local_node(*f) == nullptr) {
        vfs::VfsStat kst{};
        if (!vfs_channel_client::fstat(*f, kst))
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        auto st = checked(reinterpret_cast<vfs::VfsStat *>(arg1));
        if (syscall_is_user_task() && !st.valid())
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
        if (syscall_is_user_task()) {
            if (!safe_copy_to_user(st.unsafe_ptr(), &kst, 1))
                return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
        } else {
            *st.unsafe_ptr() = kst;
        }
        return static_cast<uint64_t>(errors::SYS_ERR_OK);
    }
#endif
    auto *local_node = reinterpret_cast<vfs_client::LocalNode *>(
        f != nullptr ? cap::fd_local_node(*f) : nullptr);
    if (!f || local_node == nullptr ||
        !vfs_client::local_has_fstat(local_node))
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto st = checked(reinterpret_cast<vfs::VfsStat *>(arg1));
    if (syscall_is_user_task() && !st.valid())
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    // MP-4 (SMAP): build into a kernel-local VfsStat, then safe_copy to user
    // (the vnode op derefs a kernel buffer; the user copy is stac-wrapped).
    vfs::VfsStat kst{};
    int rstat = vfs_client::local_fstat(local_node, kst);
    if (rstat != 0)
        return static_cast<uint64_t>(rstat);
    // Issue #175: kernel-task callers need the result too — safe_copy
    // rejects kernel addresses, so copy directly on the kernel path.
    if (syscall_is_user_task()) {
        if (!safe_copy_to_user(st.unsafe_ptr(), &kst, 1))
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    } else {
        *st.unsafe_ptr() = kst;
    }
    return static_cast<uint64_t>(errors::SYS_ERR_OK);
}

uint64_t Syscall::sys_write(uint64_t arg0, uint64_t arg1, uint64_t arg2,
                            uint64_t, uint64_t *) {
    kernel::test::mark_vfs_touched();
    auto *cur = syscall_task();
    if (!cur)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    if (!vfsd_authorize_fd_op(vfsd::VFS_WRITE, cur->id, static_cast<int>(arg0)))
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    auto *f = cur->fd_table.get(static_cast<int>(arg0));
    if (!f)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    if (cap::fd_is_kind(*f, cap::FdKind::TIMERFD))
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
#if CONFIG_VFS_SRV
    if (cap::fd_local_node(*f) == nullptr) {
        uint64_t count = arg2;
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        auto buf = checked(reinterpret_cast<const uint8_t *>(arg1), count);
        if (syscall_is_user_task() && !buf.valid())
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
        if (count == 0)
            return static_cast<uint64_t>(errors::SYS_ERR_OK);
        const int64_t routed = vfs_channel_client::write(
            *f, *cur, buf.unsafe_ptr(), count);
        return static_cast<uint64_t>(routed >= 0 ? routed : 0);
    }
#endif
    auto *local_node = reinterpret_cast<vfs_client::LocalNode *>(
        cap::fd_local_node(*f));
    if (local_node == nullptr || !vfs_client::local_has_write(local_node))
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    uint64_t count = arg2;
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto buf = checked(reinterpret_cast<const uint8_t *>(arg1), count);
    if (syscall_is_user_task() && !buf.valid())
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);

    // Kernel tasks (no page table): buffer is already in kernel space, no
    // bounce buffer needed (mirrors the vfsd_authorize kernel bypass pattern).
    if (count == 0)
        return static_cast<uint64_t>(errors::SYS_ERR_OK); // zero-length write: zero bytes written (count, not status)
    if (!syscall_is_user_task()) {
        int64_t r = vfs_client::local_write(local_node, buf.unsafe_ptr(),
                                            count, f->offset);
        if (r > 0)
            f->offset += static_cast<uint64_t>(r);
        return static_cast<uint64_t>(r >= 0 ? r : 0);
    }
    // Fast path: single-page user write via HHDM (no alloc, no copy).
    // The HHDM maps all physical RAM 1:1 at arch::HHDM_OFFSET, so translating
    // the user VA to a physical address gives a directly-readable kernel pointer.
    {
        uint64_t user_va = reinterpret_cast<uint64_t>(buf.unsafe_ptr());
        uint64_t page_va = user_va & ~0xFFFULL;
        uint64_t page_off = user_va & 0xFFFULL;
        if (page_off + count <= 4096) {
            uint64_t phys = VMM::virt_to_phys_in_pml4(page_va, cur->get_page_table());
            if (phys == 0)
                return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
            auto *kaddr = reinterpret_cast<uint8_t *>(arch::HHDM_OFFSET +
                                                      phys + page_off);
            int64_t r = vfs_client::local_write(local_node, kaddr, count,
                                                f->offset);
            if (r > 0)
                f->offset += static_cast<uint64_t>(r);
            return static_cast<uint64_t>(r >= 0 ? r : 0);
        }
    }
    // Slow path: multi-page write — kernel bounce buffer with fault recovery.
    // This path is rare (most writes fit in a single page).
    constexpr uint64_t kMaxWriteBounce = 1 << 20; // 1 MiB
    if (count > kMaxWriteBounce)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    uint8_t *kb = static_cast<uint8_t *>(MemPool::alloc(count));
    if (!kb)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    if (!safe_copy_from_user(kb, buf.unsafe_ptr(), count)) {
        MemPool::free(kb);
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
    int64_t r = vfs_client::local_write(local_node, kb, count, f->offset);
    MemPool::free(kb);
    if (r > 0)
        f->offset += static_cast<uint64_t>(r);
    return static_cast<uint64_t>(r >= 0 ? r : 0);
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
    if (cap::fd_local_node(*f) == nullptr) {
        uint64_t pos = 0;
        const int64_t routed = vfs_channel_client::lseek(
            *f, static_cast<int64_t>(arg1), static_cast<int>(arg2), pos);
        if (routed < 0)
            return static_cast<uint64_t>(-1);
        return static_cast<uint64_t>(routed);
    }
#endif
    auto *local_node = reinterpret_cast<vfs_client::LocalNode *>(
        cap::fd_local_node(*f));
    if (local_node == nullptr || !vfs_client::local_has_lseek(local_node))
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    // Issue #176: validate whence at dispatch — backends historically
    // accepted bogus values silently (null_lseek fell through with a stale
    // offset, tmpfs ignores whence entirely).
    int whence = static_cast<int>(arg2);
    if (whence != vfs::SEEK_SET && whence != vfs::SEEK_CUR &&
        whence != vfs::SEEK_END)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    int64_t r = vfs_client::local_lseek(local_node,
                                        static_cast<int64_t>(arg1), whence,
                                        &f->offset);
    return static_cast<uint64_t>(r >= 0 ? r : -1);
}

uint64_t Syscall::sys_ioctl(uint64_t arg0, uint64_t arg1, uint64_t arg2,
                            uint64_t, uint64_t *) {
    kernel::test::mark_vfs_touched();
    auto *cur = syscall_task();
    if (!cur)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    auto *f = cur->fd_table.get(static_cast<int>(arg0));
    auto *local_node = reinterpret_cast<vfs_client::LocalNode *>(
        f != nullptr ? cap::fd_local_node(*f) : nullptr);
    if (!f || local_node == nullptr ||
        !vfs_client::local_has_ioctl(local_node))
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto arg_chk = checked(reinterpret_cast<uint8_t *>(arg2), sizeof(uint64_t));
    // H5 cheap-first: the integer compare precedes the two pure predicate
    // calls (all side-effect-free, so the reorder is behavior-identical).
    if (arg2 != 0 && syscall_is_user_task() && !arg_chk.valid())
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    return static_cast<uint64_t>(
        vfs_client::local_ioctl(local_node, arg1, arg_chk));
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
    // Kernel-task callers pass kernel addresses: CheckedPtr::read/write
    // fail closed on those, so dereference directly (issue #175).
    uint64_t position = 0;
    if (syscall_is_user_task())
        position = pos_chk.read();
    else
        position = *pos_chk.unsafe_ptr();
#if CONFIG_VFS_SRV
    if (cap::fd_local_node(*f) == nullptr) {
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
#endif
    auto *local_node = reinterpret_cast<vfs_client::LocalNode *>(
        cap::fd_local_node(*f));
    if (local_node == nullptr)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    // MP-4 (SMAP): readdir writes the Dirent through a generic vnode op; build
    // into a kernel local, then safe_copy to user (stac-wrapped). The
    // merged helper overlays child mount points (#346) and tolerates a
    // missing readdir hook (empty underlying phase, mounts still listed).
    vfs::Dirent kdent{};
    int r = vfs_client::local_readdir_merged(local_node, position, kdent) ? 0
                                                                          : -1;
    if (r == 0) {
        if (syscall_is_user_task()) {
            if (!safe_copy_to_user(dent_chk.unsafe_ptr(), &kdent, 1))
                return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
            pos_chk.write(position);
        } else {
            *dent_chk.unsafe_ptr() = kdent;
            *pos_chk.unsafe_ptr() = position;
        }
    }
    return r == 0
               ? static_cast<uint64_t>(errors::SYS_ERR_OK)
               : static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
}

uint64_t Syscall::sys_stat(uint64_t arg0, uint64_t arg1, uint64_t, uint64_t,
                           uint64_t *) {
    kernel::test::mark_vfs_touched();
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    const char *user_path = reinterpret_cast<const char *>(arg0);
    uint64_t pid = syscall_task() ? syscall_task()->id : 0;
    char path_buf[SYSCALL_MAX_PATH];
    const char *path = user_path;
    if (syscall_is_user_task()) {
        if (!strncpy_from_user(path_buf, user_path, SYSCALL_MAX_PATH))
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
        path = path_buf;
    }
#if CONFIG_VFS_SRV
    if (auto *route_task = syscall_task()) {
        vfs::VfsStat kst_route{};
        const int64_t routed =
            vfs_channel_client::stat_path(*route_task, path, kst_route);
        if (routed != vfs_channel_client::kRouteKernelLocal) {
            if (routed < 0)
                return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
            // NOLINTNEXTLINE(performance-no-int-to-ptr)
            auto st_r = checked(reinterpret_cast<vfs::VfsStat *>(arg1));
            if (syscall_is_user_task() && !st_r.valid())
                return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
            if (syscall_is_user_task()) {
                if (!safe_copy_to_user(st_r.unsafe_ptr(), &kst_route, 1))
                    return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
            } else {
                *st_r.unsafe_ptr() = kst_route;
            }
            return static_cast<uint64_t>(errors::SYS_ERR_OK);
        }
    }
#endif
    vfs_client::LocalNode *vn = nullptr;
    if (!resolve_then_authorize(vfsd::VFS_STAT, pid, path, vn) || !vn ||
        !vfs_client::local_has_fstat(vn)) {
        vfs_client::local_release(vn); // issue #268 (null-safe)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto st = checked(reinterpret_cast<vfs::VfsStat *>(arg1));
    if (syscall_is_user_task() && !st.valid()) {
        vfs_client::local_release(vn); // issue #268
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
    // MP-4 (SMAP): local VfsStat + safe_copy_to_user (see sys_fstat).
    vfs::VfsStat kst{};
    int rstat = vfs_client::local_fstat(vn, kst);
    if (rstat != 0) {
        vfs_client::local_release(vn); // issue #268
        return static_cast<uint64_t>(rstat);
    }
    // Issue #175: kernel-task callers need the result too (see sys_fstat).
    if (syscall_is_user_task()) {
        if (!safe_copy_to_user(st.unsafe_ptr(), &kst, 1)) {
            vfs_client::local_release(vn); // issue #268
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
        }
    } else {
        *st.unsafe_ptr() = kst;
    }
    vfs_client::local_release(vn); // issue #268
    return static_cast<uint64_t>(errors::SYS_ERR_OK);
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
    uint64_t pid = syscall_task() ? syscall_task()->id : 0;
    char path_buf[SYSCALL_MAX_PATH];
    const char *path = user_path;
    const char *resolved_path = nullptr;
    if (syscall_is_user_task()) {
        if (!strncpy_from_user(path_buf, user_path, SYSCALL_MAX_PATH))
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
        path = path_buf;
        resolved_path = path_buf;
    } else {
        resolved_path = user_path;
    }
    vfs_client::LocalNode *vn = nullptr;
    if (!resolve_then_authorize(vfsd::VFS_CHDIR, pid, path, vn) || !vn)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    auto *cur = syscall_task();
    if (!cur) {
        vfs_client::local_release(vn); // issue #268
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
    if (!vfs_client::local_is_dir(vn)) {
        vfs_client::local_release(vn); // issue #268
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
    cur->cwd_lock_.lock();
    // Issue #268: transfer the resolve() reference to the task (no inc);
    // when already there, drop just the fresh reference (alias-safe).
    auto *old = static_cast<vfs_client::LocalNode *>(cap::cwd_legacy_vnode(cur->cwd));
    if (vn == old) {
        cur->cwd_lock_.unlock();
        vfs_client::local_release(vn);
    } else {
        cap::cwd_legacy_set(cur->cwd, vn);
        cur->cwd_lock_.unlock();
        vfs_client::local_release(old);
    }
    cap::cwd_set_handle(cur->cwd, resolved_path, 0, 0);
    return static_cast<uint64_t>(errors::SYS_ERR_OK);
}

uint64_t Syscall::sys_pipe(uint64_t arg0, uint64_t, uint64_t, uint64_t,
                           uint64_t *) {
    kernel::test::mark_vfs_touched();
    int fds[2];
    int result = vfs_client::local_create_pipe(fds);
    if (result < 0)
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
    uint64_t pid = syscall_task() ? syscall_task()->id : 0;
    char path_buf[SYSCALL_MAX_PATH];
    const char *path = user_path;
    if (syscall_is_user_task()) {
        if (!strncpy_from_user(path_buf, user_path, SYSCALL_MAX_PATH))
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
        path = path_buf;
    }
#if CONFIG_VFS_SRV
    if (auto *route_task = syscall_task()) {
        const int64_t routed = vfs_channel_client::mkdir(
            *route_task, path, static_cast<uint16_t>(arg1));
        if (routed != vfs_channel_client::kRouteKernelLocal)
            return routed == 0
                       ? static_cast<uint64_t>(errors::SYS_ERR_OK)
                       : static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
#endif
    const char *name = nullptr;
    vfs_client::LocalNode *parent = nullptr;
    if (!resolve_parent_then_authorize(vfsd::VFS_MKDIR, pid, path, name,
                                       parent))
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    int r = vfs_client::local_mkdir_child(parent, name,
                                          static_cast<uint16_t>(arg1));
    vfs_client::local_release(parent); // issue #268
    return r == 0
               ? static_cast<uint64_t>(errors::SYS_ERR_OK)
               : static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
}

uint64_t Syscall::sys_unlink(uint64_t arg0, uint64_t, uint64_t, uint64_t,
                             uint64_t *) {
    kernel::test::mark_vfs_touched();
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    const char *user_path = reinterpret_cast<const char *>(arg0);
    uint64_t pid = syscall_task() ? syscall_task()->id : 0;
    char path_buf[SYSCALL_MAX_PATH];
    const char *path = user_path;
    if (syscall_is_user_task()) {
        if (!strncpy_from_user(path_buf, user_path, SYSCALL_MAX_PATH))
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
        path = path_buf;
    }
#if CONFIG_VFS_SRV
    if (auto *route_task = syscall_task()) {
        const int64_t routed =
            vfs_channel_client::unlink(*route_task, path, false);
        if (routed != vfs_channel_client::kRouteKernelLocal)
            return routed == 0
                       ? static_cast<uint64_t>(errors::SYS_ERR_OK)
                       : static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
#endif
    const char *name = nullptr;
    vfs_client::LocalNode *parent = nullptr;
    if (!resolve_parent_then_authorize(vfsd::VFS_UNLINK, pid, path, name,
                                       parent))
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    int r = vfs_client::local_unlink_child(parent, name);
    vfs_client::local_release(parent); // issue #268
    return r == 0
               ? static_cast<uint64_t>(errors::SYS_ERR_OK)
               : static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
}

uint64_t Syscall::sys_rmdir(uint64_t arg0, uint64_t, uint64_t, uint64_t,
                            uint64_t *) {
    kernel::test::mark_vfs_touched();
    // rmdir is just unlink with directory semantics (enforced by FS)
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    const char *user_path = reinterpret_cast<const char *>(arg0);
    uint64_t pid = syscall_task() ? syscall_task()->id : 0;
    char path_buf[SYSCALL_MAX_PATH];
    const char *path = user_path;
    if (syscall_is_user_task()) {
        if (!strncpy_from_user(path_buf, user_path, SYSCALL_MAX_PATH))
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
        path = path_buf;
    }
#if CONFIG_VFS_SRV
    if (auto *route_task = syscall_task()) {
        const int64_t routed =
            vfs_channel_client::unlink(*route_task, path, true);
        if (routed != vfs_channel_client::kRouteKernelLocal)
            return routed == 0
                       ? static_cast<uint64_t>(errors::SYS_ERR_OK)
                       : static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
#endif
    const char *name = nullptr;
    vfs_client::LocalNode *parent = nullptr;
    if (!resolve_parent_then_authorize(vfsd::VFS_RMDIR, pid, path, name,
                                       parent))
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    int r = vfs_client::local_unlink_child(parent, name);
    vfs_client::local_release(parent); // issue #268
    return r == 0
               ? static_cast<uint64_t>(errors::SYS_ERR_OK)
               : static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
}

} // namespace kernel

namespace kernel::vfs_channel_client {

/// @brief Unchanged kernel authorization hook (broker + vfsd).
bool authorize(uint64_t op, uint64_t pid, const char *path, uint64_t ino) {
    return vfsd_authorize(op, pid, path, ino);
}

} // namespace kernel::vfs_channel_client
