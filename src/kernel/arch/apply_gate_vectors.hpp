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

/// @file apply_gate_vectors.hpp
/// @brief C++ binding and compile-time validator for the INV-DS-11
///        deferred-switch epilogue depth-2 apply allowlist (issue #735).
///        Single authored source: src/kernel/arch/apply_gate_vectors.def.
///        Consumers: this header, tools/meson/gen_apply_gate_vectors.py
///        (asm .inc generation), x86_64 isr_stubs.asm and riscv64
///        syscall_entry.S.  aarch64 is vacuous (nesting depth identically
///        0, INV-NEST-2/INV-DEPTH-6, vectors.S:360-370 apply_epilogue=0).
///        Docs mirror: docs/specs/irq-preemption-contract.md section 4.
///        Values may only change with cross-arch review (#722/#735).

#include <types.hpp>

namespace arch {
namespace apply_gate {

/// @brief x86_64 vector width bound (imm8/uint8); mirrors generator.
static constexpr uint64_t X86_VECTOR_MAX = 0xFF;
/// @brief riscv64 cause mask width (mirrors asm `andi t0, t0, 0x7ff`).
static constexpr uint64_t RV64_CAUSE_MASK = 0x7FF;

// Pass 1: named constants from the single-source .def table.
#define X86_APPLY_GATE_VECTOR(name, value)                                     \
    static constexpr uint64_t X86_##name##_VECTOR = (value);
#define RV64_APPLY_GATE_CAUSE(name, value)                                     \
    static constexpr uint64_t RV64_##name##_CAUSE = (value);
#include <kernel/arch/apply_gate_vectors.def>
#undef X86_APPLY_GATE_VECTOR
#undef RV64_APPLY_GATE_CAUSE

/// @brief One depth-2 apply-gate allowlist entry.
struct AllowGateRow {
    uint64_t value;  ///< Raw x86_64 vector or riscv64 cause code.
    const char *name; ///< Row name from apply_gate_vectors.def.
};

// Pass 2: x86_64 row table.
#define X86_APPLY_GATE_VECTOR(name, value) { (value), #name },
#define RV64_APPLY_GATE_CAUSE(name, value)
static constexpr AllowGateRow kX86Rows[] = {
#include <kernel/arch/apply_gate_vectors.def>
};
#undef X86_APPLY_GATE_VECTOR
#undef RV64_APPLY_GATE_CAUSE

// Pass 3: riscv64 row table.
#define X86_APPLY_GATE_VECTOR(name, value)
#define RV64_APPLY_GATE_CAUSE(name, value) { (value), #name },
static constexpr AllowGateRow kRv64Rows[] = {
#include <kernel/arch/apply_gate_vectors.def>
};
#undef X86_APPLY_GATE_VECTOR
#undef RV64_APPLY_GATE_CAUSE

/// @brief Number of x86_64 depth-2 allowlist rows.
static constexpr size_t kX86RowCount =
    sizeof(kX86Rows) / sizeof(kX86Rows[0]);
/// @brief Number of riscv64 depth-2 allowlist rows.
static constexpr size_t kRv64RowCount =
    sizeof(kRv64Rows) / sizeof(kRv64Rows[0]);

/// @brief Whether x86_64 @p vector may apply at depth 2 (vector 0 denied).
/// @param vector Interrupt vector from the trap frame.
/// @return True when the vector is in the single-source allowlist.
constexpr bool x86_depth2_apply_allowed(uint64_t vector) noexcept {
    for (size_t i = 0; i < kX86RowCount; ++i) {
        if (kX86Rows[i].value == vector) {
            return true;
        }
    }
    return false;
}

/// @brief Whether riscv64 @p cause may apply at depth 2 (cause 0 denied).
/// @param cause Exception cause code from scause[62:0].
/// @return True when the cause is in the single-source allowlist.
constexpr bool rv64_depth2_apply_allowed(uint64_t cause) noexcept {
    for (size_t i = 0; i < kRv64RowCount; ++i) {
        if (kRv64Rows[i].value == cause) {
            return true;
        }
    }
    return false;
}

/// @brief Compile-time self-check of both allowlist row tables.
/// @return True when bounds, uniqueness, membership and non-member probe
///         all pass for both architectures.
constexpr bool validate_allowlists() noexcept {
    if (kX86RowCount == 0 || kX86RowCount >= X86_VECTOR_MAX) {
        return false;
    }
    if (kRv64RowCount == 0 || kRv64RowCount >= RV64_CAUSE_MASK) {
        return false;
    }
    if (x86_depth2_apply_allowed(0) || rv64_depth2_apply_allowed(0)) {
        return false;
    }
    for (size_t i = 0; i < kX86RowCount; ++i) {
        const uint64_t v = kX86Rows[i].value;
        if (v == 0 || v > X86_VECTOR_MAX || !x86_depth2_apply_allowed(v)) {
            return false;
        }
        for (size_t j = i + 1; j < kX86RowCount; ++j) {
            if (kX86Rows[j].value == v) {
                return false;
            }
        }
    }
    for (size_t i = 0; i < kRv64RowCount; ++i) {
        const uint64_t v = kRv64Rows[i].value;
        if (v == 0 || v > RV64_CAUSE_MASK ||
            !rv64_depth2_apply_allowed(v)) {
            return false;
        }
        for (size_t j = i + 1; j < kRv64RowCount; ++j) {
            if (kRv64Rows[j].value == v) {
                return false;
            }
        }
    }
    // Non-member probe: first in-range value not in each table must be
    // denied (row_count < bound guarantees one exists).
    bool x86_probe = false;
    for (uint64_t v = 1; v <= X86_VECTOR_MAX; ++v) {
        if (!x86_depth2_apply_allowed(v)) {
            x86_probe = true;
            break;
        }
    }
    bool rv64_probe = false;
    for (uint64_t v = 1; v <= RV64_CAUSE_MASK; ++v) {
        if (!rv64_depth2_apply_allowed(v)) {
            rv64_probe = true;
            break;
        }
    }
    return x86_probe && rv64_probe;
}

static_assert(validate_allowlists(), "apply-gate allowlist invalid");

/// @brief Runtime-facing validator entry point (returns compile-time check).
/// @return True when the single-source allowlist tables validate.
bool verify_apply_gate_vectors() noexcept;

} // namespace apply_gate
} // namespace arch
