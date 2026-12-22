#pragma once

/*
 * NexIOS RTOS — Development Roadmap / Kernel Core
 * Copyright (C) 2026 Arnold Hasshold
 *
 * S4 compatibility header: legacy VFS daemon message ABI moved to
 * <kernel/ipc/vfs_types.hpp>; PID accessors forward to the pd_registry
 * VFS_SRV role cell (removed in S5).
 */

#include <types.hpp>
#include <kernel/ipc/vfs_types.hpp>

namespace kernel {

struct TaskControlBlock;

namespace vfsd {

/// @brief Record the PID of the VFS daemon task.
void set_vfsd_pid(uint64_t pid);
/// @brief Get the recorded VFS daemon PID.
/// @return The PID, or 0 if not yet set.
uint64_t get_vfsd_pid();
/// @brief Check if the current task is the VFS daemon.
/// @return true if the current task's PID matches the daemon PID.
bool is_vfsd_task();

} // namespace vfsd
} // namespace kernel
