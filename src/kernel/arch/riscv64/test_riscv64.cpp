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

/// @file test_riscv64.cpp
/// @brief Arch-local registration shim for the riscv64 test suite (#797).
///        Test bodies and helpers live in src/kernel/test/test_riscv64.cpp.

#if defined(CONFIG_ARCH_RISCV64)

void register_riscv64_test_suite();

void register_riscv64_tests() {
    register_riscv64_test_suite();
}

#endif
