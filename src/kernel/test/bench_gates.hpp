/*
 * NexIOS RTOS — bench numeric gate helper (issue #653)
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

/// @file bench_gates.hpp
/// @brief Sensor-vs-gate verdict for TCG-skewed numeric legs (#653).
///        Throughput/latency magnitudes are sensors, not gates, on a
///        virtualized x86 guest (warn + pass); they stay strict bounds
///        on bare metal and on every other arch (fail closed).

#pragma once

#include <test.hpp>
#include <logger.hpp>
#if defined(CONFIG_ARCH_X86_64)
#include <kernel/arch/cpuid.hpp>
#endif

namespace kernel {
namespace test {

/// @brief True when wall-clock bench bounds are telemetry only on this
///        run: a virtualized x86 guest (#653).  False (bounds enforced)
///        on bare-metal x86 and on every other arch.  Shared by
///        bench_numeric_gate() and call sites that also hard-assert the
///        same bound, so the sensor decision cannot be bypassed.
inline bool bench_bounds_are_telemetry() {
#if defined(CONFIG_ARCH_X86_64)
    return (arch::cpuid(1).ecx & (1U << 31)) != 0;
#else
    return false;
#endif
}

/// @brief Numeric bound verdict with a virtualization sensor.
/// @param ok True when the measured value is inside the bound.
/// @param leg Test-leg name (recorded + warned, identifies the site).
/// @param measured Observed magnitude (warned, never gated on
///        virtualized x86).
/// @param bound The bare-metal bound.
/// @param issue Issue number owning the park ("653").
/// @param file Call-site file (for the strict-arm failure record).
/// @param line Call-site line (for the strict-arm failure record).
inline void bench_numeric_gate(bool ok, const char *leg, uint64_t measured,
                               uint64_t bound, const char *issue,
                               const char *file, int line) {
    if (ok) {
        Registry::record_success();
        return;
    }
#if defined(CONFIG_ARCH_X86_64)
    if (bench_bounds_are_telemetry()) {
        Logger::warn("%s measured=%lu bound=%lu telemetry only on "
                     "virtualized x86 (#%s)",
                     leg, measured, bound, issue);
        return;
    }
#else
    (void)measured;
    (void)bound;
    (void)issue;
#endif
    Registry::record_failure(file, line, leg);
}

} // namespace test
} // namespace kernel
