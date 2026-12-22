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

#include <services/terminal/framebuffer.hpp>
#include <services/terminal/font.hpp>
#if defined(CONFIG_ARCH_X86_64)
#include <kernel/multiboot2.hpp>
#else
#include <kernel/driver/fb_backing.hpp>
#include <kernel/driver/ramfb.hpp>
#include <kernel/driver/virtio_gpu.hpp>
#endif
#include <kernel/build_info.hpp>
#include <kernel/memory/vmm.hpp>
#include <kernel/memory/vmm_errors.hpp> // issue #366 Q1a: checked maps
#include <kernel/log/dmesg.hpp>
#include <logger.hpp>
#include <assert.hpp>
#include <constants.hpp>

namespace service {

FramebufferInfo Framebuffer::info_ = {};
bool Framebuffer::initialized_ = false;
uint64_t Framebuffer::scanout_phys_ = 0;
uint64_t Framebuffer::scanout_bytes_ = 0;
bool Framebuffer::scanout_ram_backed_ = false;
#if !defined(CONFIG_ARCH_X86_64)
// One-shot gap line (issue #357): boot path only, pre-scheduler.
[[maybe_unused]] static bool gap_logged = false;
// Issue #394: runtime backend selection (Slice A: virtio-gpu; Slice B
// appends ramfb before the gap fallthrough).
[[maybe_unused]] static const char *backend_name_ =
    kernel::build_info::fb_backend;
[[maybe_unused]] static kernel::gpu::FbBackend backend_kind_ =
    kernel::gpu::FbBackend::None;
[[maybe_unused]] static bool init_attempted = false;
[[maybe_unused]] static bool init_result = false;
[[maybe_unused]] static uint32_t dirty_y0_ = 0;
[[maybe_unused]] static uint32_t dirty_y1_ = 0;
#endif

const char *Framebuffer::backend_name() {
#if defined(CONFIG_ARCH_X86_64)
    return kernel::build_info::fb_backend;
#else
    return backend_name_;
#endif
}

void Framebuffer::present() {
#if !defined(CONFIG_ARCH_X86_64)
    if (!initialized_ || device_owned() || dirty_y1_ <= dirty_y0_)
        return;
    // Only virtio-gpu needs host presentation (multiboot2/ramfb scanouts
    // are directly visible memory). Slice B keeps this arm first.
    if (backend_kind_ == kernel::gpu::FbBackend::VirtioGpu) {
        if (kernel::gpu::virtio_gpu_present(dirty_y0_, dirty_y1_)) {
            dirty_y0_ = 0;
            dirty_y1_ = 0;
        }
    }
#endif
}

void Framebuffer::invalidate() {
#if !defined(CONFIG_ARCH_X86_64)
    if (device_owned())
        return;
    dirty_y0_ = 0;
    dirty_y1_ = info_.height;
#endif
}

bool Framebuffer::init() {
#if CONFIG_DRIVER_PD_FB
    // Issue #476 S2: the single console PD (userspace/console.c) owns
    // display discovery/programming/render; the kernel Framebuffer is
    // never initialised under the flip.
    return false;
#else
#if defined(CONFIG_ARCH_X86_64)
    uint64_t tag_addr = mb2_find_tag(8);
    if (!tag_addr) {
        kernel::Logger::error("[FB] multiboot2 framebuffer tag missing/unusable");
        kernel::log::dmesg_push_sev(
            kernel::log::ErrorSubsystem::DRIVER,
            kernel::log::kDmesgBase_DRIVER + 11,
            kernel::log::LogSeverity::ERROR,
            "Framebuffer backend unavailable (documented gap)", 0);
        return false;
    }

    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto* tag = reinterpret_cast<FramebufferTag*>(tag_addr);
    if (tag->type_specific != 1 && tag->type_specific != 2) {
        kernel::Logger::error("[FB] multiboot2 framebuffer tag missing/unusable");
        kernel::log::dmesg_push_sev(
            kernel::log::ErrorSubsystem::DRIVER,
            kernel::log::kDmesgBase_DRIVER + 11,
            kernel::log::LogSeverity::ERROR,
            "Framebuffer backend unavailable (documented gap)", 0);
        return false;
    }

    info_.addr   = tag->addr;
    info_.pitch  = tag->pitch;
    info_.width  = tag->width;
    info_.height = tag->height;
    info_.bpp    = tag->bpp;

    uint64_t fb_size = static_cast<uint64_t>(info_.pitch) * info_.height;
    uint64_t fb_start = info_.addr & ~0xFFFULL;
    uint64_t fb_end = (info_.addr + fb_size + 0xFFF) & ~0xFFFULL;
    for (uint64_t page = fb_start; page < fb_end; page += 0x1000) {
        // Issue #366 Q1a: fail fast on table-OOM (was a silent drop);
        // unmap both windows of the already-mapped prefix (void unmaps).
        if (kernel::VMM::map_page_err(page, page, false) !=
                kernel::errors::VMM_ERR_OK ||
            kernel::VMM::map_page_err(arch::HHDM_OFFSET + page, page,
                                      false) != kernel::errors::VMM_ERR_OK) {
            for (uint64_t u = fb_start; u < page; u += 0x1000) {
                kernel::VMM::unmap_page(u);
                kernel::VMM::unmap_page(arch::HHDM_OFFSET + u);
            }
            // The current page's identity map may have landed while its
            // HHDM twin failed (or vice versa) — unmapping an absent VA
            // is a no-op, so clear unconditionally (audit S3, #366).
            kernel::VMM::unmap_page(page);
            return false;
        }
    }

    info_.addr = arch::HHDM_OFFSET + info_.addr;
    // SDF device-cap minting needs the PHYSICAL scanout base (info_.addr
    // above is the HHDM alias). Captured before the translation.
    scanout_phys_ = tag->addr;
    scanout_bytes_ = static_cast<uint64_t>(tag->pitch) * tag->height;
    scanout_ram_backed_ = false; /* VGA VRAM: true device MMIO */

    initialized_ = true;
    clear(0x000000);
    return true;
#else
    // Runtime backend chain (issue #394): virtio-gpu → ramfb (Slice B) →
    // documented gap.  Latched: the second call returns the first result
    // without touching devices.
    if (init_attempted)
        return init_result;
    init_attempted = true;

    uint32_t w = 0;
    uint32_t h = 0;
    if (kernel::gpu::virtio_gpu_probe(w, h) && w != 0 && h != 0) {
        uint64_t span = static_cast<uint64_t>(w) * h * 4;
        if (span <= kernel::fb::backing_bytes()) {
            info_.addr = reinterpret_cast<uint64_t>(
                kernel::fb::backing_ptr());
            info_.pitch = w * 4;
            info_.width = w;
            info_.height = h;
            info_.bpp = 32;
            backend_name_ = "virtio-gpu";
            backend_kind_ = kernel::gpu::FbBackend::VirtioGpu;
            {
                uint64_t phys0 = 0;
                if (kernel::fb::backing_phys(0, phys0)) {
                    scanout_phys_ = phys0;
                    scanout_bytes_ =
                        static_cast<uint64_t>(info_.pitch) * info_.height;
                    scanout_ram_backed_ = true; /* guest RAM: FRAME pins */
                }
            }
            initialized_ = true;
            init_result = true;
            invalidate();
            clear(0x000000);
            // Logger %d reads uint64_t (vprint) — cast narrow args
            // explicitly (audit S3, LEARNINGS %lx gotcha family).
            kernel::Logger::info("[FB] virtio-gpu %dx%d",
                                 static_cast<uint64_t>(w),
                                 static_cast<uint64_t>(h));
            kernel::log::dmesg_push_sev(
                kernel::log::ErrorSubsystem::DRIVER,
                kernel::log::kDmesgBase_DRIVER + 13,
                kernel::log::LogSeverity::INFO,
                "Framebuffer backend ready", 0);
            return true;
        }
    }
    // Slice B inserts the ramfb probe here (before the gap fallthrough).
    // ramfb reuses the same PMM backing contract (backing_init inside
    // ramfb_probe); success looks identical to the GPU path above.
    if (kernel::ramfb::ramfb_probe(w, h) && w != 0 && h != 0) {
        uint64_t span = static_cast<uint64_t>(w) * h * 4;
        if (span != 0 && span <= kernel::fb::backing_bytes() &&
            kernel::fb::backing_ptr() != nullptr) {
            info_.addr = reinterpret_cast<uint64_t>(
                kernel::fb::backing_ptr());
            info_.pitch = w * 4;
            info_.width = w;
            info_.height = h;
            info_.bpp = 32;
            backend_name_ = "ramfb";
            backend_kind_ = kernel::gpu::FbBackend::Ramfb;
            {
                uint64_t phys0 = 0;
                if (kernel::fb::backing_phys(0, phys0)) {
                    scanout_phys_ = phys0;
                    scanout_bytes_ =
                        static_cast<uint64_t>(info_.pitch) * info_.height;
                    scanout_ram_backed_ = true; /* guest RAM: FRAME pins */
                }
            }
            initialized_ = true;
            init_result = true;
            invalidate();
            clear(0x000000);
            kernel::Logger::info("[FB] ramfb %dx%d",
                                 static_cast<uint64_t>(w),
                                 static_cast<uint64_t>(h));
            kernel::log::dmesg_push_sev(
                kernel::log::ErrorSubsystem::DRIVER,
                kernel::log::kDmesgBase_DRIVER + 13,
                kernel::log::LogSeverity::INFO,
                "Framebuffer backend ready", 0);
            return true;
        }
    }
    // Documented gap (issue #357, follow-up #394): no backend on this
    // arch — loud once, never silent, never a panic.
    if (!gap_logged) {
        gap_logged = true;
        kernel::Logger::warn("[FB] no framebuffer backend (documented gap; "
                             "virtio-gpu/ramfb follow-up #394)");
        kernel::log::dmesg_push_sev(
            kernel::log::ErrorSubsystem::DRIVER,
            kernel::log::kDmesgBase_DRIVER + 11,
            kernel::log::LogSeverity::WARN,
            "Framebuffer backend unavailable (documented gap)", 0);
    }
    return false;
#endif
#endif // !CONFIG_DRIVER_PD_FB
}

void Framebuffer::clear(uint32_t color) {
    if (!initialized_ || device_owned()) return;

    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto* fb = reinterpret_cast<uint8_t*>(static_cast<uint64_t>(info_.addr));
    uint32_t bpp_bytes = info_.bpp / 8;

    for (uint32_t y = 0; y < info_.height; ++y) {
        for (uint32_t x = 0; x < info_.width; ++x) {
            size_t offset = y * info_.pitch + x * bpp_bytes;
            fb[offset + 0] = (color >> 0) & 0xFF;
            fb[offset + 1] = (color >> 8) & 0xFF;
            fb[offset + 2] = (color >> 16) & 0xFF;
            if (bpp_bytes > 3) fb[offset + 3] = 0xFF;
        }
    }
    // Full-frame write: flush the whole band (present checks the backend).
    invalidate();
    present();
}

void Framebuffer::draw_pixel(uint32_t x, uint32_t y, uint32_t color) {
    if (!initialized_ || device_owned() || x >= info_.width ||
        y >= info_.height)
        return;
    put_pixel(x, y, color);
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters)
void Framebuffer::fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color)
// NOLINTEND(bugprone-easily-swappable-parameters)
{
    if (device_owned()) return;
    for (uint32_t dy = 0; dy < h; ++dy) {
        for (uint32_t dx = 0; dx < w; ++dx) {
            draw_pixel(x + dx, y + dy, color);
        }
    }
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters)
void Framebuffer::draw_char(uint32_t x, uint32_t y, char c, uint32_t fg, uint32_t bg)
// NOLINTEND(bugprone-easily-swappable-parameters)
{
    if (!initialized_ || device_owned()) return;
    if (c < 32 || c > 126) c = ' ';

    size_t char_index = static_cast<size_t>(c - 32);
    for (uint32_t row = 0; row < FONT_HEIGHT; ++row) {
        uint8_t bits = font8x16[char_index][row];
        for (uint32_t col = 0; col < FONT_WIDTH; ++col) {
            uint32_t color = (bits & (1 << (FONT_WIDTH - 1 - col))) ? fg : bg;
            put_pixel(x + col, y + row, color);
        }
    }
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters)
void Framebuffer::put_pixel(uint32_t x, uint32_t y, uint32_t color)
// NOLINTEND(bugprone-easily-swappable-parameters)
{
    if (device_owned()) return;
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto* fb = reinterpret_cast<uint8_t*>(static_cast<uint64_t>(info_.addr));
    uint32_t bpp_bytes = info_.bpp / 8;
    size_t offset = y * info_.pitch + x * bpp_bytes;
    fb[offset + 0] = (color >> 0) & 0xFF;
    fb[offset + 1] = (color >> 8) & 0xFF;
    fb[offset + 2] = (color >> 16) & 0xFF;
    if (bpp_bytes > 3) fb[offset + 3] = 0xFF;
#if !defined(CONFIG_ARCH_X86_64)
    // Dirty-row tracking for host presentation (issue #394); draw_pixel
    // bounds-checks, direct callers must stay in bounds (terminal paths
    // clip via width()/height()).
    if (y < dirty_y0_)
        dirty_y0_ = y;
    if (y + 1 > dirty_y1_)
        dirty_y1_ = y + 1;
#endif
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters)
uint32_t Framebuffer::get_pixel(uint32_t x, uint32_t y)
// NOLINTEND(bugprone-easily-swappable-parameters)
{
    if (!initialized_ || x >= info_.width || y >= info_.height)
        return 0x000000;
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *fb = reinterpret_cast<const uint8_t *>(
        static_cast<uint64_t>(info_.addr));
    uint32_t bpp_bytes = info_.bpp / 8;
    if (bpp_bytes < 3)
        return 0x000000;
    size_t offset = static_cast<size_t>(y) * info_.pitch +
                    static_cast<size_t>(x) * bpp_bytes;
    uint32_t b = fb[offset + 0];
    uint32_t g = fb[offset + 1];
    uint32_t r = fb[offset + 2];
    return (r << 16) | (g << 8) | b;
}

} // namespace service
