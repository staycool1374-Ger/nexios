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

/// @file vfs_chan.hpp
/// @brief Per-open VFS channels (issue #517 Option C).
///        4-slot table: FREE → MINTING → MINTED → BINDING → BINDING_RPC
///        → OPEN → CLOSING|REVOKED → RECLAIMING → FREE. REMOTE (TMPFS
///        only) owns a 4-page user-contiguous shared ring frame mapped
///        through a PD CSpace FrameCap (no IRQ-off locks around CNode /
///        IPC / Notify / TimerWheel); LOCAL (INITRD/FAT32/RAMDISK/
///        PROCFS) uses a kernel-private 4 KiB stage with no cap/bind.
///        Whole TU is `#if CONFIG_VFS_SRV` (OFF emits zero symbols).

#include <types.hpp>
#include <kernel/nexios_config.h>
#include <kernel/vfs/vfs_srv.hpp>

namespace kernel {
struct TaskControlBlock;
}

namespace kernel::vfs_chan {

#if CONFIG_VFS_SRV

/// @brief Initialise the channel table / notify objects (idempotent).
void vfs_chan_init();
/// @brief Copy current channel counters.
vfs_srv::VfsChanStats vfs_chan_stats();
/// @brief Zero channel counters.
void vfs_chan_stats_reset();
/// @brief Number of occupied channel slots (FREE excluded).
size_t vfs_chan_live_count();

/// @brief Authenticated wake pulse from the recorded vfs-srv PD: caller
///        must be the live recorded (pid, gen); validates slot/state/gen/
///        waiter tuple under the channel lock, then notifies outside locks.
void vfs_chan_notify_pulse(TaskControlBlock &caller, uint64_t target_id,
                           uint64_t value);

/// @brief Task-death unwind for one dying task: clears only that task's
///        op/waiter state under the channel lock, then runs cancellation/
///        notify/remove_waiter/fc release outside locks. Sibling refs keep
///        an OPEN slot alive.
void vfs_chan_task_died(TaskControlBlock &task, uint64_t task_id,
                        uint32_t generation);

/// @brief PD death/restart revoke cascade (generation-checked).
void vfs_chan_on_pd_death(uint64_t pid, uint32_t gen);

/// @brief Snapshot isolation reset (reclaim all slots, notify.init).
void vfs_chan_snapshot_reset();
/// @brief Count a control-plane claim-busy refusal in channel stats.
void vfs_chan_note_rpc_claim_busy() noexcept;

/// @brief Reserve a LOCAL (kernel-private stage) channel slot.
int64_t vfs_chan_open_local(uint8_t backend, uint32_t &out_slot,
                            uint32_t &out_gen, uint8_t *&out_stage);

/// @brief Mint a REMOTE (TMPFS) channel frame + FrameCap (no bind yet).
int64_t vfs_chan_mint_remote(uint64_t pd_handle, uint64_t file_size,
                             uint32_t mode, uint32_t &out_slot,
                             uint32_t &out_gen, uint64_t &out_phys);

/// @brief Bind a MINTED remote channel into the PD CSpace and CHANNEL_BIND.
int64_t vfs_chan_bind_remote(uint32_t slot, uint32_t gen);

/// @brief Kernel-private 4 KiB stage for a LOCAL channel (nullptr fail-closed).
uint8_t *vfs_chan_local_buffer(uint32_t slot, uint32_t gen);
/// @brief Kernel-private scratch buffer for REMOTE chunk staging (slot
///        index only; caller holds the exclusive open token).
uint8_t *vfs_chan_scratch_buffer(uint32_t slot);

/// @brief One chunked REMOTE ring read/write (≤ 4 KiB) with bounded wake/
///        wait, strict ring validation, cpl sequence checks and -EIO on
///        malformed/future cpl (revokes the channel).
/// @return bytes transferred (0..len) or negated errno.
int64_t vfs_chan_remote_io(uint32_t slot, uint32_t gen, bool is_write,
                           uint64_t offset, uint8_t *buf, uint32_t len,
                           uint32_t &out_len, uint64_t &out_file_size);

/// @brief Release/reclaim a channel slot (single owner; LOCAL clear or
///        REMOTE remove_if/revoke/release).
int64_t vfs_chan_release(uint32_t slot, uint32_t gen);

// ---- QE fault-injection seams (issue #517 testbed gate) ----
// Deterministic test controls for the REMOTE channel fault paths.  All
// seam state is reset by vfs_chan_init() and vfs_chan_snapshot_reset().
/// @brief Stall the PD service wake: send_service_wake reports success but
///        delivers no IPC and sets pending_wake_needed (next op flushes).
void vfs_chan_test_stall_service(bool on) noexcept;
/// @brief Fail the next @p count CHANNEL_SERVICE wake sends (IPC send
///        failure path: wake_send_failures++, pending_wake_needed=1).
void vfs_chan_test_inject_send_failure(uint32_t count) noexcept;
/// @brief Post a synthetic stale completion (seq = current req_seq - 1)
///        into the slot's cpl ring; the next wait consumes/discards it
///        (stale_cpl_discards++).  True when a cpl element was posted.
[[nodiscard]] bool vfs_chan_test_inject_stale_cpl(uint32_t slot,
                                                  uint32_t gen) noexcept;
/// @brief True while a task is registered as the slot's channel waiter
///        (peer blocked in wait_for_cpl; deterministic kill/revoke target).
[[nodiscard]] bool vfs_chan_test_waiter_present(uint32_t slot,
                                                uint32_t gen) noexcept;

#endif // CONFIG_VFS_SRV

} // namespace kernel::vfs_chan
