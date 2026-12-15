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

/// @file health_status.cpp
/// @brief Health metric latches, snapshot and text rendering (issue #712).

#include <kernel/health/health_status.hpp>
#include <kernel/task/task.hpp>

namespace kernel {
namespace health {

namespace {

// Monotonic boot-lifetime latches (INV-4): plain .bss words touched only by
// relaxed atomics.  Never reset, never captured by snapshot/restore, and not
// part of SchedPerCpuPod / MemPool / PMM state.
uint64_t g_recovered_count = 0;
uint64_t g_watchdog_firings = 0;

/// @brief Append a NUL-terminated string to the bounded output buffer.
/// @param out Destination buffer.
/// @param cap Capacity of @p out in bytes.
/// @param len Running length, advanced on success.
/// @param text Source string.
/// @return true when every byte fitted; false on overflow (len unchanged
///         for the overflowing byte).
bool append_text(char *out, uint64_t cap, uint64_t &len, const char *text) {
    for (uint64_t idx = 0; text[idx] != '\0'; ++idx) {
        if (len >= cap)
            return false;
        out[len] = text[idx];
        ++len;
    }
    return true;
}

/// @brief Append an unsigned decimal number to the bounded buffer.
/// @param out Destination buffer.
/// @param cap Capacity of @p out in bytes.
/// @param len Running length, advanced on success.
/// @param value Number to render.
/// @return true when every digit fitted; false on overflow.
bool append_decimal(char *out, uint64_t cap, uint64_t &len, uint64_t value) {
    char digits[20]; // 2^64 - 1 has 20 decimal digits.
    uint64_t digit_count = 0;
    if (value == 0) {
        digits[digit_count] = '0';
        ++digit_count;
    } else {
        while (value != 0 && digit_count < sizeof(digits)) {
            digits[digit_count] = static_cast<char>('0' + (value % 10));
            ++digit_count;
            value /= 10;
        }
    }
    while (digit_count > 0) {
        --digit_count;
        if (len >= cap)
            return false;
        out[len] = digits[digit_count];
        ++len;
    }
    return true;
}

/// @brief Append one `key=<decimal>\n` line to the bounded buffer.
/// @param out Destination buffer.
/// @param cap Capacity of @p out in bytes.
/// @param len Running length, advanced on success.
/// @param key Literal key including the trailing '='.
/// @param value Number to render.
/// @return true when the whole line fitted; false on overflow.
bool append_line(char *out, uint64_t cap, uint64_t &len, const char *key,
                 uint64_t value) {
    if (!append_text(out, cap, len, key))
        return false;
    if (!append_decimal(out, cap, len, value))
        return false;
    return append_text(out, cap, len, "\n");
}

} // namespace

HealthMetrics snapshot() noexcept {
    HealthMetrics metrics{};
    metrics.version = kHealthMetricsVersion;
    metrics.struct_size = static_cast<uint32_t>(sizeof(HealthMetrics));
    // No wait-for-graph detector exists in tree: the ABI field is reserved
    // and stays 0 until issue #42 lands its producer (never fabricated).
    metrics.deadlock_count = 0;
    metrics.recovered_count =
        __atomic_load_n(&g_recovered_count, __ATOMIC_RELAXED);
    metrics.watchdog_firings =
        __atomic_load_n(&g_watchdog_firings, __ATOMIC_RELAXED);
    metrics.reserved0 = 0;
    metrics.reserved1 = 0;
    return metrics;
}

void note_watchdog_firing() noexcept {
    (void)__atomic_fetch_add(&g_watchdog_firings, 1ULL, __ATOMIC_RELAXED);
}

void note_recovery() noexcept {
    (void)__atomic_fetch_add(&g_recovered_count, 1ULL, __ATOMIC_RELAXED);
}

bool task_is_privileged(const TaskControlBlock &task) noexcept {
    return !task.is_user_;
}

bool format_text(char *out, size_t cap, size_t &len_out) noexcept {
    len_out = 0;
    if (out == nullptr)
        return false;
    const HealthMetrics metrics = snapshot();
    uint64_t len = 0;
    const uint64_t capacity = static_cast<uint64_t>(cap);
    if (!append_line(out, capacity, len, "version=", metrics.version))
        return false;
    if (!append_line(out, capacity, len, "deadlock_count=",
                     metrics.deadlock_count))
        return false;
    if (!append_line(out, capacity, len, "recovered_count=",
                     metrics.recovered_count))
        return false;
    if (!append_line(out, capacity, len, "watchdog_firings=",
                     metrics.watchdog_firings))
        return false;
    len_out = static_cast<size_t>(len);
    return true;
}

} // namespace health
} // namespace kernel
