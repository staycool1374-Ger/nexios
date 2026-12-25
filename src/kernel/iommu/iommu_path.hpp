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
/// @file iommu_path.hpp
/// @brief IOMMU/DMA domain lifecycle step registry (issue #770).
/// Create -> Map -> Invalidate -> Attach -> Invalidate -> Unmap ->
/// Invalidate -> Detach -> Invalidate -> Destroy.  Observe-only: attach only
/// after SL tables/CTE publish; invalidation before release; destroy last.
#pragma once
#include <types.hpp>
#include <kernel/core/path_tracer.hpp>
namespace kernel {
enum class IommuLifecycleSteps : uint64_t {
    Create     = 1ULL << 0, ///< domain_create root/owner published
    Map        = 1ULL << 1, ///< map_frame SL entries/record committed
    Attach     = 1ULL << 2, ///< attach_device root/CTE published
    Invalidate = 1ULL << 3, ///< IOTLB/context-cache invalidation succeeded
    Unmap      = 1ULL << 4, ///< unmap_frame entries/record removed
    Detach     = 1ULL << 5, ///< clear_attachment root/CTE cleared
    Destroy    = 1ULL << 6, ///< domain_destroy teardown+flush complete
};
inline constexpr uint64_t k_iommu_domain_bind_expected = path_expected(
    IommuLifecycleSteps::Create, IommuLifecycleSteps::Map,
    IommuLifecycleSteps::Invalidate, IommuLifecycleSteps::Attach,
    IommuLifecycleSteps::Invalidate);
inline constexpr uint64_t k_iommu_map_expected = path_expected(
    IommuLifecycleSteps::Map, IommuLifecycleSteps::Invalidate);
inline constexpr uint64_t k_iommu_attach_expected = path_expected(
    IommuLifecycleSteps::Attach, IommuLifecycleSteps::Invalidate);
inline constexpr uint64_t k_iommu_unmap_expected = path_expected(
    IommuLifecycleSteps::Unmap, IommuLifecycleSteps::Invalidate);
inline constexpr uint64_t k_iommu_detach_expected = path_expected(
    IommuLifecycleSteps::Detach, IommuLifecycleSteps::Invalidate);
inline constexpr uint64_t k_iommu_teardown_expected = path_expected(
    IommuLifecycleSteps::Unmap, IommuLifecycleSteps::Invalidate,
    IommuLifecycleSteps::Detach, IommuLifecycleSteps::Invalidate,
    IommuLifecycleSteps::Destroy);
static_assert(k_iommu_domain_bind_expected != 0);
static_assert(k_iommu_domain_bind_expected != k_iommu_map_expected);
static_assert(k_iommu_map_expected != k_iommu_attach_expected);
static_assert(k_iommu_attach_expected != k_iommu_unmap_expected);
static_assert(k_iommu_unmap_expected != k_iommu_detach_expected);
static_assert(k_iommu_detach_expected != k_iommu_teardown_expected);
static_assert((static_cast<uint64_t>(to_underlying(IommuLifecycleSteps::Create)) |
               static_cast<uint64_t>(to_underlying(IommuLifecycleSteps::Map)) |
               static_cast<uint64_t>(to_underlying(IommuLifecycleSteps::Attach)) |
               static_cast<uint64_t>(to_underlying(IommuLifecycleSteps::Invalidate)) |
               static_cast<uint64_t>(to_underlying(IommuLifecycleSteps::Unmap)) |
               static_cast<uint64_t>(to_underlying(IommuLifecycleSteps::Detach)) |
               static_cast<uint64_t>(to_underlying(IommuLifecycleSteps::Destroy))) ==
              0x7FULL);
#if defined(CONFIG_DEBUG)
extern uint64_t g_test_skip_iommu_step;
#endif
inline void iommu_step(uint64_t step_bit) noexcept {
#if defined(CONFIG_DEBUG)
    if ((g_test_skip_iommu_step & step_bit) != 0) return;
#endif
    path_step(step_bit, PathChannel::Iommu);
}
inline void iommu_step(IommuLifecycleSteps step_value) noexcept {
    iommu_step(static_cast<uint64_t>(to_underlying(step_value)));
}
} // namespace kernel
