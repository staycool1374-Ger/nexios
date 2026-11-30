/*
 * NexIOS RTOS — M5 Supervisor + Fail-Safe Contract Tests (Issues #191, #634)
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

/// @file test_supervisor.cpp
/// @brief M5 supervisor skeleton (#191) + fail-safe declaration (#634)
/// contract tests. The in-kernel supervisor ships at M5; the
/// supervisor PD and the fail-safe payload columns land at M12, so
/// every M12-shaped behavior below stays a PASS stub with pseudocode
/// while every M5 declaration is pinned by a real assertion.

#include <test.hpp>
#include <logger.hpp>
#include <kernel/nexios_config.h>
#include <kernel/task/boot_sdf.hpp>
#include <kernel/task/sdf_errors.hpp>
#include <kernel/daemon/supervisor.hpp>
#if CONFIG_CAP_BROKER
#include <kernel/cap/cap_broker.hpp>
#include <kernel/task/scheduler.hpp>
#endif
#include <kernel/memory/mem_pressure_notify.hpp>
#include <kernel/test/task_ptr.hpp>

using namespace kernel;

// Runmode: kernel
// Testidea: M5 composition close (issue #191, INV-MK-2) — the static
//        description fits the §7.3 system bounds with a restart class
//        and fail-safe contribution per row.
// Input: None (pure description query).
// Expect: sdf_check_composition true + SDF_ERR_OK.
// Depends: sdf_check_composition, SdfError.
JARVIS_TEST(sup_composition_holds, "PRE: none | POST: none") {
    errors::SdfError err = errors::SDF_ERR_OK;
    JARVIS_ASSERT(sdf::sdf_check_composition(err));
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(errors::SDF_ERR_OK),
                     static_cast<uint64_t>(err));
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: M5 row declarations (issue #191) — every composed role
//        carries a restart class and a channel declaration; the
//        SUPERVISOR row declares exactly one DEATH_NOTIFY channel,
//        every other row declares none.
// Input: All kPdRoleCount roles.
// Expect: Class in {Critical, Restartable, Client}; SUPERVISOR has
//         one DEATH_NOTIFY channel, all others zero.
// Depends: sdf_role_restart_class, sdf_role_channels.
JARVIS_TEST(sup_sdf_rows_declared, "PRE: none | POST: none") {
    for (uint64_t r = 0; r < sdf::kPdRoleCount; ++r) {
        const sdf::PdRole role = static_cast<sdf::PdRole>(r);
        const sdf::RestartClass cls = sdf::sdf_role_restart_class(role);
        JARVIS_ASSERT(cls == sdf::RestartClass::Critical ||
                      cls == sdf::RestartClass::Restartable ||
                      cls == sdf::RestartClass::Client);
        sdf::ChannelSpec chans[sdf::kMaxChannelsPerRole] = {};
        const uint64_t n = sdf::sdf_role_channels(role, chans);
        if (role == sdf::PdRole::SUPERVISOR) {
            JARVIS_ASSERT_EQ(1ULL, n);
            JARVIS_ASSERT(chans[0].kind ==
                          sdf::ChannelKind::DEATH_NOTIFY);
        } else {
            JARVIS_ASSERT_EQ(0ULL, n);
        }
    }
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: M5 epoch monotonic (issue #191) — the supervisor epoch
//        starts at 1 and never rewinds across snapshot boundaries.
// Input: None.
// Expect: ON: epoch() >= 1. OFF: epoch() == 0 (no-op inline).
// Depends: supervisor::epoch, snapshot epoch discipline.
JARVIS_TEST(sup_epoch_monotonic, "PRE: none | POST: none") {
#if CONFIG_SUPERVISOR
    JARVIS_ASSERT(supervisor::epoch() >= 1);
#else
    JARVIS_ASSERT_EQ(0ULL, static_cast<uint64_t>(supervisor::epoch()));
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Boundary discipline (issue #640 seam, #191 M5) — the M5
//        supervisor task is live in every test context, while the
//        mem_pressure slot is empty at each test entry (the boundary
//        reset drops the boot claim). A probe registration must
//        therefore succeed; the probe claim is reset before free.
// Input: None (observe entry state + probe register).
// Expect: alive() true (M5 present); probe register true (slot
//         empty); slot empty again after the probe reset.
// Depends: supervisor::alive/epoch, mem_pressure slot +
//         supervisor_snapshot_reset seam.
JARVIS_TEST(sup_slot_empty_after_boundary, "PRE: none | POST: none") {
    JARVIS_ASSERT(supervisor::alive());
#if CONFIG_SUPERVISOR
    JARVIS_ASSERT(supervisor::epoch() >= 1);
#endif
    mem_pressure::clear();
    (void)mem_pressure::take_pending();
    SimpleTaskPtr probe(TaskControlBlock::create([]() {}, 5, 10));
    JARVIS_ASSERT(probe.get() != nullptr);
    JARVIS_ASSERT(mem_pressure::register_supervisor(*probe));
    mem_pressure::supervisor_snapshot_reset();
    mem_pressure::clear();
    (void)mem_pressure::take_pending();
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Policy refresh fails closed with no PD (issue #191,
//        INV-S6/S7 face) — consult denies on an empty cache and the
//        supervisor fill path returns false instead of blocking.
// Input: ON leg: allows + refresh on the live harness task.
// Expect: Both false; no entry installed. OFF leg: symbols absent,
//         PASS by construction.
// Depends: cap_broker consult/refresh (GET_POLICY RPC face).
JARVIS_TEST(sup_refresh_fail_closed, "PRE: none | POST: none") {
#if CONFIG_CAP_BROKER
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    JARVIS_ASSERT(!cap_broker::policy_refresh(cur->id, cur->generation));
    JARVIS_ASSERT(!cap_broker::policy_allows(cur->id, cur->generation,
                                             1U));
#else
    // OFF: consult symbols absent — deny-by-absence; the broker stub
    // face (b2) pins the same contract for the OFF build.
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Fail-safe row declaration (issue #634) — every
//        Critical/Restartable row declares a fail-safe contribution
//        at M5 (the safe-output/quiesce payload columns hang off the
//        returned bit at M12).
// Input: All kPdRoleCount roles.
// Expect: sdf_role_failsafe true with bit == 1 on every role.
// Depends: sdf_role_failsafe, M12 payload marker.
JARVIS_TEST(failsafe_row_declaration, "PRE: none | POST: none") {
    for (uint64_t r = 0; r < sdf::kPdRoleCount; ++r) {
        uint32_t bit = 0;
        JARVIS_ASSERT(
            sdf::sdf_role_failsafe(static_cast<sdf::PdRole>(r), bit));
        JARVIS_ASSERT_EQ(1U, bit);
    }
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Watch-table composition bound (issue #634) — the summed
//        declared death-watch demand fits CONFIG_CAP_MAX_DEATH_WATCHES
//        (same check sdf_check_composition enforces per boot).
// Input: All kPdRoleCount rows via sdf_role_bounds.
// Expect: Sum <= CONFIG_CAP_MAX_DEATH_WATCHES.
// Depends: sdf_role_bounds, declared_watches.
JARVIS_TEST(failsafe_watch_table_bounded, "PRE: none | POST: none") {
    uint64_t sum = 0;
    for (uint64_t r = 0; r < sdf::kPdRoleCount; ++r) {
        const sdf::RowBounds row =
            sdf::sdf_role_bounds(static_cast<sdf::PdRole>(r));
        sum += row.declared_watches;
    }
    JARVIS_ASSERT(sum <=
                  static_cast<uint64_t>(CONFIG_CAP_MAX_DEATH_WATCHES));
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: R-FAILSAFE two-phase drive (issue #634) — on a pressure
//        pulse the supervisor drives the SDF-declared fail-safe rows
//        (safe outputs, quiesce order) then reboots per Q12-A.
// Input: None (supervisor PD + payload columns missing).
// Expect: PASS stub; the drive half stays pinned here until M12.
// Depends: supervisor PD decision, M12 payload columns, Q12-A.
JARVIS_TEST(failsafe_two_phase_drive, "PRE: none | POST: none") {
    /* Pseudocode:
     *   pressure pulse -> supervisor drives declared fail-safe rows
     *   (safe-output set + quiesce order); then Q12-A reboot.
     *
     * NOTE (stub retained): the kernel seam is landed (latch + pulse
     * + record + <=2-tick bound) but the in-tree supervisor is an
     * in-kernel TASK, not a PD, and the fail-safe payload columns
     * are M12 markers with no payload to validate. Fill this stub
     * when M12 lands the payload columns + the supervisor-PD call.
     */
    JARVIS_TEST_PASS();
}

void register_supervisor_tests() {
    Logger::info("Registering supervisor tests");
    JARVIS_REGISTER_TEST(sup_composition_holds);
    JARVIS_REGISTER_TEST(sup_sdf_rows_declared);
    JARVIS_REGISTER_TEST(sup_epoch_monotonic);
    JARVIS_REGISTER_TEST(sup_slot_empty_after_boundary);
    JARVIS_REGISTER_TEST(sup_refresh_fail_closed);
    JARVIS_REGISTER_TEST(failsafe_row_declaration);
    JARVIS_REGISTER_TEST(failsafe_watch_table_bounded);
    JARVIS_REGISTER_TEST(failsafe_two_phase_drive);
}
