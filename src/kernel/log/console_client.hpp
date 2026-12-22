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

/// @file console_client.hpp
/// @brief Console client API (issue #476 S1 minimal sink + S2 full
///        console-PD ring/status/capture client).
///        Implementation lives in kernel/log/console_tx.cpp.
///        Under CONFIG_DRIVER_PD_FB the console/terminal/framebuffer is
///        owned by userspace/console.c on PdRole::FB: text, attributes,
///        geometry, status counters and the capture seam are routed over
///        the tagged BIND_CAP console ring.  With the PD knob off the same
///        API forwards to the in-kernel Terminal/Framebuffer (default-off
///        behavior unchanged).

#include <types.hpp>
#include <kernel/nexios_config.h>

namespace kernel {
namespace console_client {

/// @brief Console ring wire control commands (#476 S2; mirror in
///        userspace/driver_pd.h CONSOLE_CMD_*).  A ring element with
///        len == 0 is a control element whose payload byte 0 is the
///        command; len 1..7 carries 1..7 text bytes.
inline constexpr uint8_t kCmdSetFg = 1;         ///< r,g,b
inline constexpr uint8_t kCmdSetBg = 2;         ///< r,g,b
inline constexpr uint8_t kCmdClear = 3;         ///< clear text grid
inline constexpr uint8_t kCmdCursorVisible = 4; ///< byte1 = 0/1
inline constexpr uint8_t kCmdFbEnabled = 5;     ///< byte1 = 0/1
inline constexpr uint8_t kCmdScroll = 6;        ///< scroll one line
inline constexpr uint8_t kCmdStatusClearL = 7;  ///< reset left text
inline constexpr uint8_t kCmdStatusChunkL = 8;  ///< bytes1..5 left text
inline constexpr uint8_t kCmdStatusClearR = 9;  ///< reset right text
inline constexpr uint8_t kCmdStatusChunkR = 10; ///< bytes1..5 right text
inline constexpr uint8_t kCmdStatusDraw = 11;   ///< draw status bar
inline constexpr uint8_t kCmdSplash = 12;       ///< show boot splash
inline constexpr uint64_t kRingElemSize = 8;

/// @brief Display geometry query (status-page published, or legacy
///        Terminal geometry when the PD knob is off).
struct Geometry {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t pitch = 0;
    uint32_t bpp = 0;
    uint32_t cols = 0;
    uint32_t rows = 0;
};

/// @brief Full console status view (S1 fields + S2 render counters).
struct Status {
    uint64_t tx_bytes = 0;
    uint64_t pending_bytes = 0;
    uint64_t dropped_bytes = 0;
    bool live = false;
    uint64_t rendered_cells = 0;
    uint64_t pass_max_cells = 0;
    uint64_t passes = 0;
    uint64_t rejected = 0;
    uint64_t dropped_full = 0;
    uint64_t mode_w = 0;
    uint64_t mode_h = 0;
    uint64_t pitch = 0;
    uint64_t bpp = 0;
    uint64_t cols = 0;
    uint64_t rows = 0;
    uint64_t cursor_row = 0;
    bool scanout_mapped = false;
    bool status_mapped = false;
    bool ring_mapped = false;
};

/// @brief One-time boot console init (discovers topology and, with the
///        PD knob off, initialises the in-kernel Terminal/Framebuffer).
void init() noexcept;

/// @brief True when a text sink exists (always true: serial fallback).
bool available() noexcept;

/// @brief True when the display/console renderer is available.
bool display_available() noexcept;

/// @brief Backend name ("multiboot2"/"virtio-gpu"/"ramfb"/"none").
const char *backend_name() noexcept;

/// @brief Full text + serial wire sink.  Under PD ownership text also
///        enters the console ring; returns @p len on acceptance.
uint64_t write(const char *data, uint64_t len) noexcept;
uint64_t write(const char *data) noexcept;
void putchar(char c) noexcept;
void puts(const char *s) noexcept;

/// @brief Console-PD ring-only text push (no serial, no capture): packs
///        7 bytes per 8 B element, drops (counted) past a full ring, never
///        blocks.  Returns the number of bytes accepted (0 when unbound or
///        no display).  Used by the driver_pds compatibility surface.
uint64_t ring_write(const char *data, uint64_t len) noexcept;

/// @brief Display-only text sink (no serial, no capture).
void write_fb(const char *s) noexcept;

/// @brief Wire-only text sink (no terminal/framebuffer render): routes
///        through the console_tx deferred lock-free wire path.
void wire_write(const char *data, uint64_t len) noexcept;
void wire_putc(char c) noexcept;

/// @brief Text attributes / screen control.
void set_fg(uint32_t color) noexcept;
void set_bg(uint32_t color) noexcept;
void clear() noexcept;
void scroll() noexcept;
void set_fb_enabled(bool enabled) noexcept;
void set_cursor_visible(bool visible) noexcept;
bool at_line_start() noexcept;

/// @brief Text grid geometry.
uint32_t cols() noexcept;
uint32_t rows() noexcept;
inline constexpr uint32_t STATUS_BAR_ROWS = 2;

/// @brief Persistent status bar (bottom two text rows).
void draw_status_bar(const char *left, const char *right) noexcept;

/// @brief Boot splash screen.
void show_splash() noexcept;

/// @brief Panic-line renderer: with the PD knob off draws the legacy
///        red framebuffer panic; with the PD live emits a bounded raw
///        emergency line only (never blocks on the PD).
void panic_line(const char *msg) noexcept;

/// @brief Lock-free debug/verdict sink: x86 debugcon during test-active
///        sync, serial-pd ring when live, raw UART emergency/boot/dead.
void debug_write(const char *s) noexcept;
void debug_putc(char c) noexcept;

/// @brief Raw emergency sink (panic/boot/PD-dead only, bounded).
void emergency_write(const char *data, uint64_t len) noexcept;

/// @brief Monotonic TX byte sequence for shell prompt-resync.
uint64_t tx_sequence() noexcept;

/// @brief Bounded task-context flush before exit/reset.
void flush_before_exit() noexcept;

/// @brief Full status / geometry query.
bool status(Status &out) noexcept;
bool geometry(Geometry &out) noexcept;

/// @brief Bind/rebind the console PD caps for the current epoch (task
///        context only; idempotent per epoch).  Best-effort warm bind.
bool ensure_bound() noexcept;

/// @brief Lifetime ring epoch-reject counter (shared with the
///        driver_pds::shm_epoch_rejects diagnostics surface).
uint64_t shm_epoch_rejects() noexcept;

/// @brief Capture API (test / shell redirection seam).  Under PD
///        ownership capture stays kernel-side and observes console_client
///        writes; legacy mode forwards to Terminal capture.
void capture_begin(char *buf, size_t size) noexcept;
void capture_end() noexcept;

/// @brief Console-PD test hooks (mirror driver_pds compatibility).
bool test_hold(bool hold) noexcept;
uint64_t test_ring_phys() noexcept;
bool test_pump() noexcept;

/// @name Console async line queue (issue #407 item 2, migrated #476 S2)
///       Bounded prefix-registered line FIFO.  Under the PD knob off
///       this forwards to kernel::console::urc (shared with legacy tests);
///       under PD ownership the bounded queue lives in the console client.
/// @{
inline constexpr size_t kLineMax = 128;
inline constexpr size_t kQueueDepth = 16;
inline constexpr size_t kDrainMaxPerPass = 8;
inline constexpr size_t kMaxPrefixes = 8;
inline constexpr size_t kPrefixMax = 8;
inline constexpr uint8_t kNoPrefix = 0xFF;
enum class AsyncTag : uint8_t {
    Elf = 0,
    Kill = 1,
    Test = 2,
    Exit = 3,
    Count = 4,
};
bool async_emit(AsyncTag tag, const char *line) noexcept;
bool async_pop(char *out, size_t cap) noexcept;
bool async_pending() noexcept;
size_t async_take_dropped() noexcept;
size_t async_dropped_count() noexcept;
size_t async_truncated_count() noexcept;
size_t async_rejected_count() noexcept;
uint8_t async_register_prefix(const char *prefix) noexcept;
void async_seal() noexcept;
bool async_sealed() noexcept;
void async_reset_for_test() noexcept;
/// @}

} // namespace console_client
} // namespace kernel
