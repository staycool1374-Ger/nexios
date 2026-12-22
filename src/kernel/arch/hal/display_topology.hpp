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

/// @file display_topology.hpp
/// @brief Discovery-only display topology (issue #476 S2).
///        The kernel keeps boot discovery metadata only: multiboot2 LFB
///        (x86_64) or DTB virtio-gpu / fw_cfg ramfb (aarch64/riscv64).
///        Device programming, queues and render belong to the console PD
///        (`userspace/console.c`) through SDF-conveyed caps.  The SDF
///        compose path mints the scanout PMM backing for RAM-backed
///        backends (cooling-off/no-SMMU policy degrades off-x86 to
///        serial-only text by emitting no scanout/transport caps).

#include <types.hpp>

namespace kernel {
namespace display_topology {

/// @brief Discovered display transport class.
enum class Backend : uint8_t {
    None = 0,          ///< No display transport discovered.
    Multiboot2Lfb = 1, ///< x86_64 multiboot2 linear framebuffer (MMIO).
    VirtioGpu = 2,     ///< aarch64/riscv64 virtio-gpu MMIO + IRQ.
    Ramfb = 3,         ///< aarch64/riscv64 fw_cfg MMIO ramfb.
};

/// @brief Maximum RAM-backed scanout budget off-x86 (1280x800x32).
///        Mirrors the historical fb backing budget; SDF scanout caps are
///        chunks of this single contiguous PMM backing.
inline constexpr uint32_t kMaxScanoutWidth = 1280;
inline constexpr uint32_t kMaxScanoutHeight = 800;
inline constexpr uint32_t kMaxScanoutBpp = 32;
inline constexpr uint64_t kMaxScanoutBytes =
    static_cast<uint64_t>(kMaxScanoutWidth) * kMaxScanoutHeight *
    (kMaxScanoutBpp / 8);
static_assert(kMaxScanoutBytes == 4096000ULL,
              "RAM-backed scanout budget is 4,096,000 bytes");
static_assert((kMaxScanoutBytes % 4096ULL) == 0ULL,
              "scanout budget must be page-multiple");

/// @brief Discovery-only metadata returned to the SDF FB row builder.
struct Topology {
    Backend backend = Backend::None;
    const char *name = "none";
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t pitch = 0;
    uint8_t bpp = 0;
    uint64_t scanout_phys = 0;  ///< x86 LFB phys; off-x86 minted backing
    uint64_t scanout_bytes = 0; ///< scanout span in bytes
    bool ram_backed = false;    ///< scanout lives in PMM user RAM (FRAME)
    bool needs_dma = false;     ///< device bus-master DMA required
    uint64_t virtio_mmio_phys = 0;
    uint32_t virtio_mmio_size = 0;
    uint32_t virtio_irq = 0;
    uint64_t fwcfg_mmio_phys = 0;
    uint32_t fwcfg_mmio_size = 0;
};

/// @brief Discover display transport metadata (idempotent, boot-time).
///        Reads multiboot2 tag / DTB-backed virtio and fw_cfg metadata
///        only; never programs the device or allocates PMM.
/// @return true when a display backend was discovered.
bool capture() noexcept;

/// @brief Last captured topology (default None before capture).
const Topology &get() noexcept;

/// @brief True when the current arch carries a DMA gate (always true on
///        x86_64 LFB; off-x86 requires a probed IOMMU/SMMU — #168/#577).
bool dma_allowed() noexcept;

/// @brief Mint path: allocate the single contiguous user PMM scanout
///        backing for RAM-backed backends (off-x86).  Called only from
///        the SDF compose mint path (boot/task context, before tests).
///        Idempotent; keeps the backing for the boot lifetime so PD
///        restarts re-wrap the same frames via non-owning FRAME pins.
/// @return true when the backing is live (or the backend is x86 MMIO).
bool ensure_scanout_backing() noexcept;

} // namespace display_topology
} // namespace kernel
