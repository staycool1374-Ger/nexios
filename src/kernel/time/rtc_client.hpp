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

/// @file rtc_client.hpp
/// @brief Kernel RTC client (issue #476 S1): boot discovery/latched epoch
///        cache (all arches, incl. riscv DTB Goldfish fallback) + task-
///        context rtc-pd read when RTC PD owns the device; ISR/early
///        contexts read the cache only.  Implementation lives in
///        kernel/time/posix_time.cpp.

#include <types.hpp>
#include <kernel/arch/hal/rtc.hpp>

namespace kernel {
namespace time {
namespace rtc_client {

/// @brief Boot RTC descriptor (discovery outcome + cached epoch).
struct BootDescriptor {
    bool wall_clock_available = false; ///< true when a wall clock source exists
    uint64_t boot_epoch_sec = 0;       ///< cached boot epoch seconds
    const char *source = "none";       ///< source identity string
};

/// @brief One-time boot discovery/latch (idempotent): runs arch::RTC::
///        init() and latches the boot epoch.  Safe in boot context.
void boot_discover() noexcept;

/// @brief Boot descriptor (lazy-runs boot_discover once).
const BootDescriptor &boot_descriptor() noexcept;

/// @brief Cached boot epoch seconds (ISR/early context safe).
uint64_t boot_seconds() noexcept;

/// @brief True when a wall-clock source was discovered at boot.
bool wall_clock_available() noexcept;

/// @brief Wall-clock source identity string.
const char *source_name() noexcept;

/// @brief Read current wall-clock seconds: task context uses rtc-pd when
///        RTC PD owns the device (bounded, fail-closed to cached boot
///        epoch on PD-dead), otherwise direct arch read; ISR/early/locked
///        contexts return the cached value only.
uint64_t read_seconds() noexcept;

/// @brief Populate a broken-down UTC tm from read_seconds().
void read_time(arch::tm &out) noexcept;

/// @brief Bind the RTC PD for the current proxy epoch (idempotent,
///        task-context; fail-closed when the PD owns the device but is
///        dead).  S4 callers use this instead of the driver_pds internal.
bool ensure_bound() noexcept;
/// @brief Command the RTC PD to re-push its anchor feed (issue #194).
bool push_anchor_epoch() noexcept;

} // namespace rtc_client
} // namespace time
} // namespace kernel
