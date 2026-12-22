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

/// @file vfs_srv.hpp
/// @brief VFS server proxy (issue #47, strangler step a → step b3; #517
///        Option C microkernel completion: serialized staging control
///        plane, lock-free-wake REMOTE/LOCAL channels, PD-mediated
///        namespace authorization, revoke cascade, bounded lifecycle).
///        Kernel-side contract for the userspace vfs-srv PD: 48 B wire
///        RPC, PID/epoch identity, tombstone drain, per-open channel ABI,
///        and the sys_* proxy entry points. Everything here is
///        declaration-only; definitions live in vfs_srv.cpp inside
///        `#if CONFIG_VFS_SRV`, so the OFF build (`CONFIG_VFS_SRV=0`,
///        shipped default) is byte-identical to the pre-#47 tree.

#include <types.hpp>
#include <kernel/nexios_config.h>
#include <kernel/ipc/vfs_types.hpp>

namespace kernel::vfs_srv {

#if CONFIG_VFS_SRV

/// @brief Wire ops carried in VfsRpc::op (server dispatch switch).
///        Ops 0..8 are the frozen step-a ABI; 9..19 are step b3; 20..24
///        are the #517 Option C control plane / channel ops.
void set_vfs_srv_pid(uint64_t pid);
/// @brief Get the recorded vfs-srv PID (0 when unset).
uint64_t get_vfs_srv_pid();
/// @brief True when the server task is live (present, not TERMINATED/REAPED)
///        and the recorded identity generation matches.
bool vfs_srv_alive();
/// @brief Proxy epoch (bumped on restart / snapshot reset / boot table).
uint32_t vfs_srv_epoch();
/// @brief Bump the epoch (skip 0) and purge tombstones (server restart path).
void vfs_srv_bump_epoch();
/// @brief Supervisor hook: record a restart (store pid, bump epoch, revoke).
void vfs_srv_on_restart(uint64_t pid);
/// @brief Teardown hook: latch a dead owner's id+generation (lock-free).
void vfs_srv_note_dead_owner(uint32_t owner_id, uint32_t owner_gen);
/// @brief Generic RPC: validate server, bounded wait, validated reply.
[[nodiscard]] bool vfs_srv_rpc(const VfsRpc &req, VfsRpc &reply);
/// @brief One-shot claim (staging/serialized control plane).
/// @return true with rc=0 on success, false with rc=-EAGAIN when busy.
[[nodiscard]] bool vfs_srv_claim_or_busy(int64_t &rc);
/// @brief Release the control-plane claim.
void vfs_srv_release_claim();

/// @brief One-shot corrupt-backend drill (INJECT_CORRUPT probe).
int64_t vfs_srv_fault_corrupt();

/// @brief Bind the server: CAP_GET rounds (index order) then BIND last.
bool vfs_srv_bind();

/// @brief Backend availability mask from the last bind (bit per VfsBackend).
uint8_t vfs_srv_backend_mask();
/// @brief True when the backend bit is set in the bound mask.
bool vfs_srv_backend_available(VfsBackend backend);

// ---- Legacy proxy entry points (parity / diagnostics, #47 step-b3) ----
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

// ---- #517 Option C control-plane wrappers (claim-serialized) ----
/// @brief PD namespace resolve (canonical path ≤ 63 B).
int64_t vfs_srv_resolve(VfsBackend backend, const char *path,
                        VfsResolveResult &out);
/// @brief OPEN with metadata/preconditions (expected inos 0 = none).
int64_t vfs_srv_open_meta(VfsBackend backend, const char *path,
                          uint64_t flags, bool create,
                          uint32_t expected_parent_ino,
                          uint32_t expected_object_ino, VfsOpenMeta &out);
/// @brief STAT with ino equality precondition.
int64_t vfs_srv_stat_meta(VfsBackend backend, const char *path,
                          uint32_t expected_ino, VfsStatMeta &out);
/// @brief READDIR one entry (0 entry / 1 end).
int64_t vfs_srv_readdir_meta(VfsBackend backend, const char *path,
                             uint64_t &next_ino, char *name_out);
/// @brief MKDIR with parent/object preconditions.
int64_t vfs_srv_mkdir(VfsBackend backend, const char *path, uint32_t mode,
                      uint32_t expected_parent_ino,
                      uint32_t expected_object_ino,
                      VfsMutateResult &out);
/// @brief RMDIR with preconditions.
int64_t vfs_srv_rmdir(VfsBackend backend, const char *path,
                      uint32_t expected_parent_ino,
                      uint32_t expected_object_ino,
                      VfsMutateResult &out);
/// @brief UNLINK with preconditions.
int64_t vfs_srv_unlink_meta(VfsBackend backend, const char *path,
                            uint32_t expected_parent_ino,
                            uint32_t expected_object_ino,
                            VfsMutateResult &out);

/// @brief CHANNEL_BIND (gen in rsvd2, frame handle in size).
int64_t vfs_srv_channel_bind(uint32_t slot, uint64_t phys,
                             uint64_t frame_handle, uint32_t chan_gen);

/// @brief Task-context async close (NONBLOCK send, ring fallback, bounded).
int64_t vfs_srv_close_async_task(uint64_t pd_handle);
/// @brief Teardown enqueue-only close (no IPC, no blocking).
void vfs_srv_close_enqueue_teardown(uint64_t pd_handle);
/// @brief Drain the pending-close ring (called under the claim).
void vfs_srv_drain_pending_close();

/// @brief PD identity/death hooks (generation-checked).
void vfs_srv_record_pd_identity(uint64_t pid, uint32_t gen, uint32_t epoch);
void vfs_srv_on_pd_death(uint64_t pid, uint32_t gen);
/// @brief Snapshot save/restore of (pid, gen, epoch).
VfsSrvIdentity vfs_srv_capture_identity();
void vfs_srv_restore_identity(const VfsSrvIdentity &identity);
/// @brief Test isolation reset (channels/routes/close ring/counters).
void vfs_srv_snapshot_reset();
/// @brief Route stats (see vfs_route.hpp getter semantics).
VfsRouteStats vfs_srv_route_stats();
void vfs_srv_route_stats_reset();

/// @brief Test seam (issue #517 QE): ask the live PD to clear its staging
///        window (g_win_va=0) so window-gated ops reply -ENOSYS and the
///        CHANNEL_SERVICE path is exercised without dereferencing it.
///        The next vfs_srv_bind() (CAP_GET) remaps the window.
bool vfs_srv_test_drop_pd_window();

#endif // CONFIG_VFS_SRV

} // namespace kernel::vfs_srv
