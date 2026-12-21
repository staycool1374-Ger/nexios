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
/// @brief Console client API (issue #476 S1 minimal text/emergency sink;
///        full console-PD ring/status/capture implementation lands S2).
///        Implementation lives in kernel/log/console_tx.cpp.

#include <types.hpp>

namespace kernel {
namespace console_client {

/// @brief True when a text sink is available.
bool available() noexcept;

/// @brief Minimal text sink (S1: Terminal-backed; S2: console PD ring).
/// @return Bytes accepted (== len).
uint64_t write(const char *data, uint64_t len) noexcept;

/// @brief Wire-only text sink (no terminal/framebuffer render): routes
///        through the console_tx deferred lock-free wire path.
void wire_write(const char *data, uint64_t len) noexcept;
void wire_putc(char c) noexcept;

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

/// @brief Minimal status view (S1; full geometry/status in S2).
struct Status {
    uint64_t tx_bytes = 0;
    uint64_t pending_bytes = 0;
    uint64_t dropped_bytes = 0;
    bool live = false;
};
bool status(Status &out) noexcept;

/// @brief Capture API declared for S1 (S1 forwards to Terminal; S2
///        moves capture to the console PD seam).
void capture_begin(char *buf, size_t size) noexcept;
void capture_end() noexcept;

} // namespace console_client
} // namespace kernel
