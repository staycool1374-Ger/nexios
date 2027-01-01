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

/// @file syscall.hpp
/// @brief System call interface and dispatcher.

#include <types.hpp>

namespace kernel {

/// @brief T-1 closed-set justification for N4 (F5, issue #558; SIL 3
///        justification posted as
///        https://github.com/staycool1374-Ger/nexios/issues/558#issuecomment-7021456532,
///        feeds #80).  N4 exists because INV-MK-1 cannot be met without
///        it: proc-mgr (§8.8) and mem-mgr (§8.2) must build page-table
///        hierarchies from carved PageTable caps, and a hierarchy
///        assembled without an object-level link operation can only be
///        built by the kernel allocating tables on the caller's behalf.
///        VSPACE_MAP adds no authority beyond the two caps it consumes
///        (WRITE on the VSpace, READ on the PageTable), allocates
///        nothing, and is bounded by the arch depth (<=3 components), a
///        32-entry registry and one 8-byte store.
///
/// @brief System call numbers recognised by the kernel.
enum class SyscallNumber : uint8_t {
    YIELD = 0,
    SEND = 1,
    RECEIVE = 2,
    SEND_SYNC = 3,
    PRINT = 4,
    GET_TICKS = 5,
    EXIT = 6,
    CREATE_MAILBOX = 7,
    DESTROY_MAILBOX = 8,
    OPEN = 9,
    READ = 10,
    CLOSE = 11,
    FSTAT = 12,
    WRITE = 13,
    LSEEK = 14,
    IOCTL = 15,
    READDIR = 16,
    STAT = 17,
    DUP = 18,
    CHDIR = 19,
    EXEC = 20,
    FORK = 21,
    WAITPID = 22,
    GETPID = 23,
    KILL = 24,
    PIPE = 25,
    DUP2 = 26,
    NOTIFY = 27,
    NOTIFY_WAIT = 28,
    EVENT_SET = 29,
    EVENT_WAIT = 30,
    SIGNAL = 31,
    SIGRETURN = 32,
    ALARM = 33,
    GETTOD = 34,
    UNAME = 35,
    PAUSE = 36, ///< RETIRED (T-1 :150, F20 #572): slot returns ENOSYS; number SHALL NOT be reused.
    BUF_ALLOC = 37,
    BUF_FREE = 38,
    BUF_MAP = 39,
    BUF_UNMAP = 40,
    MKDIR = 41,
    UNLINK = 42,
    RMDIR = 43,
    BRK = 44,
    GETRLIMIT = 45,
    SETRLIMIT = 46,
    GETRANDOM = 47,
    KLOG = 48,
    REBOOT = 49,
    HALT = 50,
    CAP_GRANT = 51,
    CAP_COPY = 52,
    CAP_REVOKE = 53,
    CAP_MINT = 54,
    IOPORT_GRANT = 55, ///< x86_64 fine-grained I/O delegation (issue #3)
    CAP_RETYPE = 56,   ///< Untyped sub-range carve + child remainder (issue #1)
    IRQ_REGISTER = 57, ///< arm user-space IRQ delivery for an IrqCap (issue #2); arg1 = delivery mode: 0 = WAIT (blocking sys_irq_wait), 1 = NOTIFY (IPC notification on the task's Notify, issue #7), 2 = WAIT_ACK (mask-on-delivery for PD-owned devices, issue #47 step-b2)
    IRQ_WAIT = 58,     ///< block until the registered IRQ fires (issue #2); arg1 = timeout in ticks, 0 = infinite (issue #47 step-b2); refuses NOTIFY-armed slots (issue #7)
    IOMMU_MAP = 59,    ///< map an owned frame into the IOMMU DMA domain (issue #4)
    IOMMU_UNMAP = 60,  ///< remove an IOMMU DMA mapping (issue #4)
    MMIO_MAP = 61,     ///< map an MmioCap memory BAR into the caller's user VA window (issue #8)
    MMIO_UNMAP = 62,   ///< unmap a user MMIO mapping by VA (issue #8)
    FRAME_CREATE = 63, ///< get contiguous user frames into a FrameCap in the caller's CSpace (issue #106 Part B)
    FRAME_MAP = 64,    ///< map a FrameCap's frames into the caller's user VA window (issue #106 Part B)
    FRAME_UNMAP = 65,  ///< unmap a user frame mapping by VA (issue #106 Part B)
    DEATH_WATCH = 66,  ///< register an asynchronous death notification watch (issue #105 Part B)
    DEATH_RECV = 67,   ///< drain the next pending death record, non-blocking (issue #105 Part B)
    DEATH_UNWATCH = 68, ///< remove a death watch (issue #105 Part B)
    PAGER_REGISTER = 69, ///< designate a pager for the caller's own faults (issue #107)
    PAGER_RECV = 70,   ///< drain the next pending pager fault, non-blocking (issue #107)
    PAGER_MAP = 71,    ///< map the pager's FrameCap into the client's PML4 (issue #107)
    PAGER_ABORT = 72,  ///< pager cannot satisfy a fault: unmap + poison VA (issue #107)
    PAGER_UNREGISTER = 73, ///< remove a pager registration (issue #107)
    SEND_FAST = 74,      ///< register-passing SEND, payload in regs[] (issue #11)
    RECV_FAST = 75,      ///< register-passing RECEIVE, payload in regs[] (issue #11)
    SEND_SYNC_FAST = 76, ///< register-passing SEND_SYNC (issue #11)
    SET_AFFINITY = 77,   ///< set CPU affinity mask: arg0=pid (0=self), arg1=mask (issue #61)
    GET_AFFINITY = 78,   ///< get CPU affinity mask: arg0=pid (0=self), returns mask (issue #61)
    TIMES = 79,          ///< read a task's execution-time accounting: arg0=pid (0=self), arg1=user TaskTimes* out-param (issue #21)
    CLOCK_GETTIME = 80,  ///< POSIX clock_gettime (issue #76; handler lands there)
    NANOSLEEP = 81,      ///< POSIX nanosleep via timer wheel (issue #76)
    TIMER_CREATE = 82,   ///< POSIX timer_create (issue #76)
    TIMERFD_CREATE = 83, ///< POSIX timerfd_create (issue #76)
    ABI_VERSION = 84, ///< query NEXIOS_ABI_MAJOR<<16|MINOR (issue #70)
    TLS_SET = 85,        ///< set thread-local-storage base (issue #74)
    TASK_DEBUG_ATTACH = 86, ///< attach debugger (selector+id, returns handle; issue #225)
    TASK_DEBUG_READ_REGS = 87, ///< read target regs via handle (issue #225)
    TASK_DEBUG_WRITE_REGS = 88, ///< write target regs via handle (issue #225)
    TASK_DEBUG_READ_MEM = 89, ///< read target memory via handle (issue #225)
    TASK_DEBUG_WRITE_MEM = 90, ///< write target memory via handle (issue #225)
    WATCHDOG_CREATE = 91, ///< arm watchdog: arg0=period_ticks, arg1=pid (0=self, else needs WdogCap), arg2=cap handle (issues #41/#277)
    WATCHDOG_KICK = 92,   ///< kick watchdog: arg0=pid (0=self, else needs WdogCap), arg1=cap handle, arg2=0 reserved (issues #41/#277)
    THREAD_CREATE = 93,   ///< spawn thread sharing an address space (issue #52): arg0 = owner pid (0 = self), arg1 = entry PC, arg2 = stack bytes, arg3 = Task-cap handle with SHARE (cross-task only, 0 = self)
    THREAD_EXIT = 94,     ///< terminate the calling thread (issue #53): arg0 = exit status; self-only, thread-only, never returns
    THREAD_JOIN = 95,     ///< join/detach a thread (issue #53): arg0 = Task-cap handle naming the target (never a raw tid), arg1 = 0 join (blocks, status to arg2) | 1 detach, arg2 = user status out-pointer (join only, nullable), arg3 = reserved, must be 0
    THREAD_WRAP = 96,     ///< mint a ThreadCap for a thread (issue #53, option Y): arg0 = tid of a live child thread (or self), arg1 = Task-cap handle with SHARE (cross-task wrap only, 0 = child-or-self); returns the generation-tagged cap handle (never a raw index)
    REPLY_RECV = 97,      ///< reply to the recorded caller and wait for the next request (M3, F3/Q2, issue #556): arg0 = reply buffer, arg1 = reply type, arg2 = reply len, arg3 = next-request buffer, arg4(regs) = next_cap (reserved, 0); dest+token implicit kernel-held; returns reply code or next request type
    CAP_DELETE = 98, ///< N6 slot removal (F2, issue #555): arg0 = handle; last-ref destroys, never revokes the target (INV-DERIV-5)
    TCB_CONFIGURE = 99, ///< cap-gated TCB configure (F4 N1, issue #557): arg0 = TcbCap handle, arg1 = field mask (bit0 priority, bit1 affinity), arg2 = value_a, arg3 = value_b
    TCB_SUSPEND = 100, ///< cap-gated task stop (F4 N2, issue #557): arg0 = TcbCap handle; parks the target admin-BLOCKED
    TCB_RESUME = 101, ///< cap-gated task resume (F4 N3, issue #557): arg0 = TcbCap handle; restores the parked target
    VSPACE_MAP = 102, ///< N4 map a PageTable object into a VSpace (F5, issue #558): arg0 = VSpace handle (WRITE), arg1 = PageTable handle (READ), arg2 = packed 9-bit path, arg3 = path length
    VSPACE_FRAME_MAP = 103, ///< N10 map a FrameCap into a VSpace other than the caller's (F11 Stage C, issue #564): arg0 = VSpace handle (WRITE), arg1 = Frame handle (READ), arg2 = user VA, arg3 = flags (bit0 executable, bit1 read-only; all other bits must be 0)
    VSPACE_ACTIVATE = 104, ///< N11 bind a carved VSpace root to the TcbCap-named target (F11 Stage C, issue #564): arg0 = VSpace handle (WRITE), arg1 = TcbCap handle (READ), arg2 = flags (0), arg3 = reserved (must be 0)
    MEM_PRESSURE_WATCH = 105, ///< R-MEM supervisor registration (issue #575): arg0..3 ignored; registers the caller as pressure supervisor, idempotent, fail-closed taken code
    MEM_PRESSURE_RECV = 106, ///< R-MEM record read (issue #575): arg0 = user pointer to 32-B record; never blocks, never clears the latch
    HEALTH_STATUS = 107, ///< health metrics snapshot (issue #712)
    SC_BIND = 108,       ///< N7 bind/configure a SchedContext to a TcbCap target (M13 #190)
    SC_UNBIND = 109,     ///< N8 unbind a SchedContext from a passive TcbCap target (M13 #190)
    SC_DONATE = 110,     ///< N9 explicit-loan a SchedContext to a passive TcbCap target (M13 #190)
    UNTYPED_RETURN = 111, ///< #811 Stage B: handover-origin Untyped → gift + receipt
    MAX_SYSCALL = 112,
};

/// @brief Folds a list of FAST syscall numbers into a single bitmask
///        (issue #92).  constexpr so SYSCALL_FAST_MASK is a compile-time
///        constant derived from k_syscall_fast[] — the single source of truth.
///        __uint128_t: syscall numbers >= 64 (DEATH_*, PAGER_*, *_FAST) would
///        overflow a 64-bit shift; the widened mask covers numbers < 128.
/// @param list  Array of syscall numbers.
/// @param count Number of elements in @p list.
/// @return A bitmask with bit `n` set for each number in @p list.
constexpr __uint128_t syscall_fast_mask_from(const SyscallNumber *list,
                                             size_t count) {
    __uint128_t mask = 0;
    for (size_t i = 0; i < count; ++i) {
        mask |= ((__uint128_t)1 << static_cast<uint64_t>(list[i]));
    }
    return mask;
}

/// @brief System call handler function signature.
/// §2 binding: uint64_t return; success ≥ 0, failure (uint64_t)-errno;
/// libc predicate in syscall.h. Reachable failures return codes only.
using SyscallHandler = uint64_t (*)(uint64_t arg0, uint64_t arg1, uint64_t arg2,
                                    uint64_t arg3, uint64_t *regs);

/// @brief v0.4.0 MP-3 canary-trip latch.  Set by the syscall canary verify
///        when a segment canary mismatch is detected in test mode; the
///        syscall then returns SYS_ERR_GENERIC_FAIL so the harness survives.
struct CanaryTrip {
    uint64_t task_id;
    uint8_t segment;
    uint64_t rip;
    uint64_t count;
};

/// @brief System call handler and dispatcher.
class Syscall {
  public:
    /// @brief Initialize syscall table and MSRs (STAR, LSTAR, FMASK).
    static void init();
    /// @brief Dispatch a system call to the appropriate handler.
    /// @param number Syscall number (see SyscallNumber).
    /// @param arg0-3 Arguments passed from user space.
    /// @param regs Pointer to register save area (for context-modifying calls).
    /// @return The syscall return value.
    static uint64_t handle(uint64_t number, uint64_t arg0, uint64_t arg1,
                           uint64_t arg2, uint64_t arg3,
                           uint64_t *regs = nullptr);

    /// @brief Lean FAST-path dispatch (issue #92).  Bounds-checked table
    ///        dispatch WITHOUT the canary walk — for the audited pointer-free
    ///        FAST subset only (docs/specs/syscall-fastpath.md §3.1/§4).  The
    ///        callers of this path must never pass a number that dereferences
    ///        user memory (enforced by SYSCALL_FAST_MASK membership review).
    /// @param number Syscall number (see SyscallNumber).
    /// @param arg0-3 Arguments passed from user space.
    /// @param regs Pointer to register save area.
    /// @return The syscall return value, or SYS_ERR_GENERIC_FAIL for an
    ///         out-of-range number.
    static uint64_t handle_fast(uint64_t number, uint64_t arg0, uint64_t arg1,
                                uint64_t arg2, uint64_t arg3,
                                uint64_t *regs = nullptr);

    /// @brief Test hook: force the FULL path even for FAST members (proves
    ///        both paths agree).  Plain static bool, default true — production
    ///        parity when unarmed.
    static void set_fastpath_enabled(bool enabled) {
        s_fastpath_enabled_ = enabled;
    }

    /// @brief Audited pointer-free syscall subset (issue #92).  A member must
    ///        NEVER dereference a user pointer — the FAST path skips the
    ///        canary + (debug) SMAP/AC checks.  SEND/RECEIVE/SEND_SYNC are
    ///        intentionally excluded (they touch user buffers via checked_ptr
    ///        / safe_copy_to_user).  To reclassify, review the handler for
    ///        user-memory access and update this list AND the spec.
    static constexpr SyscallNumber k_syscall_fast[] = {
        SyscallNumber::YIELD,
        SyscallNumber::GET_TICKS,
        SyscallNumber::PRINT,
        SyscallNumber::CREATE_MAILBOX,
        SyscallNumber::DESTROY_MAILBOX,
        SyscallNumber::GETPID,
        // 36 PAUSE retired (T-1 / F20 #572): not a FAST member.
        SyscallNumber::REBOOT,
        SyscallNumber::HALT,
        SyscallNumber::ABI_VERSION, // #171 P1: pointer-free constant return;
        // zero protection value in canary verification (nothing to protect:
        // no user-memory dereference); the scheduler sample remains the
        // tamper tripwire. TLS_SET stays FULL (explicit P1 scope decision).
        SyscallNumber::SEND_FAST,
        SyscallNumber::RECV_FAST,
        SyscallNumber::SEND_SYNC_FAST,
    };

    /// @brief Bitmask of the pointer-free FAST syscall numbers (issue #92).
    ///        Derived from k_syscall_fast[] — the single source of truth.
    ///        128-bit: covers syscall numbers 0..127 (issue #11).
    static constexpr __uint128_t SYSCALL_FAST_MASK =
        syscall_fast_mask_from(k_syscall_fast,
                               sizeof(k_syscall_fast) /
                                   sizeof(k_syscall_fast[0]));

   private:
    static inline bool s_fastpath_enabled_ = true;

    static uint64_t sys_yield(uint64_t, uint64_t, uint64_t, uint64_t,
                              uint64_t *);
    static uint64_t sys_send(uint64_t, uint64_t, uint64_t, uint64_t,
                             uint64_t *);
    static uint64_t sys_receive(uint64_t, uint64_t, uint64_t, uint64_t,
                                uint64_t *);
    static uint64_t sys_send_sync(uint64_t, uint64_t, uint64_t, uint64_t,
                                  uint64_t *);
    static uint64_t sys_print(uint64_t, uint64_t, uint64_t, uint64_t,
                              uint64_t *);
    static uint64_t sys_get_ticks(uint64_t, uint64_t, uint64_t, uint64_t,
                                  uint64_t *);
    static uint64_t sys_exit(uint64_t, uint64_t, uint64_t, uint64_t,
                             uint64_t *);
    static uint64_t sys_create_mailbox(uint64_t, uint64_t, uint64_t, uint64_t,
                                       uint64_t *);
    static uint64_t sys_destroy_mailbox(uint64_t, uint64_t, uint64_t, uint64_t,
                                        uint64_t *);
    static uint64_t sys_open(uint64_t, uint64_t, uint64_t, uint64_t,
                             uint64_t *);
    static uint64_t sys_read(uint64_t, uint64_t, uint64_t, uint64_t,
                             uint64_t *);
    static uint64_t sys_close(uint64_t, uint64_t, uint64_t, uint64_t,
                              uint64_t *);
    static uint64_t sys_fstat(uint64_t, uint64_t, uint64_t, uint64_t,
                              uint64_t *);
    static uint64_t sys_write(uint64_t, uint64_t, uint64_t, uint64_t,
                              uint64_t *);
    static uint64_t sys_lseek(uint64_t, uint64_t, uint64_t, uint64_t,
                              uint64_t *);
    static uint64_t sys_ioctl(uint64_t, uint64_t, uint64_t, uint64_t,
                              uint64_t *);
    static uint64_t sys_readdir(uint64_t, uint64_t, uint64_t, uint64_t,
                                uint64_t *);
    static uint64_t sys_stat(uint64_t, uint64_t, uint64_t, uint64_t,
                             uint64_t *);
    static uint64_t sys_dup(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t *);
    static uint64_t sys_chdir(uint64_t, uint64_t, uint64_t, uint64_t,
                              uint64_t *);
    static uint64_t sys_exec(uint64_t, uint64_t, uint64_t, uint64_t,
                             uint64_t *);
    static uint64_t sys_fork(uint64_t, uint64_t, uint64_t, uint64_t,
                             uint64_t *);
    static uint64_t sys_waitpid(uint64_t, uint64_t, uint64_t, uint64_t,
                                uint64_t *);
    static uint64_t sys_getpid(uint64_t, uint64_t, uint64_t, uint64_t,
                               uint64_t *);
    static uint64_t sys_set_affinity(uint64_t, uint64_t, uint64_t, uint64_t,
                                     uint64_t *);
    static uint64_t sys_get_affinity(uint64_t, uint64_t, uint64_t, uint64_t,
                                     uint64_t *);
    static uint64_t sys_times(uint64_t, uint64_t, uint64_t, uint64_t,
                              uint64_t *);
    static uint64_t sys_kill(uint64_t, uint64_t, uint64_t, uint64_t,
                             uint64_t *);
    static uint64_t sys_pipe(uint64_t, uint64_t, uint64_t, uint64_t,
                             uint64_t *);
    static uint64_t sys_dup2(uint64_t, uint64_t, uint64_t, uint64_t,
                             uint64_t *);
    static uint64_t sys_notify(uint64_t, uint64_t, uint64_t, uint64_t,
                               uint64_t *);
    static uint64_t sys_notify_wait(uint64_t, uint64_t, uint64_t, uint64_t,
                                    uint64_t *);
    static uint64_t sys_event_set(uint64_t, uint64_t, uint64_t, uint64_t,
                                  uint64_t *);
    static uint64_t sys_event_wait(uint64_t, uint64_t, uint64_t, uint64_t,
                                   uint64_t *);
    static uint64_t sys_signal(uint64_t, uint64_t, uint64_t, uint64_t,
                               uint64_t *);
    static uint64_t sys_sigreturn(uint64_t, uint64_t, uint64_t, uint64_t,
                                  uint64_t *);
    static uint64_t sys_alarm(uint64_t, uint64_t, uint64_t, uint64_t,
                              uint64_t *);
    static uint64_t sys_gettod(uint64_t, uint64_t, uint64_t, uint64_t,
                               uint64_t *);
    static uint64_t sys_uname(uint64_t, uint64_t, uint64_t, uint64_t,
                              uint64_t *);
    static uint64_t sys_buf_alloc(uint64_t, uint64_t, uint64_t, uint64_t,
                                  uint64_t *);
    static uint64_t sys_buf_free(uint64_t, uint64_t, uint64_t, uint64_t,
                                 uint64_t *);
    static uint64_t sys_buf_map(uint64_t, uint64_t, uint64_t, uint64_t,
                                uint64_t *);
    static uint64_t sys_buf_unmap(uint64_t, uint64_t, uint64_t, uint64_t,
                                  uint64_t *);
    static uint64_t sys_mkdir(uint64_t, uint64_t, uint64_t, uint64_t,
                              uint64_t *);
    static uint64_t sys_unlink(uint64_t, uint64_t, uint64_t, uint64_t,
                               uint64_t *);
    static uint64_t sys_rmdir(uint64_t, uint64_t, uint64_t, uint64_t,
                              uint64_t *);
    static uint64_t sys_brk(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t *);
    static uint64_t sys_getrlimit(uint64_t, uint64_t, uint64_t, uint64_t,
                                  uint64_t *);
    static uint64_t sys_setrlimit(uint64_t, uint64_t, uint64_t, uint64_t,
                                  uint64_t *);
    static uint64_t sys_getrandom(uint64_t, uint64_t, uint64_t, uint64_t,
                                  uint64_t *);
    static uint64_t sys_klog(uint64_t, uint64_t, uint64_t, uint64_t,
                             uint64_t *);
    static uint64_t sys_reboot(uint64_t, uint64_t, uint64_t, uint64_t,
                               uint64_t *);
    static uint64_t sys_halt(uint64_t, uint64_t, uint64_t, uint64_t,
                             uint64_t *);
    static uint64_t sys_cap_grant(uint64_t, uint64_t, uint64_t, uint64_t,
                                  uint64_t *);
    static uint64_t sys_cap_copy(uint64_t, uint64_t, uint64_t, uint64_t,
                                 uint64_t *);
    static uint64_t sys_cap_revoke(uint64_t, uint64_t, uint64_t, uint64_t,
                                   uint64_t *);
    static uint64_t sys_cap_delete(uint64_t, uint64_t, uint64_t, uint64_t,
                                   uint64_t *);
    static uint64_t sys_cap_mint(uint64_t, uint64_t, uint64_t, uint64_t,
                                 uint64_t *);
    static uint64_t sys_ioport_grant(uint64_t, uint64_t, uint64_t, uint64_t,
                                     uint64_t *);
    static uint64_t sys_cap_retype(uint64_t, uint64_t, uint64_t, uint64_t,
                                   uint64_t *);
    static uint64_t sys_irq_register(uint64_t, uint64_t, uint64_t, uint64_t,
                                     uint64_t *);
    static uint64_t sys_irq_wait(uint64_t, uint64_t, uint64_t, uint64_t,
                                 uint64_t *);
    static uint64_t sys_iommu_map(uint64_t, uint64_t, uint64_t, uint64_t,
                                  uint64_t *);
    static uint64_t sys_iommu_unmap(uint64_t, uint64_t, uint64_t, uint64_t,
                                    uint64_t *);
    static uint64_t sys_mmio_map(uint64_t, uint64_t, uint64_t, uint64_t,
                                 uint64_t *);
    static uint64_t sys_mmio_unmap(uint64_t, uint64_t, uint64_t, uint64_t,
                                   uint64_t *);
    static uint64_t sys_frame_create(uint64_t, uint64_t, uint64_t, uint64_t,
                                     uint64_t *);
    static uint64_t sys_frame_map(uint64_t, uint64_t, uint64_t, uint64_t,
                                  uint64_t *);
    static uint64_t sys_frame_unmap(uint64_t, uint64_t, uint64_t, uint64_t,
                                     uint64_t *);
    static uint64_t sys_death_watch(uint64_t, uint64_t, uint64_t, uint64_t,
                                     uint64_t *);
    static uint64_t sys_death_recv(uint64_t, uint64_t, uint64_t, uint64_t,
                                    uint64_t *);
    static uint64_t sys_death_unwatch(uint64_t, uint64_t, uint64_t, uint64_t,
                                       uint64_t *);
    static uint64_t sys_pager_register(uint64_t, uint64_t, uint64_t, uint64_t,
                                        uint64_t *);
    static uint64_t sys_pager_recv(uint64_t, uint64_t, uint64_t, uint64_t,
                                    uint64_t *);
    static uint64_t sys_pager_map(uint64_t, uint64_t, uint64_t, uint64_t,
                                  uint64_t *);
    static uint64_t sys_pager_abort(uint64_t, uint64_t, uint64_t, uint64_t,
                                     uint64_t *);
    static uint64_t sys_pager_unregister(uint64_t, uint64_t, uint64_t, uint64_t,
                                         uint64_t *);
    static uint64_t sys_send_fast(uint64_t, uint64_t, uint64_t, uint64_t,
                                  uint64_t *);
    static uint64_t sys_recv_fast(uint64_t, uint64_t, uint64_t, uint64_t,
                                  uint64_t *);
    static uint64_t sys_send_sync_fast(uint64_t, uint64_t, uint64_t, uint64_t,
                                      uint64_t *);
    static uint64_t sys_abi_version(uint64_t, uint64_t, uint64_t, uint64_t,
                                    uint64_t *);
    static uint64_t sys_tls_set(uint64_t, uint64_t, uint64_t, uint64_t,
                                uint64_t *);
    /// @brief Debugger attach/control multiplex (issues #225/#226, slots
    ///        86–90 debug-only). Selectors: 0 = detach toggle by handle
    ///        (fault stops terminate, clean/breakpoint/step stops resume);
    ///        1 = launcher-claim mint by child pid; 2 = poll one stop event
    ///        into the caller buffer (EAGAIN when empty); 3/4 = insert/clear
    ///        breakpoint at VA; 5 = single-step the parked target;
    ///        6 = continue (step-over + re-arm on breakpoint stops).
    static uint64_t sys_task_debug_attach(uint64_t, uint64_t, uint64_t,
                                          uint64_t, uint64_t *);
    static uint64_t sys_task_debug_read_regs(uint64_t, uint64_t, uint64_t,
                                             uint64_t, uint64_t *);
    static uint64_t sys_task_debug_write_regs(uint64_t, uint64_t, uint64_t,
                                              uint64_t, uint64_t *);
    static uint64_t sys_task_debug_read_mem(uint64_t, uint64_t, uint64_t,
                                            uint64_t, uint64_t *);
    static uint64_t sys_task_debug_write_mem(uint64_t, uint64_t, uint64_t,
                                             uint64_t, uint64_t *);
    static uint64_t sys_watchdog_create(uint64_t, uint64_t, uint64_t, uint64_t,
                                        uint64_t *);
    static uint64_t sys_watchdog_kick(uint64_t, uint64_t, uint64_t, uint64_t,
                                      uint64_t *);
    static uint64_t sys_thread_create(uint64_t, uint64_t, uint64_t, uint64_t,
                                      uint64_t *);
    static uint64_t sys_thread_exit(uint64_t, uint64_t, uint64_t, uint64_t,
                                    uint64_t *);
    static uint64_t sys_thread_join(uint64_t, uint64_t, uint64_t, uint64_t,
                                    uint64_t *);
    static uint64_t sys_thread_wrap(uint64_t, uint64_t, uint64_t, uint64_t,
                                    uint64_t *);
    /// @brief REPLY_RECV handler (M3, F3/Q2, issue #556).  Five-arg form:
    ///        arg4 arrives via regs (x86 regs[5] / aa64 x4 / rv64 a4) —
    ///        see sys_send_sync_fast precedent for the arg4 plumbing.
    static uint64_t sys_reply_recv(uint64_t, uint64_t, uint64_t, uint64_t,
                                   uint64_t *);
    /// @brief F4 TCB control handlers (issue #557).  Four-arg form only:
    ///        CONFIGURE(handle, field_mask, value_a, value_b),
    ///        SUSPEND(handle), RESUME(handle).  Every return is a typed
    ///        code (TCBCTL_* via the 1000-block); no raw -1.  The
    ///        authority gate (tcb_control_resolve + authorize) runs
    ///        before the mechanism; N1 calls set_priority /
    ///        set_affinity_err OUTSIDE the scheduler lock (each takes it
    ///        itself).  F2's frozen face applied to an existing number is
    ///        NOT reused here — these are NEW numbers with a NEW contract.
    static uint64_t sys_tcb_configure(uint64_t, uint64_t, uint64_t, uint64_t,
                                      uint64_t *);
    static uint64_t sys_tcb_suspend(uint64_t, uint64_t, uint64_t, uint64_t,
                                    uint64_t *);
    static uint64_t sys_tcb_resume(uint64_t, uint64_t, uint64_t, uint64_t,
                                   uint64_t *);
    /// @brief F5 VSpace map (issue #558).  Four-arg form only:
    ///        MAP(vspace_handle, table_handle, packed_path, path_len).
    ///        Every return is SYS_ERR_OK or a VSPACE_* code via the
    ///        1100-block; no raw -1.  The authority gate (WRITE on the
    ///        VSpace, READ on the PageTable, tag/kind re-check, is_user
    ///        match) runs before the VSpaceMap::link mechanism.
    static uint64_t sys_vspace_map(uint64_t, uint64_t, uint64_t, uint64_t,
                                   uint64_t *);
    /// @brief F11 Stage C VSPACE_FRAME_MAP (issue #564): map a FrameCap
    ///        into a VSpace other than the caller's at an explicit VA.
    ///        Every return is SYS_ERR_OK or a typed VSPACE_* code via the
    ///        1100-block; no raw -1.  FULL path (touches user VAs) —
    ///        k_syscall_fast is untouched.
    static uint64_t sys_vspace_frame_map(uint64_t, uint64_t, uint64_t,
                                         uint64_t, uint64_t *);
    /// @brief F11 Stage C VSPACE_ACTIVATE (issue #564): bind a carved
    ///        VSpace root to the TcbCap-named unpublished target.
    ///        Unpublished-target-only (never a live task); side-effect
    ///        free refusals.  FULL path — k_syscall_fast is untouched.
    static uint64_t sys_vspace_activate(uint64_t, uint64_t, uint64_t,
                                        uint64_t, uint64_t *);
    /// @brief R-MEM supervisor registration (issue #575): idempotent
    ///        self-registration; FULL path — k_syscall_fast is untouched.
    static uint64_t sys_mem_pressure_watch(uint64_t, uint64_t, uint64_t,
                                           uint64_t, uint64_t *);
    /// @brief R-MEM record read (issue #575): copies the 32-B record via
    ///        safe_copy_to_user; never blocks, never clears. FULL path.
    static uint64_t sys_mem_pressure_recv(uint64_t, uint64_t, uint64_t,
                                          uint64_t, uint64_t *);
    /// @brief Health metrics snapshot (issue #712): arg0 = caller buffer,
    ///        arg1 = sizeof(HealthMetrics), arg2/arg3 = 0; EACCES for user
    ///        tasks; FULL path (touches a caller buffer).
    static uint64_t sys_health_status(uint64_t, uint64_t, uint64_t,
                                      uint64_t, uint64_t *);
    /// @brief M13 (#190) N7-N9 SchedContext syscalls.
    static uint64_t sys_sc_bind(uint64_t, uint64_t, uint64_t, uint64_t,
                                uint64_t *);
    static uint64_t sys_sc_unbind(uint64_t, uint64_t, uint64_t, uint64_t,
                                  uint64_t *);
    static uint64_t sys_sc_donate(uint64_t, uint64_t, uint64_t, uint64_t,
                                  uint64_t *);
    static uint64_t sys_untyped_return(uint64_t, uint64_t, uint64_t,
                                       uint64_t, uint64_t *); // #811 Stage B
    static uint64_t sys_clock_gettime(uint64_t, uint64_t, uint64_t, uint64_t,
                                      uint64_t *);
    static uint64_t sys_nanosleep(uint64_t, uint64_t, uint64_t, uint64_t,
                                  uint64_t *);
    static uint64_t sys_timer_create(uint64_t, uint64_t, uint64_t, uint64_t,
                                     uint64_t *);
    static uint64_t sys_timerfd_create(uint64_t, uint64_t, uint64_t, uint64_t,
                                       uint64_t *);
    static uint64_t sys_unimplemented(uint64_t, uint64_t, uint64_t, uint64_t,
                                      uint64_t *);

    static constexpr SyscallHandler
        syscall_table_[static_cast<size_t>(SyscallNumber::MAX_SYSCALL)] = {
            &Syscall::sys_yield,
            &Syscall::sys_send,
            &Syscall::sys_receive,
            &Syscall::sys_send_sync,
            &Syscall::sys_print,
            &Syscall::sys_get_ticks,
            &Syscall::sys_exit,
            &Syscall::sys_create_mailbox,
            &Syscall::sys_destroy_mailbox,
            &Syscall::sys_open,
            &Syscall::sys_read,
            &Syscall::sys_close,
            &Syscall::sys_fstat,
            &Syscall::sys_write,
            &Syscall::sys_lseek,
            &Syscall::sys_ioctl,
            &Syscall::sys_readdir,
            &Syscall::sys_stat,
            &Syscall::sys_dup,
            &Syscall::sys_chdir,
            &Syscall::sys_exec,
            &Syscall::sys_fork,
            &Syscall::sys_waitpid,
            &Syscall::sys_getpid,
            &Syscall::sys_kill,
            &Syscall::sys_pipe,
            &Syscall::sys_dup2,
            &Syscall::sys_notify,
            &Syscall::sys_notify_wait,
            &Syscall::sys_event_set,
            &Syscall::sys_event_wait,
            &Syscall::sys_signal,
            &Syscall::sys_sigreturn,
            &Syscall::sys_alarm,
            &Syscall::sys_gettod,
            &Syscall::sys_uname,
            &Syscall::sys_unimplemented, // 36 PAUSE RETIRED (F20 #572, ENOSYS)
            &Syscall::sys_buf_alloc,
            &Syscall::sys_buf_free,
            &Syscall::sys_buf_map,
            &Syscall::sys_buf_unmap,
            &Syscall::sys_mkdir,
            &Syscall::sys_unlink,
            &Syscall::sys_rmdir,
            &Syscall::sys_brk,
            &Syscall::sys_getrlimit,
            &Syscall::sys_setrlimit,
            &Syscall::sys_getrandom,
            &Syscall::sys_klog,
            &Syscall::sys_reboot,
            &Syscall::sys_halt,
            &Syscall::sys_cap_grant,
            &Syscall::sys_cap_copy,
            &Syscall::sys_cap_revoke,
            &Syscall::sys_cap_mint,
            &Syscall::sys_ioport_grant,
            &Syscall::sys_cap_retype,
            &Syscall::sys_irq_register,
            &Syscall::sys_irq_wait,
            &Syscall::sys_iommu_map,
            &Syscall::sys_iommu_unmap,
            &Syscall::sys_mmio_map,
            &Syscall::sys_mmio_unmap,
            &Syscall::sys_frame_create,
            &Syscall::sys_frame_map,
            &Syscall::sys_frame_unmap,
            &Syscall::sys_death_watch,
            &Syscall::sys_death_recv,
            &Syscall::sys_death_unwatch,
            &Syscall::sys_pager_register,
            &Syscall::sys_pager_recv,
            &Syscall::sys_pager_map,
            &Syscall::sys_pager_abort,
            &Syscall::sys_pager_unregister,
            &Syscall::sys_send_fast,
            &Syscall::sys_recv_fast,
            &Syscall::sys_send_sync_fast,
            &Syscall::sys_set_affinity,
            &Syscall::sys_get_affinity,
            &Syscall::sys_times,
            &Syscall::sys_clock_gettime, // 80 CLOCK_GETTIME (issue #76)
            &Syscall::sys_nanosleep,     // 81 NANOSLEEP (issue #76)
            &Syscall::sys_timer_create,  // 82 TIMER_CREATE (issue #76)
            &Syscall::sys_timerfd_create, // 83 TIMERFD_CREATE (issue #76)
            &Syscall::sys_abi_version,   // 84 ABI_VERSION (issue #70)
            &Syscall::sys_tls_set,       // 85 TLS_SET (issue #74)
#if defined(CONFIG_DEBUG)
            &Syscall::sys_task_debug_attach,    // 86 (issue #225)
            &Syscall::sys_task_debug_read_regs, // 87 (issue #225)
            &Syscall::sys_task_debug_write_regs, // 88 (issue #225)
            &Syscall::sys_task_debug_read_mem,  // 89 (issue #225)
            &Syscall::sys_task_debug_write_mem, // 90 (issue #225)
#else
            // Release carve-out (spec docs/specs/debugd.md §10/N4): same
            // numbers, no behavior contract — ENOSYS via sys_unimplemented.
            &Syscall::sys_unimplemented, // 86
            &Syscall::sys_unimplemented, // 87
            &Syscall::sys_unimplemented, // 88
            &Syscall::sys_unimplemented, // 89
            &Syscall::sys_unimplemented, // 90
#endif
            &Syscall::sys_watchdog_create, // 91 WATCHDOG_CREATE (issue #41)
            &Syscall::sys_watchdog_kick,   // 92 WATCHDOG_KICK (issue #41)
            &Syscall::sys_thread_create,   // 93 THREAD_CREATE (issue #52)
            &Syscall::sys_thread_exit,     // 94 THREAD_EXIT (issue #53)
            &Syscall::sys_thread_join,     // 95 THREAD_JOIN (issue #53)
            &Syscall::sys_thread_wrap,     // 96 THREAD_WRAP (issue #53, Y)
            &Syscall::sys_reply_recv,      // 97 REPLY_RECV (M3, F3/Q2 #556)
            &Syscall::sys_cap_delete,     // 98 CAP_DELETE (M11, F2 #555)
            &Syscall::sys_tcb_configure,  // 99 TCB_CONFIGURE (F4 N1 #557)
            &Syscall::sys_tcb_suspend,    // 100 TCB_SUSPEND (F4 N2 #557)
            &Syscall::sys_tcb_resume,     // 101 TCB_RESUME (F4 N3 #557)
            &Syscall::sys_vspace_map,      // 102 VSPACE_MAP (M11, F5 #558)
            &Syscall::sys_vspace_frame_map, // 103 VSPACE_FRAME_MAP (N10, F11 Stage C #564)
            &Syscall::sys_vspace_activate, // 104 VSPACE_ACTIVATE (N11, F11 Stage C #564)
            &Syscall::sys_mem_pressure_watch, // 105 MEM_PRESSURE_WATCH (R-MEM #575)
            &Syscall::sys_mem_pressure_recv, // 106 MEM_PRESSURE_RECV (R-MEM #575)
            &Syscall::sys_health_status, // 107 HEALTH_STATUS (issue #712)
            &Syscall::sys_sc_bind,       // 108 SC_BIND (M13 #190)
            &Syscall::sys_sc_unbind,     // 109 SC_UNBIND (M13 #190)
            &Syscall::sys_sc_donate,     // 110 SC_DONATE (M13 #190)
            &Syscall::sys_untyped_return, // 111 UNTYPED_RETURN (#811 Stage B)
    };
    static_assert(syscall_table_[105] == &Syscall::sys_mem_pressure_watch,
                  "slot 105 must serve MEM_PRESSURE_WATCH (issue #575)");
    static_assert(syscall_table_[106] == &Syscall::sys_mem_pressure_recv,
                  "slot 106 must serve MEM_PRESSURE_RECV (issue #575)");
    static_assert(syscall_table_[107] == &Syscall::sys_health_status,
                  "slot 107 must serve HEALTH_STATUS (issue #712)");
    static_assert(syscall_table_[108] == &Syscall::sys_sc_bind,
                  "slot 108 must serve SC_BIND (M13 #190)");
    static_assert(syscall_table_[109] == &Syscall::sys_sc_unbind,
                  "slot 109 must serve SC_UNBIND (M13 #190)");
    static_assert(syscall_table_[110] == &Syscall::sys_sc_donate,
                  "slot 110 must serve SC_DONATE (M13 #190)");
    static_assert(syscall_table_[63] == &Syscall::sys_frame_create,
                  "slot 63 FRAME_CREATE retires to sys_unimplemented at C1 (#811)");
    static_assert(syscall_table_[111] == &Syscall::sys_untyped_return,
                  "slot 111 must serve UNTYPED_RETURN (#811 Stage B)");
};

} // namespace kernel
