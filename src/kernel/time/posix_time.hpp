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

/// @file posix_time.hpp
/// @brief Kernel-internal sleep-timer helpers (issue #194 INV-T2-R).
///        The POSIX time surface (CLOCK_GETTIME/NANOSLEEP/TIMER_*/
///        TIMERFD_*) lives in the timer-srv userspace PD behind
///        CONFIG_TIMER_SRV=1 (0 retired). Only the kernel-internal
///        timed-park sleep registry stays here: sleep_arm/sleep_cancel/
///        sleep_fire (park_lock, task.cpp cleanup, scheduler_tick.cpp
///        reapply_wakes) + value conversions shared with the proxy.

#pragma once

#include <types.hpp>
#include <kernel/nexios_config.h>
#include <kernel/task/task.hpp>
#include <kernel/time/timer_wheel.hpp>

namespace kernel {
namespace time {

/// @brief POSIX clock IDs (Linux values; ABI mirror used by the proxy).
enum class PosixClock : uint64_t {
    REALTIME = 0,
    MONOTONIC = 1,
};

/// @brief Kernel-local timespec (sign-extended fields, range-checked).
struct TimespecU {
    int64_t sec;
    int64_t nsec;
};

/// @brief TIMER_CREATE multiplex operations (proxy op codes).
enum class PosixTimerOp : uint64_t {
    CREATE = 0,
    SETTIME = 1,
    GETTIME = 2,
    DELETE = 3,
};

/// @brief Reachable errno values (Linux numbers, mirrored in src/libc/errno.h).
constexpr int64_t kPosixErrInvalid = 22;   // EINVAL
constexpr int64_t kPosixErrFault = 14;     // EFAULT
constexpr int64_t kPosixErrAgain = 11;     // EAGAIN
constexpr int64_t kPosixErrIntr = 4;       // EINTR
constexpr int64_t kPosixErrBadFd = 9;      // EBADF
constexpr int64_t kPosixErrNoSys = 38;     // ENOSYS

/// @brief Kernel-internal sleep registry + conversions (issue #194).
class PosixTime {
  public:
    /// @brief Saturating 64-bit add (absurd values clamp, never wrap).
    static uint64_t sat_add(uint64_t left, uint64_t right) noexcept;
    /// @brief Timespec to ns with range check (tv_nsec in [0, 1e9)).
    static bool timespec_to_ns(const TimespecU &spec,
                               uint64_t &out_ns) noexcept;
    /// @brief Ns to saturating timespec split.
    static TimespecU ns_to_timespec(uint64_t total_ns) noexcept;

    /// @brief Arm a bounded wait on a TCB (caller holds no locks).
    /// @return True when armed (or zero budget, which never arms).
    static bool sleep_arm(TaskControlBlock &task,
                          uint64_t budget_ns) noexcept;
    /// @brief Cancel a sleep arm (idempotent, fail-closed stale).
    static void sleep_cancel(TaskControlBlock &task) noexcept;

    /// @brief Death-drain: cancel the task's sleep arm (cleanup path).
    static void drain_owner(TaskControlBlock &task) noexcept;

    /// @brief Scheduler re-apply hook (no-op: no POSIX waiters in kernel).
    /// @param sched_cpu Servicing CPU index.
    static void reapply_wakes(uint32_t sched_cpu) noexcept;

    /// @brief Wheel callback: sleep expiry (flag-store only).
    static void sleep_fire(void *context) noexcept;
#if CONFIG_PARK_DIAG
    /// @brief Wake-latency diagnostic snapshot (#647, DEBUG-only).
    struct SleepDiagSnapshot {
        uint64_t arm_total = 0;
        uint64_t fire_total = 0;
        uint64_t drop_invalid = 0;
        uint64_t drop_generation = 0;
        uint64_t drop_unarmed = 0;
        uint64_t fire_total_wheel = 0;
        uint64_t latency_hist[16] = {};
        uint64_t arm_tick = 0;
        uint64_t arm_ns = 0;
        uint64_t fire_tick = 0;
        uint64_t fire_ns = 0;
        uint64_t budget_ns = 0;
        uint64_t task_id = 0;
        uint64_t generation = 0;
        uint32_t fired = 0;
    };
    /// @brief Snapshot the arm record for (task_id, generation).
    static void posix_time_diag_sleep_get(uint64_t task_id,
                                          uint32_t generation,
                                          SleepDiagSnapshot &out) noexcept;
    /// @brief Snapshot aggregate counters + latency histogram.
    static void posix_time_diag_snapshot(SleepDiagSnapshot &out) noexcept;
#endif
    /// @brief Align the ResourceTracker sleep/timerfd baselines (no state).
    static void snapshot_reset() noexcept;
};

} // namespace time
} // namespace kernel
