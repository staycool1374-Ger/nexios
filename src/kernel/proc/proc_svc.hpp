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

/// @file proc_svc.hpp
/// @brief Proc-mgr service layer (F11 Stage A+B, #564): owns the CURRENT
///        process-syscall bodies (fork/exec/waitpid/getpid/kill/signal/
///        sigreturn), moved statement-identical out of
///        syscall_handlers_process.cpp / syscall_handlers_misc.cpp.
///        The Syscall::sys_* wrappers keep their exact signatures, FAST/
///        FULL classification and caller-context mechanism, and delegate
///        here — behavior-identity with the knob OFF (INV-PROC-7). Stage B
///        adds the proxy verdict call inside the bodies (still in caller
///        context, INV-PROC-1; deny-only, INV-PROC-11); handle_decision()
///        is the verdict validator for that path. sigreturn/getpid take
///        no verdict (mechanism-only split / O(1) read — documented at the
///        bodies).

#pragma once

#include <types.hpp>
#include <kernel/nexios_config.h>
#include <kernel/proc/proc_errors.hpp>
#include <kernel/proc/proc_wire.hpp>
#include <kernel/ipc/vfs_types.hpp>

namespace kernel::proc {

/// @brief Service owner of the process-syscall mechanisms (all static,
///        syscall-context only, never ISR).
class ProcSvc {
  public:
    /// @brief Clone the calling task (moved from Syscall::sys_fork).
    /// @param regs Caller trap frame (child context derives from it).
    /// @return Child id, or SYS_ERR_GENERIC_FAIL.
    static uint64_t fork(uint64_t, uint64_t, uint64_t, uint64_t,
                         uint64_t *regs);

    /// @brief Reap or await a child (moved from Syscall::sys_waitpid).
    /// @param target_pid Child id, or (uint64_t)-1 for any child.
    /// @param status_va User out-param for the exit code (validated).
    /// @param wait_flags WNOHANG bit (bit 0) and future flags.
    /// @return Reaped child id, 0 (WNOHANG, nothing ready), or a typed fail.
    static uint64_t waitpid(uint64_t target_pid, uint64_t status_va,
                            uint64_t wait_flags, uint64_t, uint64_t *);

    /// @brief Replace the calling image (moved from Syscall::sys_exec).
    /// @param regs Caller trap frame (restored into the new image).
    /// @return SYS_ERR_OK on success (no return to caller), fail otherwise.
    static uint64_t exec(uint64_t, uint64_t, uint64_t, uint64_t,
                         uint64_t *regs);

    /// @brief Deliver a signal (moved from Syscall::sys_kill).
    /// @return SYS_ERR_OK on delivery, SYS_ERR_GENERIC_FAIL otherwise.
    static uint64_t kill(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t *);

    /// @brief Install a signal handler (moved from Syscall::sys_signal).
    /// @return SYS_ERR_OK on install, SYS_ERR_GENERIC_FAIL otherwise.
    static uint64_t signal(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t *);

    /// @brief Restore a signal-interrupted trap frame (moved from
    ///        Syscall::sys_sigreturn; mechanism only, no proxy leg).
    /// @param regs Caller trap frame (restored in place).
    /// @return SYS_ERR_OK on restore, SYS_ERR_GENERIC_FAIL otherwise.
    static uint64_t sigreturn(uint64_t, uint64_t, uint64_t, uint64_t,
                              uint64_t *regs);

    /// @brief O(1) identity read (moved from Syscall::sys_getpid).
    /// @return Caller id, or 0 when no calling task exists.
    static uint64_t getpid(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t *);

    /// @brief Validate a proc-mgr verdict (Stage B entry point, live).
    ///        Unknown op or non-zero reserved fields refuse with
    ///        BAD_REQUEST; STOP/RESUME refuse with STOP_REFUSED (deny-only
    ///        verdicts, INV-PROC-11 — the PD never owns a stop
    ///        disposition). A non-zero PD verdict status on a served op is
    ///        mapped by the proxy to STOP_REFUSED (fail closed).
    /// @return The mapped ProcError (OK = verdict accepted for dispatch).
    static errors::ProcError
    handle_decision(const ProcMgrRpc &decision) noexcept;
};

/// @brief Vnode-free procfs node view (#476 S5-A): ino/mode/size/pid;
///        the renderer below replaces the retired procfs Vnode engine.
struct ProcfsNode {
    uint64_t ino;
    uint16_t mode;
    uint64_t size;
    uint64_t pid;
    uint8_t is_dir;
};

/// @brief Resolve @p path (e.g. "/proc/meminfo", "/proc/self/stat",
///        "/proc/<pid>") to a node view.  False when absent/unknown.
bool procfs_lookup(const char *path, ProcfsNode &out) noexcept;
/// @brief Enumerate /proc root entries (static entries first, then live
///        task PIDs).  Returns false at end/invalid position.
bool procfs_readdir(uint64_t &pos, vfs::Dirent &dent) noexcept;
/// @brief Render a procfs file (meminfo, pci, health, self/pid stat and
///        watchdog) into @p buf bounded by @p cap.  False for directories
///        or unknown paths.
bool procfs_render_path(const char *path, uint8_t *buf, uint64_t cap,
                        uint64_t &out_len) noexcept;

} // namespace kernel::proc
