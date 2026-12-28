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

/// @file syscall_handlers_posix_time.cpp
/// @brief POSIX time/timer syscalls: clock_gettime, nanosleep,
/// timer_create (multiplex), timerfd_create (issue #76, v0.5.0).

#include <kernel/syscall/syscall.hpp>
#include <kernel/syscall/syscall_errors.hpp>
#include <kernel/syscall/syscall_helpers.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/sched_context.hpp>
#include <kernel/task/task.hpp>
#include <kernel/time/posix_time.hpp>
#include <kernel/time/timer_srv.hpp>
#include <kernel/arch/io.hpp>
#include <kernel/arch/irq_guard.hpp>
#include <kernel/cap/fd_table.hpp>
#include <kernel/time/timerfd.hpp>
#include <kernel/ipc/vfs_types.hpp>
#include <kernel/memory/checked_ptr.hpp>
#include <kernel/memory/mempool.hpp>
#include <kernel/test/test_isolate.hpp>

namespace kernel {

namespace {

// NOLINTNEXTLINE(performance-no-int-to-ptr)
constexpr uint64_t kNeg(int64_t err) {
    return static_cast<uint64_t>(-err);
}

uint32_t timerfd_tag_index(uint64_t tag) {
    return static_cast<uint32_t>(tag & 0xFFFFFFFFULL);
}

uint32_t timerfd_tag_gen(uint64_t tag) {
    return static_cast<uint32_t>((tag >> 32) & 0xFFFFFFFFULL);
}

uint64_t make_timerfd_tag(uint32_t index, uint32_t gen) {
    return (static_cast<uint64_t>(gen) << 32) | static_cast<uint64_t>(index);
}

} // namespace

/// @brief True when a descriptor is a POSIX timerfd (external linkage
/// for the sys_read branch).
bool is_timerfd_fd(const cap::FileDescription &fd) {
    return cap::fd_is_kind(fd, cap::FdKind::TIMERFD);
}

uint64_t Syscall::sys_clock_gettime(uint64_t arg0, uint64_t arg1, uint64_t,
                                    uint64_t, uint64_t *) {
    // Issue #194 flip: server path serves the read unconditionally
    // (INV-T7: no runtime fallback — double-serve would double-fire).
    const int64_t proxied = time::timer_srv::sys_clock_gettime_srv(arg0, arg1);
    if (proxied < 0) {
        return kNeg(-proxied);
    }
    return static_cast<uint64_t>(proxied);
}

uint64_t Syscall::sys_nanosleep(uint64_t arg0, uint64_t arg1, uint64_t,
                                uint64_t, uint64_t *) {
    // Issue #194 flip: bounded server wait, unconditional (INV-T7).
    // Carried limitation: no EINTR path for signal delivery to
    // recv-parked sleepers (documented, QE-pinned).
    const int64_t proxied = time::timer_srv::sys_nanosleep_srv(arg0, arg1);
    if (proxied < 0) {
        return kNeg(-proxied);
    }
    return static_cast<uint64_t>(proxied);
}

uint64_t Syscall::sys_timer_create(uint64_t arg0, uint64_t arg1, uint64_t arg2,
                                   uint64_t arg3, uint64_t *) {
    // Issue #194 flip: full op multiplex proxies to the server;
    // user-pointer copy/validation stays in-kernel there (INV-T7:
    // unconditional under CONFIG_TIMER_SRV, no runtime fallback).
    const int64_t proxied =
        time::timer_srv::sys_timer_create_srv(arg0, arg1, arg2, arg3);
    if (proxied < 0) {
        return kNeg(-proxied);
    }
    return static_cast<uint64_t>(proxied);
}

uint64_t Syscall::sys_timerfd_create(uint64_t arg0, uint64_t arg1, uint64_t,
                                     uint64_t, uint64_t *) {
    auto *cur = syscall_task();
    if (cur == nullptr) {
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
    // Issue #194 flip: RPC alloc; the tag is the server-issued (slot,
    // slot_gen) token (INV-T5).  S4: fd kind TIMERFD, no vnode.
    const int64_t packed = time::timer_srv::sys_timerfd_create_srv(arg0, arg1);
    if (packed < 0) {
        return kNeg(-packed);
    }
    const uint32_t created_index =
        static_cast<uint32_t>(packed & 0xFFFFFFFFULL);
    const uint32_t created_gen =
        static_cast<uint32_t>((packed >> 32) & 0xFFFFFFFFULL);
    const int created_fd = cur->fd_table.alloc();
    if (created_fd < 0) {
        time::timer_srv::timerfd_disarm(created_index, created_gen);
        return kNeg(time::kPosixErrAgain);
    }
    cap::FileDescription &d = cur->fd_table.fds[created_fd];
    d.object_id = 0;
    d.offset = make_timerfd_tag(created_index, created_gen);
    d.flags = arg1;
    d.used = true;
    d.kind = static_cast<uint8_t>(cap::FdKind::TIMERFD);
#if CONFIG_VFS_SRV
    d.open_id = 0;
#endif
    return static_cast<uint64_t>(created_fd);
}

/// @brief Blocking timerfd read helper (sys_read branch target).
/// @return 0 + out count, -EAGAIN (empty/nonblock), -EBADF (stale),
/// -EINTR (signals), -EFAULT (bad buffer).
uint64_t timerfd_read_entry(uint64_t tag, uint8_t *buffer, uint64_t count,
                            bool nonblock) {
    auto *cur = syscall_task();
    if (cur == nullptr) {
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
    if (count < 8) {
        return kNeg(time::kPosixErrInvalid);
    }
    if (!nonblock && sched_context_forbids_blocking_wait(cur)) {
        return kNeg(time::kPosixErrAgain);
    }
    tag = time::timerfd::resolve_tag(tag);
    const uint32_t index = timerfd_tag_index(tag);
    const uint32_t slot_gen = timerfd_tag_gen(tag);
    const bool is_user = syscall_is_user_task();
    // Issue #194 flip (INV-T5 drop site): the vnode tag IS the token
    // expectation — the fire event must echo (slot, slot_gen) before
    // anybody wakes. Stale reuse and post-delete in-flight events die
    // in wait_for_fire's compare, not in a race. No waiter state, no
    // kernel slot table (INV-T2 holds: the tag is opaque VFS data).
    {
        uint64_t expiries = 0;
        const int64_t fired = nonblock
            ? time::timer_srv::timerfd_try_consume(index, slot_gen,
                                                   expiries)
            : time::timer_srv::timerfd_deliver(index, slot_gen, expiries);
        if (fired != 0) {
            return kNeg(-fired);
        }
        if (is_user) {
            auto checked_ptr = checked(reinterpret_cast<uint64_t *>(buffer));
            if (!checked_ptr.valid()) {
                return kNeg(time::kPosixErrFault);
            }
            checked_ptr.write(expiries, 0);
        } else {
            if (buffer == nullptr) {
                return kNeg(time::kPosixErrFault);
            }
            // NOLINTNEXTLINE(performance-no-int-to-ptr)
            *reinterpret_cast<uint64_t *>(buffer) = expiries;
        }
        return 8;
    }
}

} // namespace kernel
