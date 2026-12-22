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

/// @file vfs_channel_client.hpp
/// @brief Kernel per-open VFSD channel/route client (issue #476 S4):
///        bounded 48 B VfsRpc control plus per-open SPSC map/read/write/
///        fstat/close/fault channels; zero VFSD RPC for mapped REMOTE
///        read/write; async close/revoke with typed -EIO on epoch/death.
///        Implementation lives in the retained legacy vfs/vfs.cpp until
///        S5 (callers include only this header).

#include <types.hpp>
#include <kernel/nexios_config.h>
#include <kernel/cap/fd_table.hpp>
#include <kernel/ipc/vfs_types.hpp>

namespace kernel {
struct TaskControlBlock;
}

namespace kernel::vfs_channel_client {

/// @brief Sentinel: path belongs to a kernel-local facility (/dev,
///        ioctl/chdir/anon-pipe/timerfd/stdio) -> unchanged kernel path.
inline constexpr int64_t kRouteKernelLocal = -4095;

/// @name Control-plane route entry points
/// @{
int64_t open(TaskControlBlock &task, const char *path, uint64_t flags);
int64_t stat_path(TaskControlBlock &task, const char *path,
                  vfs::VfsStat &out);
int64_t readdir(TaskControlBlock &task, int fd, uint64_t &pos,
                vfs::Dirent &dent);
int64_t mkdir(TaskControlBlock &task, const char *path, uint16_t mode);
int64_t unlink(TaskControlBlock &task, const char *path, bool rmdir);
int64_t read(cap::FileDescription &f, TaskControlBlock &task, uint8_t *out,
             uint64_t count);
int64_t write(cap::FileDescription &f, TaskControlBlock &task,
              const uint8_t *in, uint64_t count);
int64_t lseek(cap::FileDescription &f, int64_t offset, int whence,
              uint64_t &out_pos);
bool fstat(const cap::FileDescription &f, vfs::VfsStat &out);
bool is_pd_fd(const cap::FileDescription &f);
/// @brief Last-reference close (channel reclaim + async VFSD close).
void finish_close(const vfs_srv::OpenDescRelease &rel, bool allow_ipc);
/// @brief Task-death unwind for one dying task.
void task_died(TaskControlBlock &task, uint64_t task_id, uint32_t generation);
/// @brief Snapshot isolation reset (routes + channels + close ring).
void snapshot_reset();
/// @brief Authorization hook (implemented by the kernel fs handlers).
bool authorize(uint64_t op, uint64_t pid, const char *path, uint64_t ino);
/// @brief Unchanged kernel authorization helper (implemented in
///        syscall_handlers_fs.cpp; forwards to the broker + legacy vfsd).
bool route_authorize(uint64_t op, uint64_t pid, const char *path,
                     uint64_t ino);
/// @}

/// @name Counters / diagnostics
/// @{
void note_auth();
void note_dup();
void note_rpc();
void note_channel_wait();
void note_notify();
void note_block_call();
void note_rollback();
vfs_srv::VfsRouteStats route_stats();
void route_stats_reset();
/// @}

/// @name Per-open channel mechanism
/// @{
void chan_init();
vfs_srv::VfsChanStats chan_stats();
void chan_stats_reset();
size_t chan_live_count();
void notify_pulse(TaskControlBlock &caller, uint64_t target_id,
                  uint64_t value);
void chan_task_died(TaskControlBlock &task, uint64_t task_id,
                    uint32_t generation);
void chan_on_pd_death(uint64_t pid, uint32_t gen);
void chan_snapshot_reset();
void chan_note_rpc_claim_busy() noexcept;
int64_t open_local(uint8_t backend, uint32_t &out_slot,
                   uint32_t &out_gen, uint8_t *&out_stage);
int64_t mint_remote(uint64_t pd_handle, uint64_t file_size, uint32_t mode,
                    uint32_t &out_slot, uint32_t &out_gen,
                    uint64_t &out_phys);
int64_t bind_remote(uint32_t slot, uint32_t gen);
uint8_t *local_buffer(uint32_t slot, uint32_t gen);
uint8_t *scratch_buffer(uint32_t slot);
int64_t remote_io(uint32_t slot, uint32_t gen, bool is_write,
                  uint64_t offset, uint8_t *buf, uint32_t len,
                  uint32_t &out_len, uint64_t &out_file_size);
int64_t release(uint32_t slot, uint32_t gen);
/// @}

/// @name Bound staging-window cache (proxy/route)
/// @{
bool bound_or_rebind();
void record_bound(uint64_t phys, uint64_t pages, uint8_t mask,
                  uint32_t epoch);
uint8_t bound_mask(uint32_t epoch);
uint64_t bound_phys();
uint8_t *window_base();
void bound_clear();
/// @}

/// @name QE fault-injection seams
/// @{
void test_stall_service(bool on) noexcept;
void test_inject_send_failure(uint32_t count) noexcept;
bool test_inject_stale_cpl(uint32_t slot, uint32_t gen) noexcept;
bool test_waiter_present(uint32_t slot, uint32_t gen) noexcept;
/// @}

} // namespace kernel::vfs_channel_client
