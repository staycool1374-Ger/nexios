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

/// @file test_verdict.hpp
/// @brief Test-verdict sink (issue #476 S1): x86 test-active sync
///        debugcon (0xE9 = qemu_test.py/qemu-file-log.sh serial.log
///        backend), off-x86 serial-pd ring when live else raw UART; plus
///        bounded pre-exit flush/ack before qemu_debug_exit.  Preserves
///        the qemu-test verdict capture contract.  Implementation lives
///        in kernel/log/console_tx.cpp.

#include <types.hpp>

namespace kernel {
namespace log {
namespace test_verdict {

/// @brief Emit one verdict byte through the platform verdict sink.
void putc(char c) noexcept;
/// @brief Emit @p len bytes through the verdict sink.
void write(const char *data, uint64_t len) noexcept;
/// @brief Emit a NUL-terminated string through the verdict sink.
void puts(const char *s) noexcept;
/// @brief Bounded task-context drain/ack before qemu_debug_exit.  Must
///        run with interrupts still enabled (before arch::cli()).
void flush_before_exit() noexcept;

} // namespace test_verdict
} // namespace log
} // namespace kernel
