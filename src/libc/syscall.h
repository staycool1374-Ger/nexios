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

#pragma once

#ifndef __LIBK_SYSCALL_H
#define __LIBK_SYSCALL_H

#include <sys/types.h>
#include <sys/utsname.h>
#include <time.h>

struct rlimit {
    unsigned long rlim_cur;
    unsigned long rlim_max;
};

#define SYS_YIELD       0
#define SYS_SEND        1
#define SYS_RECEIVE     2
#define SYS_SEND_SYNC   3
#define SYS_PRINT       4
#define SYS_GET_TICKS   5
#define SYS_EXIT        6
#define SYS_CREATE_MAILBOX 7
#define SYS_DESTROY_MAILBOX 8
#define SYS_OPEN        9
#define SYS_READ        10
#define SYS_CLOSE       11
#define SYS_FSTAT       12
#define SYS_WRITE       13
#define SYS_LSEEK       14
#define SYS_IOCTL       15
#define SYS_READDIR     16
#define SYS_STAT        17
#define SYS_DUP         18
#define SYS_CHDIR       19
#define SYS_EXEC        20
#define SYS_FORK        21
#define SYS_WAITPID     22
#define SYS_GETPID      23
#define SYS_KILL        24
#define SYS_PIPE        25
#define SYS_DUP2        26
#define SYS_NOTIFY      27
#define SYS_NOTIFY_WAIT 28
#define SYS_EVENT_SET   29
#define SYS_EVENT_WAIT  30
#define SYS_SIGNAL      31
#define SYS_SIGRETURN   32
#define SYS_ALARM       33
#define SYS_GETTOD      34
#define SYS_UNAME       35
#define SYS_BUF_ALLOC   37
#define SYS_BUF_FREE    38
#define SYS_BUF_MAP     39
#define SYS_BUF_UNMAP   40
#define SYS_MKDIR       41
#define SYS_UNLINK      42
#define SYS_RMDIR       43
#define SYS_BRK         44
#define SYS_GETRLIMIT   45
#define SYS_SETRLIMIT   46
#define SYS_GETRANDOM   47
#define SYS_KLOG        48
#define SYS_CAP_GRANT   51
#define SYS_CAP_COPY    52
#define SYS_CAP_REVOKE  53
#define SYS_CAP_MINT    54
#define SYS_IOPORT_GRANT 55
#define SYS_CAP_RETYPE  56
#define SYS_IRQ_REGISTER 57
#define SYS_IRQ_WAIT    58
#define SYS_IOMMU_MAP   59
#define SYS_IOMMU_UNMAP 60
#define SYS_MMIO_MAP    61
#define SYS_MMIO_UNMAP  62
#define SYS_FRAME_CREATE 63
#define SYS_FRAME_MAP   64
#define SYS_FRAME_UNMAP 65
#define SYS_DEATH_WATCH 66
#define SYS_DEATH_RECV  67
#define SYS_DEATH_UNWATCH 68
#define SYS_PAGER_REGISTER 69
#define SYS_PAGER_RECV  70
#define SYS_PAGER_MAP   71
#define SYS_PAGER_ABORT 72
#define SYS_PAGER_UNREGISTER 73

static inline long __syscall5(long num, long a0, long a1, long a2, long a3) {
    long ret;
    // ABI contract (single source of truth, §2 binding):
    //   x86_64: number in rax, args in rbx/rcx/rdx/rsi (int $0x80)
    //   aarch64: number in x8, args in x0-x3 (NexIOS: x8=num, x0-x3=args)
    //   riscv64: number in a7, args in a0-a3 (ecall)
    // The arch syscall entry stubs must match these register choices.
    // §2 ERROR (binding): uint64_t ret; (long)ret < 0 &&
    // (unsigned long)ret > -4096UL ⇒ errno = -(long)ret, return -1;
    // -4095 maps to errno, -4097 is valid success; no handler returns
    // a kernel pointer; reachable errnos per CODING_STYLE §5 (never
    // ENSURE). FAST rsi/rdi/r8-r11 layout (ipc-fastpath §3.2) is a
    // separate path and out of scope here.
#if defined(__x86_64__)
    asm volatile(
        "int $0x80"
        : "=a"(ret)
        : "a"(num), "b"(a0), "c"(a1), "d"(a2), "S"(a3)
        : "memory", "cc"
    );
#elif defined(__aarch64__)
    register long x8 asm("x8") = num;
    register long x0 asm("x0") = a0;
    register long x1 asm("x1") = a1;
    register long x2 asm("x2") = a2;
    register long x3 asm("x3") = a3;
    register long x4 asm("x4") = 0;
    asm volatile(
        "svc #0"
        : "+r"(x0)
        : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4)
        : "memory"
    );
    ret = x0;
#elif defined(__riscv) && __riscv_xlen == 64
    register long a7 asm("a7") = num;
    register long a0_reg asm("a0") = a0;
    register long a1_reg asm("a1") = a1;
    register long a2_reg asm("a2") = a2;
    register long a3_reg asm("a3") = a3;
    asm volatile(
        "ecall"
        : "+r"(a0_reg)
        : "r"(a7), "r"(a1_reg), "r"(a2_reg), "r"(a3_reg)
        : "memory"
    );
    ret = a0_reg;
#else
#  error "Unsupported architecture for __syscall5"
#endif
    return ret;
}

// Issue #317 (option b): 5th syscall argument rides a dedicated free register
// — x86_64 rdi (regs[5]); aarch64 x4 (regs[4]); riscv64 a4 (regs[13]).  The
// kernel handler reads it from the trap frame (no entry-stub change).  Used by
// ipc_send_sync to thread a real reply buffer address.
static inline long __syscall5r(long num, long a0, long a1, long a2, long a3,
                               long a4) {
    long ret;
#if defined(__x86_64__)
    asm volatile(
        "int $0x80"
        : "=a"(ret)
        : "a"(num), "b"(a0), "c"(a1), "d"(a2), "S"(a3), "D"(a4)
        : "memory", "cc"
    );
#elif defined(__aarch64__)
    register long x8 asm("x8") = num;
    register long x0 asm("x0") = a0;
    register long x1 asm("x1") = a1;
    register long x2 asm("x2") = a2;
    register long x3 asm("x3") = a3;
    register long x4 asm("x4") = a4;
    asm volatile(
        "svc #0"
        : "+r"(x0)
        : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4)
        : "memory"
    );
    ret = x0;
#elif defined(__riscv) && __riscv_xlen == 64
    register long a7 asm("a7") = num;
    register long a0_reg asm("a0") = a0;
    register long a1_reg asm("a1") = a1;
    register long a2_reg asm("a2") = a2;
    register long a3_reg asm("a3") = a3;
    register long a4_reg asm("a4") = a4;
    asm volatile(
        "ecall"
        : "+r"(a0_reg)
        : "r"(a7), "r"(a1_reg), "r"(a2_reg), "r"(a3_reg), "r"(a4_reg)
        : "memory"
    );
    ret = a0_reg;
#else
#  error "Unsupported architecture for __syscall5r"
#endif
    return ret;
}

static inline long sys_alarm(unsigned int seconds) {
    return __syscall5(SYS_ALARM, seconds, 0, 0, 0);
}

static inline long sys_alarm_us(unsigned int seconds, unsigned int microseconds) {
    return __syscall5(SYS_ALARM, seconds, microseconds, 0, 0);
}

static inline long sys_gettod(struct timeval* tv) {
    return __syscall5(SYS_GETTOD, (long)tv, 0, 0, 0);
}

static inline long sys_uname(struct utsname* buf) {
    return __syscall5(SYS_UNAME, (long)buf, 0, 0, 0);
}

static inline long sys_kill(pid_t pid, int sig) {
    return __syscall5(SYS_KILL, pid, sig, 0, 0);
}

static inline long sys_signal(int signum, void (*handler)(int)) {
    return __syscall5(SYS_SIGNAL, signum, (long)handler, 0, 0);
}

static inline long sys_sigreturn(void) {
    return __syscall5(SYS_SIGRETURN, 0, 0, 0, 0);
}

#define SYS_REBOOT      49
#define SYS_HALT        50

static inline long sys_yield(void) {
    return __syscall5(SYS_YIELD, 0, 0, 0, 0);
}

static inline long sys_reboot(void) {
    return __syscall5(SYS_REBOOT, 0, 0, 0, 0);
}

static inline long sys_halt(void) {
    return __syscall5(SYS_HALT, 0, 0, 0, 0);
}

static inline void* sys_brk(void* addr) {
    long ret = __syscall5(SYS_BRK, (long)addr, 0, 0, 0);
    return (void*)ret;
}

static inline long sys_getrlimit(int resource, struct rlimit* rlp) {
    return __syscall5(SYS_GETRLIMIT, resource, (long)rlp, 0, 0);
}

static inline long sys_setrlimit(int resource, const struct rlimit* rlp) {
    return __syscall5(SYS_SETRLIMIT, resource, (long)rlp, 0, 0);
}

static inline long sys_getrandom(void* buf, unsigned long len, unsigned int flags) {
    return __syscall5(SYS_GETRANDOM, (long)buf, (long)len, (long)flags, 0);
}

// Issue #11 — in-register IPC fastpath (docs/specs/ipc-fastpath.md §3.2).
// x86_64 only: payload words ride rsi/rdi/r8/r9/r10/r11 (rbp excluded for
// frame-pointer safety; rcx/rdx carry type/data_size in the live ABI).
// Register budget CONFIG_IPC_FAST_PAYLOAD_BYTES = 48 bytes (6 words).
#define SYS_SEND_FAST       74
#define SYS_RECV_FAST       75
#define SYS_SEND_SYNC_FAST  76
// Issue #61 — CPU affinity ABI (matches kernel SyscallNumber).
#define SYS_SET_AFFINITY    77
#define SYS_GET_AFFINITY    78
#define SYS_TIMES           79
#define SYS_CLOCK_GETTIME   80
#define SYS_NANOSLEEP       81
#define SYS_TIMER_CREATE    82
#define SYS_TIMERFD_CREATE  83
#define SYS_ABI_VERSION     84
#define SYS_TLS_SET         85

// Issue #41 — per-task software watchdog ABI (matches kernel SyscallNumber).
#define SYS_WATCHDOG_CREATE 91
#define SYS_WATCHDOG_KICK   92

// Issue #52 — shared-address-space thread spawn (matches kernel
// SyscallNumber). arg0 = owner pid (0 = self, capless), arg1 = entry PC,
// arg2 = stack bytes, arg3 = Task-cap handle with SHARE (cross-task only).
#define SYS_THREAD_CREATE   93

// Issue #53 — thread exit/join/wrap (matches kernel SyscallNumber).
// EXIT: arg0 = exit status (self-only, thread-only, never returns).
// JOIN: arg0 = ThreadCap handle (never a raw tid), arg1 = 0 join | 1
// detach, arg2 = user status out-pointer (join only, nullable), arg3 = 0.
// WRAP: arg0 = tid (live child or self), arg1 = SHARE token (cross-task
// only); returns the generation-tagged ThreadCap handle.
#define SYS_THREAD_EXIT     94
#define SYS_THREAD_JOIN     95
#define SYS_THREAD_WRAP     96
#define SYS_REPLY_RECV      97
#define SYS_CAP_DELETE      98

// Issue #557 — F4 TCB control (matches kernel SyscallNumber).
// CONFIGURE: arg0 = TcbCap handle, arg1 = field mask (bit0 priority,
// bit1 affinity; bit2 schedctx / bit3 fault endpoint UNSUPPORTED at
// F4), arg2 = value_a (priority), arg3 = value_b (affinity mask).
// SUSPEND/RESUME: arg0 = TcbCap handle (arg1..3 reserved, must be 0).
#define SYS_TCB_CONFIGURE   99
#define SYS_TCB_SUSPEND     100
#define SYS_TCB_RESUME      101
#define SYS_VSPACE_MAP      102
#define SYS_VSPACE_FRAME_MAP 103
#define SYS_VSPACE_ACTIVATE 104
#define SYS_MEM_PRESSURE_WATCH 105
#define SYS_MEM_PRESSURE_RECV 106
// Issue #712 — health test hook: arg0 = HealthMetrics buffer, arg1 =
// sizeof(HealthMetrics), arg2/arg3 = 0; kernel tasks only (EACCES).
#define SYS_HEALTH_STATUS 107
// M13 issue #190 — SchedContext syscalls (N7-N9).
#define SYS_SC_BIND         108
#define SYS_SC_UNBIND       109
#define SYS_SC_DONATE       110

static inline long sys_watchdog_create(unsigned long period_ticks) {
    return __syscall5(SYS_WATCHDOG_CREATE, (long)period_ticks, 0, 0, 0);
}

static inline long sys_watchdog_kick(void) {
    return __syscall5(SYS_WATCHDOG_KICK, 0, 0, 0, 0);
}

static inline long sys_thread_create(unsigned long owner_pid,
                                       unsigned long entry,
                                       unsigned long stack_bytes,
                                       unsigned long cap_handle,
                                       unsigned long birth_ctx) {
    return __syscall5r(SYS_THREAD_CREATE, (long)owner_pid, (long)entry,
                       (long)stack_bytes, (long)cap_handle, (long)birth_ctx);
}

static inline long sys_thread_exit(unsigned long status) {
    return __syscall5(SYS_THREAD_EXIT, (long)status, 0, 0, 0);
}

static inline long sys_thread_join(unsigned long cap_handle,
                                    unsigned long op,
                                    unsigned long status_ptr) {
    return __syscall5(SYS_THREAD_JOIN, (long)cap_handle, (long)op,
                      (long)status_ptr, 0);
}

static inline long sys_thread_wrap(unsigned long tid,
                                    unsigned long share_token) {
    return __syscall5(SYS_THREAD_WRAP, (long)tid, (long)share_token, 0, 0);
}

// M3 (F3/Q2, issue #556): reply to the recorded caller and wait for the
// next request.  arg4 (next_cap) rides the 5th register, reserved 0.
static inline long sys_reply_recv(unsigned long reply_buf,
                                  unsigned long reply_type,
                                  unsigned long reply_len,
                                  unsigned long next_buf) {
    return __syscall5r(SYS_REPLY_RECV, (long)reply_buf, (long)reply_type,
                       (long)reply_len, (long)next_buf, 0);
}

// Issue #557 — F4 TCB control (matches kernel SyscallNumber 99–101).
static inline long sys_tcb_configure(unsigned long cap_handle,
                                     unsigned long field_mask,
                                     unsigned long value_a,
                                     unsigned long value_b) {
    return __syscall5(SYS_TCB_CONFIGURE, (long)cap_handle, (long)field_mask,
                      (long)value_a, (long)value_b);
}

static inline long sys_tcb_suspend(unsigned long cap_handle) {
    return __syscall5(SYS_TCB_SUSPEND, (long)cap_handle, 0, 0, 0);
}

static inline long sys_tcb_resume(unsigned long cap_handle) {
    return __syscall5(SYS_TCB_RESUME, (long)cap_handle, 0, 0, 0);
}

// Issue #558 — F5 VSPACE_MAP (matches kernel SyscallNumber 102).
// MAP: arg0 = VSpace handle (WRITE), arg1 = PageTable handle (READ),
// arg2 = packed 9-bit path (component k at bits [9k..9k+8], root
// first), arg3 = path length (components consumed).
static inline long sys_vspace_map(unsigned long vspace_handle,
                                  unsigned long table_handle,
                                  unsigned long path,
                                  unsigned long path_len) {
    return __syscall5(SYS_VSPACE_MAP, (long)vspace_handle,
                      (long)table_handle, (long)path, (long)path_len);
}

// Issue #564 — F11 Stage C carve composition (matches kernel
// SyscallNumber 103/104).
// FRAME_MAP: arg0 = VSpace handle (WRITE), arg1 = FrameCap handle
// (READ), arg2 = page-aligned VA in the user half (unmapped window
// required), arg3 = flags (bit0 executable, bit1 set = read-only;
// all other bits rejected).
static inline long sys_vspace_frame_map(unsigned long vspace_handle,
                                        unsigned long frame_handle,
                                        unsigned long va,
                                        unsigned long flags) {
    return __syscall5(SYS_VSPACE_FRAME_MAP, (long)vspace_handle,
                      (long)frame_handle, (long)va, (long)flags);
}

// ACTIVATE: arg0 = VSpace handle (WRITE, carved root), arg1 = TcbCap
// handle (READ, unpublished composer child); arg2/arg3 reserved 0.
// Binds the carved root to the target; kernel-half converge included.
static inline long sys_vspace_activate(unsigned long vspace_handle,
                                       unsigned long tcb_handle) {
    return __syscall5(SYS_VSPACE_ACTIVATE, (long)vspace_handle,
                      (long)tcb_handle, 0, 0);
}

// ABI v1.0 version macros (spec §3/§10, issues #69/#70): SYS_MAX ==
// kernel MAX_SYSCALL (108 — certified set 0–107; closes the pre-existing
// drift vs the frozen 86, cf. test_syscall.cpp:1052 asserting only > 79);
// 80–85 appended by #70 (handlers for 80–83 land with #76, TLS_SET with
// #74 — table slots fail-closed until then); 98 is CAP_DELETE (F2 #555);
// 99–101 are TCB_CONFIGURE/SUSPEND/RESUME (F4 #557); 102 is VSPACE_MAP
// (F5 #558); 103/104 are VSPACE_FRAME_MAP/VSPACE_ACTIVATE (F11 #564);
// 105/106 are MEM_PRESSURE_WATCH/RECV (R-MEM #575); 107 is HEALTH_STATUS
// (health test hook, issue #712); 108-110 are SC_BIND/SC_UNBIND/SC_DONATE
// (M13 #190).
#define NEXIOS_ABI_MAJOR 1
#define NEXIOS_ABI_MINOR 1
#define SYS_MAX          112
#define SYS_UNTYPED_RETURN 111

// SDK internal versioning macros live in sdk_version.h (spec §14,
// issue #171) so kernel test TUs can consume them without libc types.
#include "sdk_version.h"

static inline long sys_tls_set(unsigned long base) {
    return __syscall5(SYS_TLS_SET, (long)base, 0, 0, 0);
}

// Issue #76 — POSIX time API (matches kernel SyscallNumber 80–83).
// Multiplex ops for SYS_TIMER_CREATE: 0=CREATE, 1=SETTIME, 2=GETTIME,
// 3=DELETE. Timers address by timer id; timerfd SETTIME (arg3 kind bit)
// addresses by fd (resolved to the slot via the vnode tag).
static inline long sys_clock_gettime(unsigned long clockid,
                                     struct timespec* tp) {
    return __syscall5(SYS_CLOCK_GETTIME, (long)clockid, (long)tp, 0, 0);
}

static inline long sys_nanosleep(const struct timespec* req,
                                 struct timespec* rem) {
    return __syscall5(SYS_NANOSLEEP, (long)req, (long)rem, 0, 0);
}

static inline long sys_timer_create(unsigned long op, unsigned long a1,
                                    unsigned long a2, unsigned long a3) {
    return __syscall5(SYS_TIMER_CREATE, (long)op, (long)a1, (long)a2,
                      (long)a3);
}

static inline long sys_timerfd_create(unsigned long clockid,
                                      unsigned long flags) {
    return __syscall5(SYS_TIMERFD_CREATE, (long)clockid, (long)flags, 0, 0);
}

#if defined(__x86_64__)
static inline long sys_send_fast(unsigned long dest, unsigned long type,
                                 unsigned long size,
                                 const unsigned long w[6]) {
    long ret;
    register unsigned long w0 asm("rsi") = w[0];
    register unsigned long w1 asm("rdi") = w[1];
    register unsigned long w2 asm("r8") = w[2];
    register unsigned long w3 asm("r9") = w[3];
    register unsigned long w4 asm("r10") = w[4];
    register unsigned long w5 asm("r11") = w[5];
    asm volatile("int $0x80"
                 : "=a"(ret)
                 : "a"(SYS_SEND_FAST), "b"(dest), "c"(type), "d"(size),
                   "S"(w0), "D"(w1), "r"(w2), "r"(w3), "r"(w4), "r"(w5)
                 : "memory", "cc");
    return ret;
}

static inline long sys_send_sync_fast(unsigned long dest, unsigned long type,
                                      unsigned long size,
                                      unsigned long w[6]) {
    long ret;
    register unsigned long w0 asm("rsi") = w[0];
    register unsigned long w1 asm("rdi") = w[1];
    register unsigned long w2 asm("r8") = w[2];
    register unsigned long w3 asm("r9") = w[3];
    register unsigned long w4 asm("r10") = w[4];
    register unsigned long w5 asm("r11") = w[5];
    asm volatile("int $0x80"
                 : "=a"(ret), "+S"(w0), "+D"(w1), "+r"(w2), "+r"(w3),
                   "+r"(w4), "+r"(w5)
                 : "a"(SYS_SEND_SYNC_FAST), "b"(dest), "c"(type), "d"(size)
                 : "memory", "cc");
    w[0] = w0;
    w[1] = w1;
    w[2] = w2;
    w[3] = w3;
    w[4] = w4;
    w[5] = w5;
    return ret;
}

static inline long sys_recv_fast(unsigned long max_size,
                                 unsigned long timeout_ticks,
                                 unsigned long out[6]) {
    long ret;
    // rsi is in/out: timeout_ticks in, payload word 0 out.
    register unsigned long w0 asm("rsi") = timeout_ticks;
    register unsigned long w1 asm("rdi") = 0;
    register unsigned long w2 asm("r8") = 0;
    register unsigned long w3 asm("r9") = 0;
    register unsigned long w4 asm("r10") = 0;
    register unsigned long w5 asm("r11") = 0;
    asm volatile("int $0x80"
                 : "=a"(ret), "+S"(w0), "=D"(w1), "=r"(w2), "=r"(w3),
                   "=r"(w4), "=r"(w5)
                 : "a"(SYS_RECV_FAST), "b"(0), "c"(0), "d"(max_size)
                 : "memory", "cc");
    out[0] = w0;
    out[1] = w1;
    out[2] = w2;
    out[3] = w3;
    out[4] = w4;
    out[5] = w5;
    return ret;
}
#else
static inline long sys_send_fast(unsigned long, unsigned long, unsigned long,
                                 const unsigned long[6]) {
    return -1;
}
static inline long sys_send_sync_fast(unsigned long, unsigned long,
                                      unsigned long, unsigned long[6]) {
    return -1;
}
static inline long sys_recv_fast(unsigned long, unsigned long,
                                  unsigned long[6]) {
    return -1;
}
#endif

// Issue #61 — CPU affinity wrappers (pid 0 = caller).
static inline long sys_set_affinity(unsigned long pid, unsigned long mask) {
    return __syscall5(SYS_SET_AFFINITY, (long)pid, (long)mask, 0, 0);
}

static inline long sys_get_affinity(unsigned long pid) {
    return __syscall5(SYS_GET_AFFINITY, (long)pid, 0, 0, 0);
}

#endif
