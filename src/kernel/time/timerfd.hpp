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

/// @file timerfd.hpp
/// @brief POSIX timerfd fd-kind semantics (issue #476 S4): timerfd lives
///        in the kernel fd table as FdKind::TIMERFD (no vnode policy).
///        Implementation lives in src/kernel/time/posix_time.cpp.

#include <types.hpp>
#include <kernel/cap/fd_table.hpp>
#include <kernel/time/posix_time.hpp>

namespace kernel {
namespace time {
namespace timerfd {

/// @brief fd kind used by the kernel fd table for timerfd descriptors.
inline constexpr cap::FdKind kFdKind = cap::FdKind::TIMERFD;

/// @brief True when @p kind names a timerfd descriptor.
inline constexpr bool is_timerfd_kind(cap::FdKind kind) noexcept {
    return kind == kFdKind;
}

/// @brief Allocate a timerfd slot owned by (owner_id, owner_gen).
/// @return slot index >= 0 or negative -errno; fills slot/gen on success.
int64_t create(uint64_t clock_id, uint64_t owner_id, uint32_t owner_gen,
               uint32_t &out_slot, uint32_t &out_gen) noexcept;
/// @brief Arm/disarm a timerfd slot (zero value = disarm).
int64_t settime(uint32_t slot, uint32_t slot_gen, const ItimerspecU &spec,
                uint64_t owner_id, uint32_t owner_gen) noexcept;
/// @brief Read/consume the timerfd expiry counter.
int64_t read(uint32_t slot, uint32_t slot_gen, uint64_t owner_id,
             uint32_t owner_gen, uint64_t &out_count) noexcept;
/// @brief Release a timerfd slot (close path).
void close(uint32_t slot, uint32_t slot_gen, uint64_t owner_id,
           uint32_t owner_gen) noexcept;
/// @brief Retain a shared descriptor reference for a packed fd tag
///        (dup/dup2/fork); close_tag frees only on the final release.
void retain_tag(uint64_t tag) noexcept;
/// @brief Close by packed fd tag ((gen << 32) | index): disarms the
///        timer-srv arm (when enabled) or frees the local slot, then
///        releases the slot iff the closer owns it.
void close_tag(uint64_t tag, uint64_t owner_id, uint32_t owner_gen) noexcept;
/// @brief Resolve a possibly stale packed fd tag to the current tag shared
///        by dup/fork siblings after a TIMER_SRV disarm generation bump.
uint64_t resolve_tag(uint64_t tag) noexcept;
/// @brief Publish a re-tagged generation to every sharing descriptor.
void set_tag(uint64_t old_tag, uint64_t new_tag) noexcept;

} // namespace timerfd
} // namespace time
} // namespace kernel
