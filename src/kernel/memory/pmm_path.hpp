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
/// @file pmm_path.hpp
/// @brief PMM owner-bit / frame-cap transition registry (issue #770).
/// One chain per call (per-page loops fold): alloc Validate -> OwnerStamp;
/// map Validate -> MapBind; unmap Validate -> Unmap; free Validate ->
/// OwnerClear -> Free.  Observe-only; validate before stamp/map/free.
#pragma once
#include <types.hpp>
#include <kernel/core/path_tracer.hpp>
namespace kernel {
enum class PmmOwnerSteps : uint64_t {
    Validate   = 1ULL << 0, ///< range/ownership preconditions checked
    OwnerStamp = 1ULL << 1, ///< owner bit stamped for allocated range
    MapBind    = 1ULL << 2, ///< frame cap range mapped/bound
    Unmap      = 1ULL << 3, ///< frame cap range unmapped
    OwnerClear = 1ULL << 4, ///< owner transition cleared for freed range
    Free       = 1ULL << 5, ///< range returned to free pool
    Reject     = 1ULL << 6, ///< terminal failure before state change
};

inline constexpr uint64_t k_pmm_alloc_expected = path_expected(
    PmmOwnerSteps::Validate, PmmOwnerSteps::OwnerStamp);
inline constexpr uint64_t k_pmm_free_expected = path_expected(
    PmmOwnerSteps::Validate, PmmOwnerSteps::OwnerClear, PmmOwnerSteps::Free);
inline constexpr uint64_t k_pmm_map_expected = path_expected(
    PmmOwnerSteps::Validate, PmmOwnerSteps::MapBind);
inline constexpr uint64_t k_pmm_unmap_expected = path_expected(
    PmmOwnerSteps::Validate, PmmOwnerSteps::Unmap);
inline constexpr uint64_t k_pmm_owner_lifecycle_expected = path_expected(
    PmmOwnerSteps::Validate, PmmOwnerSteps::OwnerStamp, PmmOwnerSteps::Validate,
    PmmOwnerSteps::MapBind, PmmOwnerSteps::Validate, PmmOwnerSteps::Unmap,
    PmmOwnerSteps::Validate, PmmOwnerSteps::OwnerClear, PmmOwnerSteps::Free);

static_assert(k_pmm_alloc_expected != 0);
static_assert(k_pmm_alloc_expected != k_pmm_free_expected);
static_assert(k_pmm_free_expected != k_pmm_map_expected);
static_assert(k_pmm_map_expected != k_pmm_unmap_expected);
static_assert(k_pmm_unmap_expected != k_pmm_owner_lifecycle_expected);
static_assert((static_cast<uint64_t>(to_underlying(PmmOwnerSteps::Validate)) |
               static_cast<uint64_t>(to_underlying(PmmOwnerSteps::OwnerStamp)) |
               static_cast<uint64_t>(to_underlying(PmmOwnerSteps::MapBind)) |
               static_cast<uint64_t>(to_underlying(PmmOwnerSteps::Unmap)) |
               static_cast<uint64_t>(to_underlying(PmmOwnerSteps::OwnerClear)) |
               static_cast<uint64_t>(to_underlying(PmmOwnerSteps::Free)) |
               static_cast<uint64_t>(to_underlying(PmmOwnerSteps::Reject))) ==
              0x7FULL);
#if defined(CONFIG_DEBUG)
extern uint64_t g_test_skip_pmm_step;
#endif
inline void pmm_owner_step(uint64_t step_bit) noexcept {
#if defined(CONFIG_DEBUG)
    if ((g_test_skip_pmm_step & step_bit) != 0) return;
#endif
    path_step(step_bit, PathChannel::Pmm);
}
inline void pmm_owner_step(PmmOwnerSteps step_value) noexcept {
    pmm_owner_step(static_cast<uint64_t>(to_underlying(step_value)));
}
} // namespace kernel
