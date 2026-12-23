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

/// @file syscall_helpers.hpp
/// @brief Helpers used by syscall handlers — current task, path resolution, fd
/// management.

#include <types.hpp>
#include <kernel/task/task.hpp>
#include <kernel/cap/fd_table.hpp>

namespace kernel {

constexpr uint64_t SYSCALL_MAX_PATH = 256;

/// @brief Get the currently running task from the scheduler.
/// @return Pointer to the current TaskControlBlock.
TaskControlBlock *syscall_task();
/// @brief Check if the current task is a user-space task.
/// @return true if user task (has user page table).
bool syscall_is_user_task();
/// @brief Install a /dev special descriptor (DEV_*/PIPE) in the current
///        task's fd table.  Fail-closed on unknown paths/full table.
int syscall_open_special(const char *path, uint64_t flags);
/// @brief Resolve a path and open it as a file descriptor (VFSD route or
///        kernel-local special fd).  Default-OFF fails closed.
int syscall_path_open(const char *path, uint64_t flags);
/// @brief True when a descriptor is a POSIX timerfd (FdKind::TIMERFD;
/// defined in syscall_handlers_posix_time.cpp).
bool is_timerfd_fd(const cap::FileDescription &fd);
/// @brief Blocking timerfd read helper (issue #76; defined in
/// syscall_handlers_posix_time.cpp). Returns 8 on success or -errno.
/// @param tag Packed (slot_gen << 32) | slot index from fd.offset.
/// @param nonblock True when O_NONBLOCK is set on the fd.
uint64_t timerfd_read_entry(uint64_t tag, uint8_t *buffer, uint64_t count,
                            bool nonblock);
/// @brief Read the 5th syscall argument from the trap frame (issue #317,
/// option b). The 4-arg ABI leaves one dedicated register free for all
/// defined syscalls: x86_64 rdi, aarch64 x4, riscv64 a4. No entry-stub
/// change: the register is already in the frame handed to the handler.
/// Single source of truth (was a TU-local copy in the ipc handler).
/// @param regs Trap-frame word array (may be null in tests → 0).
static inline uint64_t syscall_arg4(const uint64_t *regs) noexcept {
#if defined(CONFIG_ARCH_X86_64)
    return regs ? regs[5] : 0;  // rdi
#elif defined(CONFIG_ARCH_AARCH64)
    return regs ? regs[4] : 0;  // x4
#elif defined(CONFIG_ARCH_RISCV64)
    return regs ? regs[13] : 0;  // a4
#else
    (void)regs;
    return 0;
#endif
}

} // namespace kernel
