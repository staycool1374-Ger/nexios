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

/// @file apply_gate_vectors.cpp
/// @brief Production validator TU for the single-source apply-gate
///        allowlist (issue #735).  Compile-time only: no boot call, no
///        state, no allocation, no lock, no IRQ-window change.

#include <kernel/arch/apply_gate_vectors.hpp>

static_assert(arch::apply_gate::validate_allowlists(),
              "apply-gate allowlist invalid");

namespace arch {
namespace apply_gate {

/// @brief Compile-time allowlist validation entry point.
/// @return True when the single-source row tables and probes pass.
bool verify_apply_gate_vectors() noexcept {
    constexpr bool ok = validate_allowlists();
    return ok;
}

} // namespace apply_gate
} // namespace arch
