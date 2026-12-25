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
/// @file dma_cap_path.hpp
/// @brief DMA capability ownership step registry (issue #770).
/// create_for_task -> owner binding -> validation -> revoke -> dispose.
/// Observe-only; ownership validated per op; revoke precedes dispose.
#pragma once
#include <types.hpp>
#include <kernel/core/path_tracer.hpp>
namespace kernel {
enum class DmaCapSteps : uint64_t {
    CreateForTask = 1ULL << 0, ///< domain claimed for owner task
    BindOwner     = 1ULL << 1, ///< owner/target binding published
    Validate      = 1ULL << 2, ///< owner/domain/slot/gen validated
    Revoke        = 1ULL << 3, ///< domain removed, authority revoked
    Dispose       = 1ULL << 4, ///< cap released from the pool
};
inline constexpr uint64_t k_dma_cap_create_expected = path_expected(
    DmaCapSteps::CreateForTask, DmaCapSteps::BindOwner);
inline constexpr uint64_t k_dma_cap_validate_expected =
    path_expected(DmaCapSteps::Validate);
inline constexpr uint64_t k_dma_cap_revoke_dispose_expected = path_expected(
    DmaCapSteps::Revoke, DmaCapSteps::Dispose);
inline constexpr uint64_t k_dma_cap_lifecycle_expected = path_expected(
    DmaCapSteps::CreateForTask, DmaCapSteps::BindOwner, DmaCapSteps::Revoke,
    DmaCapSteps::Dispose);
static_assert(k_dma_cap_create_expected != 0);
static_assert(k_dma_cap_create_expected != k_dma_cap_validate_expected);
static_assert(k_dma_cap_validate_expected != k_dma_cap_revoke_dispose_expected);
static_assert(k_dma_cap_revoke_dispose_expected != k_dma_cap_lifecycle_expected);
static_assert((static_cast<uint64_t>(to_underlying(DmaCapSteps::CreateForTask)) |
               static_cast<uint64_t>(to_underlying(DmaCapSteps::BindOwner)) |
               static_cast<uint64_t>(to_underlying(DmaCapSteps::Validate)) |
               static_cast<uint64_t>(to_underlying(DmaCapSteps::Revoke)) |
               static_cast<uint64_t>(to_underlying(DmaCapSteps::Dispose))) ==
              0x1FULL);
#if defined(CONFIG_DEBUG)
extern uint64_t g_test_skip_dma_cap_step;
#endif
inline void dma_cap_step(uint64_t step_bit) noexcept {
#if defined(CONFIG_DEBUG)
    if ((g_test_skip_dma_cap_step & step_bit) != 0) return;
#endif
    path_step(step_bit, PathChannel::DmaCap);
}
inline void dma_cap_step(DmaCapSteps step_value) noexcept {
    dma_cap_step(static_cast<uint64_t>(to_underlying(step_value)));
}
} // namespace kernel
