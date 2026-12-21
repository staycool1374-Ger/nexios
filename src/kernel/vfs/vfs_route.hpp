#pragma once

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

/// @file vfs_route.hpp
/// @brief VFS microkernel route layer (issue #517 Option C).
///        Canonical paths (≤ 63 B), prefix→backend map, claim-serialized
///        control RPCs, PD RESOLVE + unchanged kernel auth + TOCTOU
///        preconditions, exclusive per-open io token, LOCAL (INITRD/
///        FAT32/RAMDISK/PROCFS) vs REMOTE (TMPFS) policy, chunked
///        transfer with short/EOF rules, rollback close and task-death
///        unwind. Whole TU is `#if CONFIG_VFS_SRV` (OFF emits nothing).

#include <types.hpp>
#include <kernel/nexios_config.h>
#include <kernel/vfs/vfs.hpp>
#include <kernel/vfs/vfs_srv.hpp>

namespace kernel {
struct TaskControlBlock;
}

namespace kernel::vfs_route {

#if CONFIG_VFS_SRV

/// @brief Sentinel: the path belongs to a kernel-local facility (`/dev`,
///        ioctl/chdir/etc.) and should take the unchanged kernel path.
constexpr int64_t kRouteKernelLocal = -4095;

// ---- bound cache / shared staging window (legacy proxy + route) ----
bool vfs_srv_bound_or_rebind();
void vfs_srv_record_bound(uint64_t phys, uint64_t pages, uint8_t mask,
                          uint32_t epoch);
uint8_t vfs_srv_bound_mask(uint32_t epoch);
uint64_t vfs_srv_bound_phys();
uint8_t *vfs_srv_window_base();
void vfs_srv_bound_clear();

/// @brief Unchanged kernel authorization hook (implemented in
///        syscall_handlers_fs.cpp; counts auth_calls, broker + vfsd).
bool vfs_route_authorize(uint64_t op, uint64_t pid, const char *path,
                         uint64_t ino);
/// @brief Increment the route auth_calls counter (fs handler hooks).
void vfs_route_note_auth();
/// @brief Increment the route dup_shares counter (dup/dup2 hooks).
void vfs_route_note_dup();
/// @brief Increment the route vfs_rpcs counter (per PD RPC attempt).
void vfs_route_note_rpc();
/// @brief Increment the route channel_waits counter (per channel wait).
void vfs_route_note_channel_wait();
/// @brief Increment the route notifies counter (accepted wake pulse).
void vfs_route_note_notify();
/// @brief Increment the route block_calls counter (user-path vfsd IPC).
void vfs_route_note_block_call();
/// @brief Increment the route rollbacks counter (open/rollback close).
void vfs_route_note_rollback();

vfs_srv::VfsRouteStats vfs_route_stats();
void vfs_route_stats_reset();
/// @brief Snapshot isolation reset: pool lock zero descriptors/live,
///        clear bound cache and counters.
void vfs_route_snapshot_reset();
/// @brief Task-death unwind: clear matching pool temp refs under the pool
///        lock, then teardown close enqueue outside locks (no IPC).
void vfs_route_task_died(TaskControlBlock &task, uint64_t task_id,
                         uint32_t generation);
/// @brief Last-reference close: channel reclaim + PD close (async task or
///        teardown enqueue-only per allow_ipc).
void vfs_route_finish_close(const vfs::OpenDescRelease &rel, bool allow_ipc);

/// @brief Open a path (existing or O_CREAT) into a new fd.
/// @return fd >= 0, kRouteKernelLocal (kernel fallback), or -errno.
int64_t vfs_route_open(TaskControlBlock &task, const char *path,
                       uint64_t flags);
/// @brief Stat a path.
/// @return 0, kRouteKernelLocal, or -errno.
int64_t vfs_route_stat(TaskControlBlock &task, const char *path,
                       vfs::VfsStat &out);
/// @brief Readdir on a PD-backed fd: 0 entry, 1 end, or -errno.
int64_t vfs_route_readdir(TaskControlBlock &task, int fd, uint64_t &pos,
                          vfs::Dirent &dent);
int64_t vfs_route_mkdir(TaskControlBlock &task, const char *path,
                        uint16_t mode);
int64_t vfs_route_unlink(TaskControlBlock &task, const char *path,
                         bool rmdir);
/// @brief Chunked PD-fd read (user-safe copy; LOCAL staging / REMOTE ring).
int64_t vfs_route_read(vfs::FileDescription &f, TaskControlBlock &task,
                       uint8_t *out, uint64_t count);
int64_t vfs_route_write(vfs::FileDescription &f, TaskControlBlock &task,
                        const uint8_t *in, uint64_t count);
int64_t vfs_route_lseek(vfs::FileDescription &f, int64_t offset, int whence,
                        uint64_t &out_pos);
bool vfs_route_fstat(const vfs::FileDescription &f, vfs::VfsStat &out);
bool vfs_route_is_pd_fd(const vfs::FileDescription &f);

#endif // CONFIG_VFS_SRV

} // namespace kernel::vfs_route
