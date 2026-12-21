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

/// @file input_clients.hpp
/// @brief Single canonical input client path (issue #476 S1): serial RX
///        ring via serial_client plus keyboard input (kbd-pd input ring
///        under KBD PD ownership; legacy direct/iocd path when KBD PD is
///        off).  Implementation lives in kernel/input/serial_input.cpp.

#include <types.hpp>

namespace kernel {
namespace input_clients {

/// @brief Pump serial RX (bounded) and ensure the KBD PD channel is bound
///        when the KBD PD owns the device (task context only).
size_t pump() noexcept;

/// @brief Canonical input pop: serial decoded ring first, then keyboard.
bool pop(char &out) noexcept;

/// @brief Keyboard-only pop (kbd-pd input ring when owned; legacy path
///        otherwise).  Used by /dev/kbd and devfs reads.
bool kbd_pop(char &out) noexcept;

/// @brief Flush/drain both serial decoder state and keyboard input.
void flush() noexcept;

} // namespace input_clients
} // namespace kernel
