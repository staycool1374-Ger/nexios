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

/// @file bench_path_tracer.cpp
/// @brief Benchmark — path-tracer step overhead (issue #347 Slice E, #362).
///
/// Measures the per-step cost of path_step() (one order-sensitive fold —
/// `chain*K + bit` — into the own-CPU chain) and path_validate(). The issue
/// budget is ~1 cycle/step on hardware; under QEMU TCG (no icount here) the
/// wall is dilated and jittery, so the assertion is a loose upper bound that
/// still catches a runaway (e.g. an accidental allocation or lock).

#include <test.hpp>
#include <logger.hpp>
#include <kernel/arch/timer.hpp>
#include <kernel/core/path_tracer.hpp>
#include "bench_gates.hpp"

using namespace kernel;

namespace {

constexpr size_t kBenchSteps = 100000;

} // namespace

// Runmode: kernel
// Testidea: Per-step fold overhead of the tracer, hard-gated.
// Input: kBenchSteps path_step() calls on the own-CPU chain.
// Expect: mean cycles/step and validate cost each < 100 (the numeric
//         gate bound, hard-asserted here, not just sensed). Numeric
//         bounds are sensors on virtualized x86 (#653), strict
//         elsewhere. TF_BENCH (never a correctness gate).
// Depends: kernel::path_step, arch::Timer::raw_counter (cross-arch;
//         x86 rdtsc / aarch64 cntpct / riscv rdtime — issue #367)
JARVIS_TEST(bench_path_trace_step_overhead, "PRE: none | POST: none") {
    path_reset();

    // Warm-up so the first-call cache miss does not skew the mean.
    for (size_t i = 0; i < 1024; ++i) {
        path_step(1ULL << (i & 63));
    }
    path_reset();

    uint64_t t0 = arch::Timer::raw_counter();
    for (size_t i = 0; i < kBenchSteps; ++i) {
        path_step(1ULL << (i & 63));
    }
    uint64_t step_cycles = arch::Timer::raw_counter() - t0;
    uint64_t step_per = step_cycles / kBenchSteps;
    path_reset();

    t0 = arch::Timer::raw_counter();
    for (size_t i = 0; i < kBenchSteps; ++i) {
        (void)path_validate(0);
    }
    uint64_t val_per = (arch::Timer::raw_counter() - t0) / kBenchSteps;

    Logger::raw_write("[BENCH-PATH] step=");
    Logger::print_dec(step_per);
    Logger::raw_write(" cyc/step validate=");
    Logger::print_dec(val_per);
    Logger::raw_write(" cyc/call\n");

    // Loose bound: the step is one multiply+add + an array index. Even under TCG
    // dilation this must stay far below a context switch. Sensor on
    // virtualized x86 (#653), strict elsewhere. The asserts below mirror
    // the gate bounds as a hard fail-closed check (a runaway such as an
    // accidental allocation or lock blows either mean far past 100).
    test::bench_numeric_gate(step_per < 100, "bench_path_trace_step_overhead",
                       step_per, 100, "653", __FILE__, __LINE__);
    test::bench_numeric_gate(val_per < 100, "bench_path_trace_step_overhead",
                       val_per, 100, "653", __FILE__, __LINE__);
    // Mirror the gate: the same bound is telemetry only on a virtualized
    // x86 guest (#653), so the hard assert cannot bypass the sensor.
    const bool telemetry_only = test::bench_bounds_are_telemetry();
    JARVIS_ASSERT(step_per < 100 || telemetry_only);
    JARVIS_ASSERT(val_per < 100 || telemetry_only);
    path_reset();
    JARVIS_TEST_PASS();
}

void register_bench_path_tracer_tests() {
    JARVIS_REGISTER_TEST_FLAGS(bench_path_trace_step_overhead,
                               kernel::test::TF_BENCH);
}
