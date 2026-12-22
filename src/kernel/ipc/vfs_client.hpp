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

/// @file vfs_client.hpp
/// @brief Kernel VFSD client (issue #476 S4): VFS_SRV bind, TaskDef PID/
///        fault hooks, identity/epoch/revoke lifecycle and constants.
///        Implementation lives in the retained legacy vfs/vfs.cpp until
///        S5 (callers include only this header).  VFSD owns the
///        namespace/backends/open/policy; this client only carries the
///        bounded control RPC and lifecycle hooks.

#include <types.hpp>
#include <kernel/nexios_config.h>
#include <kernel/ipc/vfs_types.hpp>
#include <kernel/cap/fd_table.hpp>
#include <kernel/memory/checked_ptr.hpp>

namespace kernel {
struct TaskControlBlock;

namespace vfs_client {

/// @brief Opaque kernel-local VFS handle (S4 fallback path; S5 removes).
struct LocalNode;

/// @brief Control staging window size (4 pages).
inline constexpr uint64_t kControlPages = vfs_srv::kVfsRegionPages;
/// @brief Initrd handoff chunk size (2 MiB; each chunk is a DMA_REGION).
inline constexpr uint64_t kInitrdChunkBytes = CONFIG_USER_SHM_REGION_SIZE;
/// @brief Initrd handoff budget (6 MiB / 3 chunks at the S4 target).
inline constexpr uint64_t kInitrdMaxBytes = CONFIG_VFS_INITRD_MAX_BYTES;
inline constexpr uint64_t kInitrdMaxChunks = CONFIG_VFS_INITRD_MAX_CHUNKS;
/// @brief Per-open channel budget.
inline constexpr uint64_t kMaxChannels = CONFIG_VFS_MAX_CHANNELS;

/// @brief Record the VFSD PID (TaskDef hook / bootstrap registration).
void set_pid(uint64_t pid) noexcept;
/// @brief Get the recorded VFSD PID (0 when unset).
uint64_t get_pid() noexcept;
/// @brief True when the VFSD task is live for the recorded generation.
bool alive() noexcept;
/// @brief Proxy epoch (bumped on restart / snapshot reset / boot table).
uint32_t epoch() noexcept;
/// @brief Bump the epoch and purge tombstones (restart path).
void bump_epoch() noexcept;
/// @brief Supervisor/TaskDef hook: record a restart (store pid, bump epoch,
///        revoke channels and wake waiters typed -EIO).
void on_restart(uint64_t pid);
/// @brief Teardown/PID-death hook (generation-checked revoke cascade).
void on_pd_death(uint64_t pid, uint32_t gen);
/// @brief Teardown hook: latch a dead owner's id+generation (lock-free).
void note_dead_owner(uint32_t owner_id, uint32_t owner_gen);
/// @brief Bind the VFS_SRV PD (CAP_GET rounds then BIND).
bool bind();
/// @brief Backend availability mask from the last bind.
uint8_t backend_mask();
/// @brief True when @p backend bit is set in the bound mask.
bool backend_available(vfs_srv::VfsBackend backend);
/// @brief Generic 48 B control RPC (validate server/epoch/owner/op).
bool rpc(const vfs_srv::VfsRpc &req, vfs_srv::VfsRpc &reply);
/// @brief One-shot corrupt-backend drill.
int64_t fault_corrupt();
/// @brief Capture/restore the (pid, gen, epoch) identity (test isolate).
vfs_srv::VfsSrvIdentity capture_identity() noexcept;
void restore_identity(const vfs_srv::VfsSrvIdentity &identity);
/// @brief Test isolation reset (channels/routes/close ring/counters).
void snapshot_reset();
/// @brief Route counters.
vfs_srv::VfsRouteStats route_stats();
void route_stats_reset();
/// @brief Ask the live PD to drop its staging window (QE fault seam).
bool test_drop_pd_window();


/// @name Kernel-local VFS fallback client (default/OFF path)
///       Clean non-vfs facade over the retained kernel VFS TUs until S5.
/// @{
void local_init();
bool local_mount_initrd_root();
bool local_mount_devfs();
bool local_mount_procfs();
bool local_mount_tmpfs();
bool local_mount_fat32(const char *mount_point);
void local_mount_ramdisk();
bool local_mount_named(const char *fs_name, const char *mount_point);

LocalNode *local_resolve(const char *path);
LocalNode *local_resolve_parent(const char *path, const char *&out_name);
void local_release(LocalNode *node);
bool local_identity_match(const LocalNode *before, const LocalNode *after,
                          uint64_t ino_before);
uint64_t local_ino(const LocalNode *node);
uint64_t local_size(const LocalNode *node);
uint16_t local_mode(const LocalNode *node);
bool local_is_dir(const LocalNode *node);
bool local_is_reg(const LocalNode *node);
bool local_has_read(const LocalNode *node);
bool local_has_write(const LocalNode *node);
bool local_has_lseek(const LocalNode *node);
bool local_has_fstat(const LocalNode *node);
bool local_has_ioctl(const LocalNode *node);
int64_t local_read(LocalNode *node, uint8_t *buffer, uint64_t count,
                   uint64_t offset);
int64_t local_write(LocalNode *node, const uint8_t *buffer, uint64_t count,
                    uint64_t offset);
int64_t local_lseek(LocalNode *node, int64_t offset, int whence,
                    uint64_t *out_pos);
int local_fstat(LocalNode *node, vfs::VfsStat &st);
int local_ioctl(LocalNode *node, uint64_t request,
                kernel::CheckedPtr<uint8_t> arg);
bool local_readdir_merged(LocalNode *node, uint64_t &pos, vfs::Dirent &dent);
LocalNode *local_lookup_child(LocalNode *node, const char *name);
int local_create_child(LocalNode *parent, const char *name, uint16_t mode);
int local_mkdir_child(LocalNode *parent, const char *name, uint16_t mode);
int local_unlink_child(LocalNode *parent, const char *name);
errors::VfsError local_mkdir_err(const char *path, uint16_t mode);
errors::VfsError local_unlink_err(const char *path);
errors::VfsError local_create_err(const char *path, uint16_t mode);
int local_create_pipe(int fds[2]);

LocalNode *local_root_vnode();
void local_node_open(LocalNode *node, uint64_t flags);
void local_node_hold(LocalNode *node);
bool local_node_drop(LocalNode *node);
void local_node_drop_maybe_close(LocalNode *node);
void local_node_release_ref(LocalNode *node);
void local_fd_release_node(LocalNode *node, bool allow_ipc);
void local_fd_release_noref(LocalNode *node);

/// @brief Initialise /dev/tty stdio fds 0..2 on a new task (elf load).
void local_open_std_fds(TaskControlBlock &tcb);
/// @brief Ensure exec keeps valid /dev/tty stdio fds (elf exec path).
void local_prepare_exec_std_fds(TaskControlBlock &tcb);
/// @}

} // namespace vfs_client
} // namespace kernel
