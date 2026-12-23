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
///        Implementation lives in the retained S4 ipc/ipc.cpp home
///        (#476 S5-A).  VFSD owns the namespace/backends/open/policy; this
///        client carries the bounded control RPC, lifecycle hooks and the
///        pure client probe wrappers (declared in namespace vfs_srv below).

#include <types.hpp>
#include <kernel/nexios_config.h>
#include <kernel/ipc/vfs_types.hpp>
#include <kernel/cap/fd_table.hpp>
#include <kernel/memory/checked_ptr.hpp>

namespace kernel {
struct TaskControlBlock;

namespace vfs_client {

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


} // namespace vfs_client

namespace vfs_srv {
/// @brief Pure client probe wrappers (#476 S5-A): control-window RPCs with
///        VFSD-owned backends; used by vfsd_live/backend diagnostics.
int64_t vfs_srv_open(VfsBackend backend, const char *path, uint64_t flags,
                     uint64_t &handle);
int64_t vfs_srv_close(uint64_t handle);
int64_t vfs_srv_read(uint64_t handle, uint64_t offset, uint8_t *out,
                     uint64_t size);
int64_t vfs_srv_write(uint64_t handle, uint64_t offset, const uint8_t *in,
                      uint64_t size);
int64_t vfs_srv_stat(VfsBackend backend, const char *path,
                     uint64_t &st_size, uint64_t &st_mode);
int64_t vfs_srv_readdir(VfsBackend backend, const char *path,
                        uint64_t &next_ino, char *name_out);
int64_t vfs_srv_create(VfsBackend backend, const char *path, uint64_t mode);
int64_t vfs_srv_unlink(VfsBackend backend, const char *path);
bool vfs_srv_backend_status(VfsBackend backend, VfsBackendStatus &out);
int64_t vfs_srv_fault_backend(VfsBackend backend);
int64_t vfs_srv_resolve(VfsBackend backend, const char *path,
                        VfsResolveResult &out);
int64_t vfs_srv_open_meta(VfsBackend backend, const char *path,
                          uint64_t flags, bool create,
                          uint32_t expected_parent_ino,
                          uint32_t expected_object_ino, VfsOpenMeta &out);
} // namespace vfs_srv
} // namespace kernel
