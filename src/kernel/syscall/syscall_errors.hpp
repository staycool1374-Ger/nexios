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

/// @file syscall_errors.hpp
/// @brief Syscall error codes aggregated from all subsystems (X-macro table).

#include <types.hpp>
#include <assert.hpp>
#include <kernel/task/sched_context_errors.hpp>

namespace kernel::errors {

#define SYSCALL_ERROR_CODES                                                    \
    X(OK, 0, "OK")                                                             \
    X(INVALID_NUMBER, 1, "Invalid syscall number")                             \
    X(INVALID_ARGS, 2, "Invalid syscall arguments")                            \
    X(FAULT, 3, "Page fault during syscall")                                   \
    /* §2 errno-shaped low block (issue #712): returned negated, so libc      \
       maps -13/-14/-22 to EACCES/EFAULT/EINVAL.  Never renumber. */           \
    X(EACCES, 13, "Permission denied")                                         \
    X(EFAULT, 14, "Bad address")                                               \
    X(EINVAL, 22, "Invalid argument")                                          \
    /* Task subsystem errors (100+) */                                         \
    X(TASK_OOM, 101, "Task out of memory")                                     \
    X(TASK_TABLE_FULL, 102, "Task table full")                                 \
    X(TASK_STACK_ALLOC, 103, "Kernel stack allocation failed")                 \
    X(TASK_USTACK_ALLOC, 104, "User stack allocation failed")                  \
    X(TASK_PML4_CLONE, 105, "PML4 clone failed")                               \
    X(TASK_NOT_FOUND, 106, "Task not found")                                   \
    X(TASK_INVALID_ARG, 107, "Task invalid argument")                          \
    X(TASK_INVALID_STATE, 108, "Task invalid state")                           \
    X(TLS_INVALID_BASE, 109, "Invalid TLS base address")                       \
    /* PMM subsystem errors (200+) */                                          \
    X(PMM_OOM, 201, "Physical memory exhausted")                               \
    X(PMM_USER_OOM, 202, "User physical memory exhausted")                     \
    X(PMM_TABLE_OOM, 203, "Page table pool exhausted")                         \
    X(PMM_INVALID, 204, "Invalid physical address")                            \
    /* VMM subsystem errors (300+) */                                          \
    X(VMM_PAGE_ALLOC, 301, "Failed to allocate page table page")               \
    X(VMM_PML4_ALLOC, 302, "Failed to allocate PML4 page")                     \
    X(VMM_INVALID_ADDR, 303, "Invalid virtual address")                        \
    X(VMM_NOT_MAPPED, 304, "Virtual address not mapped")                       \
    /* Sync subsystem errors (400+) */                                         \
    X(SYNC_NO_TASK, 401, "No current task context")                            \
    X(SYNC_MAX_WAITERS, 402, "Maximum waiters exceeded")                       \
    X(SYNC_ALREADY_INIT, 403, "Already initialized")                           \
    X(SYNC_NOT_OWNER, 404, "Not the lock owner")                               \
    X(SYNC_NOT_LOCKED, 405, "Lock not held")                                   \
    X(SYNC_QUEUE_FULL, 406, "Message queue full")                              \
    X(SYNC_QUEUE_EMPTY, 407, "Message queue empty")                            \
    X(SYNC_MSG_TOO_LARGE, 408, "Message too large")                            \
    X(SYNC_ALREADY_WAITING, 409, "Already waiting")                            \
    X(SYNC_INVALID_ARGS, 410, "Invalid arguments")                             \
    X(SYNC_BUFFER_FULL, 411, "Buffer full")                                    \
    X(SYNC_BUFFER_EMPTY, 412, "Buffer empty")                                  \
    X(SYNC_NO_WAITER, 413, "No waiter to notify")                              \
    X(SYNC_INTERRUPTED, 414, "Interrupted by signal")                          \
    /* VFS subsystem errors (500+) */                                          \
    X(VFS_INVALID_FD, 501, "Invalid file descriptor")                          \
    X(VFS_FD_TABLE_FULL, 502, "FD table full")                                 \
    X(VFS_NOT_FOUND, 503, "Path not found")                                    \
    X(VFS_NOT_DIR, 504, "Not a directory")                                     \
    X(VFS_IS_DIR, 505, "Is a directory")                                       \
    X(VFS_EXISTS, 506, "Already exists")                                       \
    X(VFS_NOT_EMPTY, 507, "Directory not empty")                               \
    X(VFS_NO_DEVICE, 508, "No such device")                                    \
    X(VFS_NO_SPACE, 509, "No space left")                                      \
    X(VFS_PERMISSION, 510, "Permission denied")                                \
    X(VFS_INVALID_ARGS, 511, "Invalid arguments")                              \
    X(VFS_IO_ERROR, 512, "I/O error")                                          \
    X(VFS_NOT_SUPPORTED, 513, "Not supported")                                 \
    X(VFS_MOUNT_BUSY, 514, "Mount point busy")                                 \
    X(VFS_NO_SUCH_FS, 515, "Filesystem not found")                             \
    /* IPC subsystem errors (600+) */                                          \
    X(IPC_NO_QUEUE, 601, "No message queue")                                   \
    X(IPC_QUEUE_FULL, 602, "Queue full")                                       \
    X(IPC_QUEUE_EMPTY, 603, "Queue empty")                                     \
    X(IPC_NO_DEST, 604, "Destination not found")                               \
    X(IPC_NO_REPLY, 605, "No reply")                                           \
    X(IPC_TIMEOUT, 606, "Timeout")                                             \
    X(IPC_INVALID_MSG, 607, "Invalid message")                                 \
    X(IPC_NO_BUFFER, 608, "No buffer")                                         \
    X(IPC_INVALID_ARGS, 609, "Invalid arguments")                              \
    /* SchedContext donation IPC errors (614-620, M13 #190) */                  \
    X(IPC_NO_SCHED_CONTEXT, 614, "Caller holds no SchedContext")               \
    X(IPC_DONATION_DEPTH, 615, "Donation depth bound exceeded")                \
    X(IPC_BUDGET_OVERRUN, 616, "Donated SchedContext budget overrun")          \
    X(IPC_DONATION_TARGET_BUSY, 617, "Donation target busy")                   \
    X(IPC_SCHED_CONTEXT_REVOKED, 618, "Donated SchedContext revoked")          \
    X(IPC_DONATION_UNWOUND, 619, "Donation chain unwound")                     \
    X(IPC_DONATION_REFUSED, 620, "Donation refused")                           \
    /* BufferPool subsystem errors (700+) */                                   \
    X(BUF_OOM, 701, "Buffer OOM")                                              \
    X(BUF_MAX_BUFFERS, 702, "Max buffers reached")                             \
    X(BUF_INVALID_HANDLE, 703, "Invalid handle")                               \
    X(BUF_NOT_OWNER, 704, "Not owner")                                         \
    X(BUF_VA_IN_USE, 705, "VA in use")                                         \
    X(BUF_VA_OUT_OF_RANGE, 706, "VA out of range")                             \
    X(BUF_NOT_MAPPED, 707, "Not mapped")                                       \
    /* Scheduler subsystem errors (800+) */                                    \
    X(SCHED_TABLE_FULL, 801, "Task table full")                                \
    X(SCHED_NOT_FOUND, 802, "Task not found")                                  \
    X(SCHED_DUPLICATE_ID, 803, "Duplicate task ID")                            \
    X(SCHED_INVALID_STATE, 804, "Invalid task state")                          \
    X(SCHED_NO_CURRENT, 805, "No current task")                                \
    X(SCHED_NO_IDLE, 806, "No idle task")                                      \
    X(SCHED_PREEMPT_DISABLED, 807, "Preemption disabled")                      \
    X(SCHED_ZOMBIE, 808, "Zombie task")                                        \
    X(SCHED_INVALID_MAGIC, 809, "Invalid TCB magic")                           \
    X(SCHED_NO_SHELL, 810, "No shell task")                                    \
    X(SCHED_INVALID_ARGS, 811, "Invalid arguments")                            \
    /* MemPool subsystem errors (900+) */                                      \
    X(MEMPOOL_OOM, 901, "MemPool OOM")                                         \
    X(MEMPOOL_TOO_LARGE, 902, "Size too large")                                \
    X(MEMPOOL_INVALID_PTR, 903, "Invalid pointer")                             \
    X(MEMPOOL_DOUBLE_FREE, 904, "Double free")                                 \
    X(MEMPOOL_UNINIT, 905, "Pool uninitialized")                               \
    X(MEMPOOL_INVALID_POOL, 906, "Invalid pool index")                         \
    X(MEMPOOL_CORRUPTED, 907, "Pool corrupted")                                 \
    /* TCB control subsystem errors (1000+, F4 #557) */                         \
    X(TCBCTL_INVALID_ARGS, 1001, "Invalid arguments")                           \
    X(TCBCTL_BAD_HANDLE, 1002, "TCB cap handle invalid or revoked")             \
    X(TCBCTL_STALE_TARGET, 1003, "TCB cap target recycled")                     \
    X(TCBCTL_DEAD, 1004, "Target is TERMINATED or REAPED")                      \
    X(TCBCTL_SELF, 1005, "Target is the calling task")                          \
    X(TCBCTL_KERNEL_TASK, 1006, "Target is not a user task")                    \
    X(TCBCTL_PROTECTED_ROLE, 1007, "Target holds a protected role")             \
    X(TCBCTL_NO_AUTHORITY, 1008, "Caller is neither creator nor supervisor")    \
    X(TCBCTL_NOT_SUSPENDED, 1009, "Target is not suspended")                    \
    X(TCBCTL_ALREADY_SUSPENDED, 1010, "Target is already suspended")            \
    X(TCBCTL_BUSY, 1011, "Target is debugger-parked or latch-armed")            \
    X(TCBCTL_UNSUPPORTED, 1012, "Field not configurable at F4")                 \
    X(TCBCTL_IDLE, 1013, "Target is the idle task")                              \
    /* VSpace mapping errors (1100+, F5 #558) */                                  \
    X(VSPACE_INVALID_ARGS, 1101, "Invalid arguments")                             \
    X(VSPACE_BAD_HANDLE, 1102, "VSpace or PageTable handle invalid or revoked")   \
    X(VSPACE_BAD_OBJECT, 1103, "Handle is not the expected carved kind")          \
    X(VSPACE_OWNERSHIP_MISMATCH, 1104, "VSpace and PageTable ownership differ")    \
    X(VSPACE_BAD_LEVEL, 1105, "Path length is zero or exceeds the walk depth")    \
    X(VSPACE_KERNEL_HALF, 1106, "Path root component names the kernel half")     \
    X(VSPACE_SLOT_OCCUPIED, 1107, "Destination entry already holds a link")       \
    X(VSPACE_ALIASED, 1108, "PageTable page already linked under a parent")       \
    X(VSPACE_NOT_TABLE, 1109, "Path component holds a leaf, not a table")        \
    X(VSPACE_UNMAPPED, 1110, "Path component absent while descending")            \
    X(VSPACE_REGISTRY_FULL, 1111, "No free VSpace mapping registry slot")        \
    X(VSPACE_ACTIVE_SPACE, 1112, "Target root is the active address space")      \
    X(VSPACE_ACTIVATED, 1113, "Target root is bound to a live task")               \
    X(VSPACE_SUBTREE_INVALID, 1114, "Carved subtree fails re-validation")          \
    X(VSPACE_TARGET_REJECTED, 1115, "Activation target is not an idle task")       \
    /* IRQ slot errors (1200+, F8 #561) */                                       \
    X(IRQ_ALREADY_WAITING, 1201, "IRQ slot already has a waiter")                 \
    /* R-MEM supervisor slot (1202, issue #575) */                               \
    X(MEMPRESSURE_SUPERVISOR_TAKEN, 1202, "Pressure supervisor slot held by a live task") \
    /* SchedContext syscall errors (1301-1320, M13 #190) */                     \
    X(SCHEDCTX_INVALID_ARGS, 1301, "Invalid SchedContext arguments")           \
    X(SCHEDCTX_BAD_HANDLE, 1302, "SchedContext handle invalid")                \
    X(SCHEDCTX_BAD_OBJECT, 1303, "Handle is not a SchedContext object")        \
    X(SCHEDCTX_ALREADY_BOUND, 1304, "SchedContext already bound")              \
    X(SCHEDCTX_NOT_BOUND, 1305, "SchedContext not bound")                      \
    X(SCHEDCTX_DONATED, 1306, "SchedContext donated/loaned")                   \
    X(SCHEDCTX_DEPTH_EXCEEDED, 1307, "Donation depth exceeded")                \
    X(SCHEDCTX_NO_CONTEXT, 1308, "No SchedContext held")                       \
    X(SCHEDCTX_TARGET_NOT_PASSIVE, 1309, "Target not passive")                 \
    X(SCHEDCTX_TARGET_NOT_AT_RECEIVE, 1310, "Target not at receive")           \
    X(SCHEDCTX_TARGET_HAS_ARMED_WAIT, 1311, "Target has armed wait")           \
    X(SCHEDCTX_NO_RESET_CONTEXT, 1312, "No reset context")                     \
    X(SCHEDCTX_TARGET_HAS_SPORADIC, 1313, "Target has sporadic server")        \
    X(SCHEDCTX_SC_UNCONFIGURED, 1314, "SchedContext unconfigured")             \
    X(SCHEDCTX_ENDPOINT_INVALID, 1315, "Fault endpoint invalid")               \
    X(SCHEDCTX_TARGET_OFFLINE, 1316, "Target offline")                         \
    X(SCHEDCTX_SC_REVOKED, 1317, "SchedContext revoked")                       \
    X(SCHEDCTX_TARGET_BUSY, 1318, "Target busy")                               \
    X(SCHEDCTX_OPERATION_FORBIDDEN, 1319, "Operation forbidden")               \
    X(SCHEDCTX_DONATION_UNWOUND, 1320, "Donation unwound")

/// @brief System-call-level error codes (aggregated from all kernel
/// subsystems).
// NOLINTNEXTLINE(performance-enum-size)
enum SyscallError : uint64_t {
#define X(name, num, msg) SYS_ERR_##name = (num),
    SYSCALL_ERROR_CODES
#undef X
    /// @brief ABI-level generic failure (issue #257 H6): names the historic
    ///        `(uint64_t)-1` so no failure path returns a raw -1. Value-kept
    ///        (all-ones) — the userspace ABI contract for "failed, no
    ///        specific code". Never renumber; never narrow before compare.
    SYS_ERR_GENERIC_FAIL = 0xFFFFFFFFFFFFFFFFULL,
};

/// @brief Return a human-readable string for a syscall error code.
template <> inline const char *error_string(SyscallError e) {
    switch (e) {
#define X(name, num, msg)                                                      \
    case SYS_ERR_##name:                                                       \
        return msg;
        SYSCALL_ERROR_CODES
#undef X
    case SYS_ERR_GENERIC_FAIL:
        return "Generic failure (no specific code)";
    }
    return "Unknown syscall error";
}

/// @brief Convert a task subsystem error to SyscallError (offset 100).
inline SyscallError from_task_error(uint64_t e) {
    return static_cast<SyscallError>(100 + e);
}
inline SyscallError from_pmm_error(uint64_t e) {
    return static_cast<SyscallError>(200 + e);
}
inline SyscallError from_vmm_error(uint64_t e) {
    return static_cast<SyscallError>(300 + e);
}
inline SyscallError from_sync_error(uint64_t e) {
    return static_cast<SyscallError>(400 + e);
}
inline SyscallError from_vfs_error(uint64_t e) {
    return static_cast<SyscallError>(500 + e);
}
inline SyscallError from_ipc_error(uint64_t e) {
    return static_cast<SyscallError>(600 + e);
}
inline SyscallError from_bufpool_error(uint64_t e) {
    return static_cast<SyscallError>(700 + e);
}
inline SyscallError from_sched_error(uint64_t e) {
    return static_cast<SyscallError>(800 + e);
}
inline SyscallError from_mempool_error(uint64_t e) {
    return static_cast<SyscallError>(900 + e);
}
/// @brief Convert a TCB control error to SyscallError (offset 1000,
///        F4 #557).  The TcbCtlError numerics are 0-based (X-macro), so
///        the face is 1000 + numeric (TCBCTL_ERR_OK -> 1000).
inline SyscallError from_tcb_control_error(uint64_t e) {
    return static_cast<SyscallError>(1000 + e);
}
/// @brief Convert a VSpace mapping error to SyscallError (offset 1100,
///        F5 #558).  The VspaceError numerics are 0-based (X-macro), so
///        the face is 1100 + numeric (VSPACE_ERR_OK -> 1100, never
///        returned — the handler maps OK to SYS_ERR_OK first).
inline SyscallError from_vspace_error(uint64_t e) {
    return static_cast<SyscallError>(1100 + e);
}
/// @brief Convert a SchedContext error to SyscallError (1300-block; 0 maps
///        to SYS_ERR_OK, e>0 to 1300+e).
inline SyscallError from_sched_context_error(uint64_t e) {
    return e == 0 ? SYS_ERR_OK : static_cast<SyscallError>(1300 + e);
}
inline SyscallError from_sched_context_error(task::SchedContextError e) {
    return from_sched_context_error(static_cast<uint64_t>(e));
}

} // namespace kernel::errors