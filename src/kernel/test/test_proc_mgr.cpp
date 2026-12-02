/*
 * NexIOS RTOS — proc-mgr PD Tests (Issue #564 Stage E, QE C2)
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

/// @file test_proc_mgr.cpp
/// @brief proc-mgr PD contract tests (issue #564 Stage E, QE C2 sketch).
/// loopback pins the BIND/LOOPBACK seam (oracle-checked markers); the
/// crash_restart + fault_drill legs ride the same funnel and land next.

#include <test.hpp>
#include <logger.hpp>
#include <kernel/nexios_config.h>
#if CONFIG_PROC_MGR
#include <kernel/proc/proc_mgr_proxy.hpp>
#endif
#include <kernel/test/test_sched_helpers.hpp>

using namespace kernel;

// Runmode: kernel
// Testidea: #564 Stage E C2: proc-mgr PD loopback (S6 cmd_procprobe twin) —
// BIND announces, LOOPBACK echoes the probe payload (oracle-checked).
// PD absent: PASS by construction (probes absent, never a hang).
// Input: ON leg: probe_bind, probe_loopback(PROC_PROBE_PAYLOAD).
// Expect: bind 0; loopback 0 + echo match.
// Depends: proc_mgr_proxy probe seam, live proc-mgr PD (debug 1/1).
JARVIS_TEST(proc_mgr_loopback, "PRE: none | POST: none") {
#if CONFIG_PROC_MGR
    JARVIS_ASSERT_EQ(0, kernel::proc::proc_mgr_proxy::proc_mgr_probe_bind());
    uint64_t echo = 0;
    constexpr uint64_t kPayload = 0x50524F43ULL; // 'PROC'
    JARVIS_ASSERT_EQ(0, kernel::proc::proc_mgr_proxy::proc_mgr_probe_loopback(
                            kPayload, &echo));
    JARVIS_ASSERT_EQ(kPayload, echo);
#else
    /* Pseudocode: PD absent => probes unavailable, PASS by absence. */
#endif
    JARVIS_TEST_PASS();
}

void register_proc_mgr_tests() {
    Logger::info("Registering proc_mgr tests");
    JARVIS_REGISTER_TEST(proc_mgr_loopback);
}
