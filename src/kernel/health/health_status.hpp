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

/// @file health_status.hpp
/// @brief Kernel health metrics snapshot shared by SYS_HEALTH_STATUS and
///        /proc/health (issue #712).

#include <types.hpp>

namespace kernel {

struct TaskControlBlock;

namespace health {

/// @brief ABI version of HealthMetrics; bumped on any layout change.
constexpr uint32_t kHealthMetricsVersion = 1u;

/// @brief Versioned fixed-width health snapshot (ABI, 48 bytes).
/// @details Plain aggregate: no default member initialisers, no methods,
///          so it stays trivially copyable across the syscall boundary.
///          Every metric is monotonic for the boot lifetime (INV-4: no
///          reset seam, never captured by the test snapshot/restore).
struct HealthMetrics {
    uint32_t version;          ///< kHealthMetricsVersion.
    uint32_t struct_size;      ///< sizeof(HealthMetrics).
    uint64_t deadlock_count;   ///< Wait-for-graph detections; 0 until #42
                               ///< lands its producer (no detector exists).
    uint64_t recovered_count;  ///< Scheduler integrity recoveries.
    uint64_t watchdog_firings; ///< Consumed watchdog expiries.
    uint64_t reserved0;        ///< 0 (future expansion).
    uint64_t reserved1;        ///< 0 (future expansion).
};

static_assert(sizeof(HealthMetrics) == 48,
              "HealthMetrics ABI is a fixed 48-byte record");
static_assert(__builtin_offsetof(HealthMetrics, version) == 0,
              "version must sit at offset 0");
static_assert(__builtin_offsetof(HealthMetrics, struct_size) == 4,
              "struct_size must sit at offset 4");
static_assert(__builtin_offsetof(HealthMetrics, deadlock_count) == 8,
              "deadlock_count must sit at offset 8");
static_assert(__builtin_offsetof(HealthMetrics, recovered_count) == 16,
              "recovered_count must sit at offset 16");
static_assert(__builtin_offsetof(HealthMetrics, watchdog_firings) == 24,
              "watchdog_firings must sit at offset 24");
static_assert(__builtin_offsetof(HealthMetrics, reserved0) == 32,
              "reserved0 must sit at offset 32");
static_assert(__builtin_offsetof(HealthMetrics, reserved1) == 40,
              "reserved1 must sit at offset 40");

/// @brief Snapshot the monotonic health latches.
/// @return A fully populated HealthMetrics record; deadlock_count is 0
///         until issue #42 lands the wait-for-graph producer, and both
///         reserved words are 0.  No lock, no allocation, callable from
///         task or ISR context.
HealthMetrics snapshot() noexcept;

/// @brief Record one consumed watchdog expiry (monotonic, never reset).
/// @details Single relaxed atomic increment on a .bss word; no lock, no
///          log, no allocation.  One call per consumed expiry, issued
///          after the disarm + generation handshake so the tick scan and
///          the idle seam cannot double-count a single arm.
void note_watchdog_firing() noexcept;

/// @brief Record one scheduler integrity recovery (monotonic, never
///        reset).
/// @details Single relaxed atomic increment on a .bss word; called beside
///          each existing scheduler rescue-oracle increment.  The latch is
///          deliberately NOT sourced from read_sched_oracles() (those are
///          test-resettable, docs/specs/schedoracles.md).  The IPC-wake
///          component inherits CONFIG_IPC_WAKE_SWEEP_ENABLE exactly like
///          its oracle (audit #712 S3-2).
void note_recovery() noexcept;

/// @brief Single privilege predicate for health data access.
/// @param task Resolved current task (never null at call sites).
/// @return true for kernel tasks (the existing trust boundary,
///         !is_user_), false for user tasks.
bool task_is_privileged(const TaskControlBlock &task) noexcept;

/// @brief Render the /proc/health text (four newline-terminated lines:
///        version, deadlock_count, recovered_count, watchdog_firings).
/// @param out Destination buffer.
/// @param cap Capacity of @p out in bytes.
/// @param len_out Written length on success; 0 on failure.
/// @return true on success; false when @p cap is insufficient (fail
///         closed: empty output, never truncated data).
bool format_text(char *out, size_t cap, size_t &len_out) noexcept;

} // namespace health
} // namespace kernel
