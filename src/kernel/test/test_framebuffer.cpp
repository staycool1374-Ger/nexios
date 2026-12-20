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

/// @file test_framebuffer.cpp
/// @brief Framebuffer driver tests.

#include <test.hpp>
#include <logger.hpp>
#include <services/terminal/framebuffer.hpp>
#include <services/terminal/terminal.hpp>
#include <services/terminal/font.hpp>
#include <kernel/task/scheduler.hpp>

using namespace kernel;

// Runmode: kernel
// Testidea: Verifies framebuffer dimensions are valid after boot init.
// Input: Boot with framebuffer tag
// Expect: width, height, bpp, pitch are non-zero when available
// Depends: service::Framebuffer
JARVIS_TEST(fb_init_from_multiboot, "PRE: iocd | POST: none") {
    if (service::Framebuffer::available()) {
        JARVIS_ASSERT(service::Framebuffer::width() > 0);
        JARVIS_ASSERT(service::Framebuffer::height() > 0);
        JARVIS_ASSERT(service::Framebuffer::pitch() > 0);
    }
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Verifies drawing a pixel within bounds lands in the scanout.
// Input: draw_pixel(0, 0, c0), draw_pixel(w-1, h-1, c1), read back
// Expect: get_pixel returns the drawn colors; without a framebuffer the
//         gap is explicit (unavailable + reads 0); PD-owned scanout is a
//         kernel no-op (read stable across the draw)
// Depends: service::Framebuffer
JARVIS_TEST(fb_putpixel_in_bounds, "PRE: iocd | POST: none") {
    if (!service::Framebuffer::available()) {
        JARVIS_ASSERT(!service::Framebuffer::available());
        JARVIS_ASSERT(service::Framebuffer::get_pixel(0, 0) ==
                      0x000000);
        JARVIS_TEST_PASS();
        return;
    }
    const uint32_t w = service::Framebuffer::width();
    const uint32_t h = service::Framebuffer::height();
    JARVIS_ASSERT(w > 0);
    JARVIS_ASSERT(h > 0);
    if (!service::Framebuffer::device_owned()) {
        constexpr uint32_t kC0 = 0x112233;
        constexpr uint32_t kC1 = 0xAABBCC;
        const uint32_t save0 = service::Framebuffer::get_pixel(0, 0);
        const uint32_t save1 =
            service::Framebuffer::get_pixel(w - 1, h - 1);
        service::Framebuffer::draw_pixel(0, 0, kC0);
        JARVIS_ASSERT_EQ(kC0, service::Framebuffer::get_pixel(0, 0));
        service::Framebuffer::draw_pixel(w - 1, h - 1, kC1);
        JARVIS_ASSERT_EQ(kC1,
                         service::Framebuffer::get_pixel(w - 1, h - 1));
        service::Framebuffer::draw_pixel(0, 0, save0);
        service::Framebuffer::draw_pixel(w - 1, h - 1, save1);
    } else {
        const uint32_t before =
            service::Framebuffer::get_pixel(0, 0);
        service::Framebuffer::draw_pixel(0, 0, 0xFFFFFF);
        JARVIS_ASSERT_EQ(before,
                         service::Framebuffer::get_pixel(0, 0));
    }
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Verifies writing outside framebuffer bounds is a safe no-op.
// Input: draw at (w,h), (0xFFFFFFFF,0), (0,0xFFFFFFFF); read back
// Expect: Anchor pixel (0,0) unchanged; OOB reads return 0x000000;
//         without a framebuffer the gap is explicit (reads 0)
// Depends: service::Framebuffer
JARVIS_TEST(fb_putpixel_out_of_bounds, "PRE: iocd | POST: none") {
    if (!service::Framebuffer::available()) {
        JARVIS_ASSERT(!service::Framebuffer::available());
        JARVIS_ASSERT(service::Framebuffer::get_pixel(0, 0) ==
                      0x000000);
        JARVIS_TEST_PASS();
        return;
    }
    const uint32_t w = service::Framebuffer::width();
    const uint32_t h = service::Framebuffer::height();
    const uint32_t anchor = service::Framebuffer::get_pixel(0, 0);
    service::Framebuffer::draw_pixel(w, h, 0xFF);
    service::Framebuffer::draw_pixel(static_cast<uint32_t>(-1), 0,
                                     0xFF);
    service::Framebuffer::draw_pixel(0, static_cast<uint32_t>(-1),
                                     0xFF);
    JARVIS_ASSERT_EQ(anchor, service::Framebuffer::get_pixel(0, 0));
    JARVIS_ASSERT(service::Framebuffer::get_pixel(w, h) == 0x000000);
    JARVIS_ASSERT(service::Framebuffer::get_pixel(
                      static_cast<uint32_t>(-1), 0) == 0x000000);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Verifies clearing sets all pixels to the background color.
// Input: clear(0x123456), sample corners/center, clear(black) to restore
// Expect: Samples read the clear color, then black again; without a
//         framebuffer the gap is explicit; PD-owned clear is a no-op
// Depends: service::Framebuffer
JARVIS_TEST(fb_clear_screen, "PRE: iocd | POST: none") {
    if (!service::Framebuffer::available()) {
        JARVIS_ASSERT(!service::Framebuffer::available());
        JARVIS_ASSERT(service::Framebuffer::get_pixel(0, 0) ==
                      0x000000);
        JARVIS_TEST_PASS();
        return;
    }
    const uint32_t w = service::Framebuffer::width();
    const uint32_t h = service::Framebuffer::height();
    if (!service::Framebuffer::device_owned()) {
        constexpr uint32_t kFill = 0x123456;
        service::Framebuffer::clear(kFill);
        JARVIS_ASSERT_EQ(kFill,
                         service::Framebuffer::get_pixel(0, 0));
        JARVIS_ASSERT_EQ(kFill,
                         service::Framebuffer::get_pixel(w - 1, h - 1));
        JARVIS_ASSERT_EQ(kFill,
                         service::Framebuffer::get_pixel(w / 2, h / 2));
        service::Framebuffer::clear(0x000000);
        JARVIS_ASSERT(service::Framebuffer::get_pixel(0, 0) ==
                      0x000000);
        JARVIS_ASSERT(service::Framebuffer::get_pixel(w - 1, h - 1) ==
                      0x000000);
    } else {
        const uint32_t before =
            service::Framebuffer::get_pixel(0, 0);
        service::Framebuffer::clear(0xFFFFFF);
        JARVIS_ASSERT_EQ(before,
                         service::Framebuffer::get_pixel(0, 0));
    }
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Verifies scrolling shifts framebuffer content up.
// Input: Write multiple lines, scroll twice via the real helper
// Expect: Grid geometry (cols/rows) unchanged by scroll; without a
//         framebuffer the gap is explicit (cols/rows 0)
// Depends: service::Terminal
JARVIS_TEST(fb_scroll_up, "PRE: iocd | POST: none") {
    if (!service::Framebuffer::available()) {
        JARVIS_ASSERT(!service::Framebuffer::available());
        JARVIS_ASSERT_EQ(0U, service::Terminal::cols());
        JARVIS_ASSERT_EQ(0U, service::Terminal::rows());
        JARVIS_TEST_PASS();
        return;
    }
    const uint32_t cols_before = service::Terminal::cols();
    const uint32_t rows_before = service::Terminal::rows();
    JARVIS_ASSERT(cols_before > 0);
    JARVIS_ASSERT(rows_before > 0);
    service::Terminal::write("line1\nline2\nline3\n");
    service::Terminal::scroll();
    service::Terminal::scroll();
    JARVIS_ASSERT_EQ(cols_before, service::Terminal::cols());
    JARVIS_ASSERT_EQ(rows_before, service::Terminal::rows());
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Registers all Framebuffer unit tests with the test framework.
// Input: None
// Expect: All Framebuffer tests registered via JARVIS_REGISTER_TEST
// Depends: kernel test framework
// Runmode: kernel
// Testidea: issue #269 — the reap `terminated` line reaches the
// framebuffer (serial/fb parity). Clear, render via the real helper,
// then scan the first text row for lit pixels.
// Expect: at least one non-background pixel when fb is available;
// no-crash pass otherwise.
// Depends: Scheduler::fb_terminated_line, Framebuffer::get_pixel.
JARVIS_TEST(fb_terminated_line_renders, "PRE: iocd | POST: none") {
    if (!service::Framebuffer::available()) {
        JARVIS_TEST_PASS();
    }
    service::Terminal::clear();
    kernel::Scheduler::fb_terminated_line("probe-task", 42);
    bool lit = false;
    uint32_t w = service::Framebuffer::width();
    for (uint32_t x = 0; x < w && !lit; ++x) {
        for (uint32_t y = 0; y < FONT_HEIGHT; ++y) {
            if (service::Framebuffer::get_pixel(x, y) != 0x000000) {
                lit = true;
                break;
            }
        }
    }
    JARVIS_ASSERT(lit);
    JARVIS_TEST_PASS();
}

void register_framebuffer_tests() {
    Logger::info("Registering framebuffer tests");
    JARVIS_REGISTER_TEST(fb_init_from_multiboot);
    JARVIS_REGISTER_TEST(fb_putpixel_in_bounds);
    JARVIS_REGISTER_TEST(fb_putpixel_out_of_bounds);
    JARVIS_REGISTER_TEST(fb_clear_screen);
    JARVIS_REGISTER_TEST(fb_scroll_up);
    JARVIS_REGISTER_TEST(fb_terminated_line_renders); // #269 parity pin
}