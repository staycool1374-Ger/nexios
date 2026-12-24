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

/// @file test_apply_gate_vectors.cpp
/// @brief QE verification of the single-source INV-DS-11 depth-2 apply
///        allowlist (issue #735): runtime validator, named row membership,
///        non-member denial, and arch constant derivation.

#include <test.hpp>
#include <kernel/arch/apply_gate_vectors.hpp>
#if defined(CONFIG_ARCH_X86_64)
#include <kernel/arch/x86_64/hal/apic.hpp>
#endif

using namespace kernel;
namespace ag = arch::apply_gate;

// Runmode: kernel
// Testidea: runtime validator agrees with the compile-time self-check.
// Input: single-source apply_gate_vectors.def tables.
// Expect: verify_apply_gate_vectors() and validate_allowlists() both true.
// Depends: arch::apply_gate::verify_apply_gate_vectors
JARVIS_TEST(apply_gate_vectors_validator_ok,
            "PRE: none | POST: none") {
    JARVIS_ASSERT(ag::validate_allowlists());
    JARVIS_ASSERT(ag::verify_apply_gate_vectors());
    JARVIS_ASSERT(ag::kX86RowCount > 0);
    JARVIS_ASSERT(ag::kRv64RowCount > 0);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: every named x86_64 row is allowed; vector 0 and non-members
//           (including boundary values and the riscv64 causes) are denied.
// Input: kX86Rows, x86_depth2_apply_allowed().
// Expect: exact membership of {32, 0xE0, 0xE1}; all other probed values false.
// Depends: arch::apply_gate::x86_depth2_apply_allowed
JARVIS_TEST(apply_gate_vectors_x86_allowlist,
            "PRE: none | POST: none") {
    JARVIS_ASSERT_EQ(3ULL, static_cast<uint64_t>(ag::kX86RowCount));
    JARVIS_ASSERT_EQ(32ULL, ag::X86_LEGACY_PIT_VECTOR);
    JARVIS_ASSERT_EQ(0xE0ULL, ag::X86_APIC_TIMER_VECTOR);
    JARVIS_ASSERT_EQ(0xE1ULL, ag::X86_SCHED_APPLY_VECTOR);
    JARVIS_ASSERT_EQ(ag::X86_LEGACY_PIT_VECTOR, ag::kX86Rows[0].value);
    JARVIS_ASSERT_EQ(ag::X86_APIC_TIMER_VECTOR, ag::kX86Rows[1].value);
    JARVIS_ASSERT_EQ(ag::X86_SCHED_APPLY_VECTOR, ag::kX86Rows[2].value);
    for (size_t i = 0; i < ag::kX86RowCount; ++i) {
        JARVIS_ASSERT(ag::x86_depth2_apply_allowed(ag::kX86Rows[i].value));
    }
    JARVIS_ASSERT(!ag::x86_depth2_apply_allowed(0));
    JARVIS_ASSERT(!ag::x86_depth2_apply_allowed(1));
    JARVIS_ASSERT(!ag::x86_depth2_apply_allowed(31));
    JARVIS_ASSERT(!ag::x86_depth2_apply_allowed(33));
    JARVIS_ASSERT(!ag::x86_depth2_apply_allowed(0xDF));
    JARVIS_ASSERT(!ag::x86_depth2_apply_allowed(0xE2));
    JARVIS_ASSERT(!ag::x86_depth2_apply_allowed(ag::X86_VECTOR_MAX));
    JARVIS_ASSERT(!ag::x86_depth2_apply_allowed(ag::X86_VECTOR_MAX + 1));
    // Cross-architecture isolation: riscv64 causes are not x86 vectors here
    // unless numerically identical (RV64_SSIP_CAUSE == 1 is denied on x86).
    JARVIS_ASSERT(!ag::x86_depth2_apply_allowed(ag::RV64_SSIP_CAUSE));
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: every named riscv64 cause is allowed; cause 0 and non-members
//           (including the x86 timer vector) are denied.
// Input: kRv64Rows, rv64_depth2_apply_allowed().
// Expect: exact membership of {5, 1}; all other probed values false.
// Depends: arch::apply_gate::rv64_depth2_apply_allowed
JARVIS_TEST(apply_gate_vectors_rv64_allowlist,
            "PRE: none | POST: none") {
    JARVIS_ASSERT_EQ(2ULL, static_cast<uint64_t>(ag::kRv64RowCount));
    JARVIS_ASSERT_EQ(5ULL, ag::RV64_S_TIMER_CAUSE);
    JARVIS_ASSERT_EQ(1ULL, ag::RV64_SSIP_CAUSE);
    JARVIS_ASSERT_EQ(ag::RV64_S_TIMER_CAUSE, ag::kRv64Rows[0].value);
    JARVIS_ASSERT_EQ(ag::RV64_SSIP_CAUSE, ag::kRv64Rows[1].value);
    for (size_t i = 0; i < ag::kRv64RowCount; ++i) {
        JARVIS_ASSERT(ag::rv64_depth2_apply_allowed(ag::kRv64Rows[i].value));
    }
    JARVIS_ASSERT(!ag::rv64_depth2_apply_allowed(0));
    JARVIS_ASSERT(!ag::rv64_depth2_apply_allowed(2));
    JARVIS_ASSERT(!ag::rv64_depth2_apply_allowed(4));
    JARVIS_ASSERT(!ag::rv64_depth2_apply_allowed(6));
    JARVIS_ASSERT(!ag::rv64_depth2_apply_allowed(32));
    JARVIS_ASSERT(!ag::rv64_depth2_apply_allowed(ag::X86_APIC_TIMER_VECTOR));
    JARVIS_ASSERT(!ag::rv64_depth2_apply_allowed(ag::RV64_CAUSE_MASK));
    JARVIS_ASSERT(!ag::rv64_depth2_apply_allowed(ag::RV64_CAUSE_MASK + 1));
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: architecture HAL constants derive from the single-source .def
//           table; aarch64 has no depth-2 filter (vacuous by construction).
// Input: APIC timer/apply vector constants (x86_64), allowlist tables.
// Expect: named constants equal the single-source values; no drift.
// Depends: arch::apply_gate::X86_*_VECTOR, arch::x86_64::apic
JARVIS_TEST(apply_gate_vectors_arch_constant_parity,
            "PRE: none | POST: none") {
    JARVIS_ASSERT(ag::X86_APIC_TIMER_VECTOR <= ag::X86_VECTOR_MAX);
    JARVIS_ASSERT(ag::X86_SCHED_APPLY_VECTOR <= ag::X86_VECTOR_MAX);
    JARVIS_ASSERT(ag::RV64_S_TIMER_CAUSE <= ag::RV64_CAUSE_MASK);
    JARVIS_ASSERT(ag::RV64_SSIP_CAUSE <= ag::RV64_CAUSE_MASK);
#if defined(CONFIG_ARCH_X86_64)
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(arch::APIC::APIC_TIMER_VECTOR),
                     ag::X86_APIC_TIMER_VECTOR);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(arch::APIC::SCHED_APPLY_VECTOR),
                     ag::X86_SCHED_APPLY_VECTOR);
    JARVIS_ASSERT(ag::x86_depth2_apply_allowed(
        arch::APIC::APIC_TIMER_VECTOR));
    JARVIS_ASSERT(ag::x86_depth2_apply_allowed(
        arch::APIC::SCHED_APPLY_VECTOR));
#endif
    JARVIS_TEST_PASS();
}

void register_apply_gate_vectors_tests() {
    Logger::info("Registering apply-gate vectors tests");
    JARVIS_REGISTER_TEST(apply_gate_vectors_validator_ok);
    JARVIS_REGISTER_TEST(apply_gate_vectors_x86_allowlist);
    JARVIS_REGISTER_TEST(apply_gate_vectors_rv64_allowlist);
    JARVIS_REGISTER_TEST(apply_gate_vectors_arch_constant_parity);
}
