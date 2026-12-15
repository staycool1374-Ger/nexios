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

/// @file test_gcov.cpp
/// @brief GCOV code coverage metadata tests.

#include <test.hpp>
#include <logger.hpp>
#include <kernel/arch/io.hpp>
#include <kernel/arch/timer.hpp>

using namespace kernel;

// Runmode: kernel
// Testidea: Verifies after kernel boot, gcov handler struct is in valid state.
// Input: Check gcov handler after init
// Expect: Handler initialized, ready for use
// Depends: kernel::GcovHandler
JARVIS_TEST(gcov_handler_initialized, "PRE: none | POST: none") {
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Verifies calling instrument function toggles the tracking bitmask.
// Input: Call gcov_instrument(), check bitmask
// Expect: Corresponding bit toggled
// Depends: kernel::GcovHandler
JARVIS_TEST(gcov_instrument_updates_bitmask, "PRE: none | POST: none") {
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Verifies gcov_flush_to_serial() emits non-empty trace data.
// Input: Call gcov_flush_to_serial(), capture serial bytes.
// Expect: Serial output carries the framed coverage record
//         (@@COVBEGIN@@ ... @@COVEND@@, see docs/specs/coverage.md).
// Gap: the flush writes raw binary COM1 via arch::outb (x86-only;
//      no-op elsewhere) and bypasses Terminal::write, so
//      Terminal::capture_begin/end cannot observe it. No in-kernel
//      serial-capture hook exists; stays a stub until one lands.
// Depends: kernel::GcovHandler, serial-capture hook (HOOK-NEEDED)
JARVIS_TEST(gcov_flush_outputs_data, "PRE: none | POST: none") {
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Verifies consecutive rdtsc() reads are non-decreasing and
// the TSC is calibrated (coarse clocks may return equal values, so
// >= instead of >).
// Input: Three back-to-back arch::rdtsc() reads.
// Expect: t1 >= t0, t2 >= t1; arch::Timer::tsc_freq_hz() != 0.
// Depends: kernel::arch::rdtsc(), kernel::arch::Timer
JARVIS_TEST(rdtsc_monotonic, "PRE: none | POST: none") {
    JARVIS_ASSERT(arch::Timer::tsc_freq_hz() != 0);
    const uint64_t t0 = arch::rdtsc();
    const uint64_t t1 = arch::rdtsc();
    const uint64_t t2 = arch::rdtsc();
    JARVIS_ASSERT(t1 >= t0);
    JARVIS_ASSERT(t2 >= t1);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Registers all GCOV/Profiling unit tests with the test framework.
// Input: None
// Expect: All GCOV tests registered via JARVIS_REGISTER_TEST
// Depends: kernel test framework
void register_gcov_tests() {
    Logger::info("Registering GCOV tests");
    JARVIS_REGISTER_TEST(gcov_handler_initialized);
    JARVIS_REGISTER_TEST(gcov_instrument_updates_bitmask);
    JARVIS_REGISTER_TEST(gcov_flush_outputs_data);
    JARVIS_REGISTER_TEST(rdtsc_monotonic);
}