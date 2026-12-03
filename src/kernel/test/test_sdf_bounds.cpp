/*
 * NexIOS RTOS — SDF Compose Bounds (M4/F10)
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

/// @file test_sdf_bounds.cpp
/// @brief F10 SDF bound checks (issue #563): sdf::sdf_check_bounds()
///        negatives with specific SdfError returns, plus a positive
///        sweep over all 13 real rows.

#include <test.hpp>
#include <logger.hpp>
#include <kernel/task/boot_sdf.hpp>
#include <kernel/task/sdf_errors.hpp>
#include <kernel/test/test_sched_helpers.hpp>
#include <kernel/log/dmesg.hpp>
#include <kernel/nexios_config.h>
#include <kernel/test/resource_tracker.hpp>

using namespace kernel;

// Runmode: kernel
// Testidea: F10 sdf bounds — the reachable negatives (null specs ->
//        BOUND_EXCEEDED; count max_caps+1 -> ROW_TOO_WIDE, which the
//        check runs first) plus a boundary sweep over all 13 real
//        rows via sdf_role_bounds (max_caps passes, max_caps+1
//        fails).
// Input: Crafted (role, specs, count) tuples + all real rows.
// Expect: BOUND_EXCEEDED / ROW_TOO_WIDE per site; boundary holds
//         on all 13 rows.
// Depends: sdf_check_bounds, sdf_role_bounds, SdfError
//
// Note: OBJECTS_EXCEEDED / CSPACE_EXCEEDED / the two quota
// BOUND_EXCEEDs are unreachable with the baked values: any count
// above object_budget 32 already exceeds max_caps 8 (the
// ROW_TOO_WIDE check runs first), any count above CSLOT 64
// likewise, and the row untyped_quota/death_watches are 0 by
// construction. Same defense-in-depth class as the F4 DEAD/IDLE
// legs. (Was blocked on the boot_sdf testability gap; dev seam
// 1bd83c74d compiles the pure helpers unconditionally. A full
// sdf_row sweep stays ungated-out with the PD tables — the
// boundary sweep here pins the same rows through the lifted
// helpers instead.)
// Pseudocode: null-specs (BOUND_EXCEEDED); count 9 (ROW_TOO_WIDE);
// boundary sweep roles 0..12 (max_caps ok, +1 rejected);
// teardown (none).
JARVIS_TEST(sdf_bounds_reject_over_demand, "PRE: none | POST: none") {
    static uint64_t g_null = 0;
    static uint64_t g_wide = 0;
    static uint64_t g_rows_ok = 0;
    g_null = g_wide = g_rows_ok = 0;

    errors::SdfError err = errors::SDF_ERR_OK;
    // Null specs with nonzero count: BOUND_EXCEEDED.
    const bool null_ok = sdf::sdf_check_bounds(
        sdf::PdRole::SERIAL, nullptr, 1, err);
    g_null = (!null_ok && err == errors::SDF_ERR_BOUND_EXCEEDED) ? 1ULL
                                                                 : 0ULL;
    // Count 9 exceeds max_caps 8: ROW_TOO_WIDE (check runs before the
    // budget/cspace checks, so wider counts land here too).
    sdf::CapSpec wide[9] = {};
    err = errors::SDF_ERR_OK;
    const bool wide_ok = sdf::sdf_check_bounds(
        sdf::PdRole::SERIAL, wide, 9, err);
    g_wide = (!wide_ok && err == errors::SDF_ERR_ROW_TOO_WIDE) ? 1ULL
                                                               : 0ULL;
    // Boundary sweep: every real row admits exactly max_caps and
    // rejects max_caps+1.
    uint64_t ok_rows = 0;
    for (uint64_t r = 0; r < 13; ++r) {
        const sdf::RowBounds row =
            sdf::sdf_role_bounds(static_cast<sdf::PdRole>(r));
        sdf::CapSpec specs[sdf::kMaxCapsPerRole] = {};
        errors::SdfError serr = errors::SDF_ERR_OK;
        const bool at_ok = sdf::sdf_check_bounds(
            static_cast<sdf::PdRole>(r), specs, row.max_caps, serr);
        errors::SdfError serr2 = errors::SDF_ERR_OK;
        const bool over_ok = sdf::sdf_check_bounds(
            static_cast<sdf::PdRole>(r), specs,
            static_cast<uint64_t>(row.max_caps) + 1, serr2);
        if (at_ok && serr == errors::SDF_ERR_OK && !over_ok &&
            serr2 == errors::SDF_ERR_ROW_TOO_WIDE) {
            ++ok_rows;
        }
    }
    g_rows_ok = ok_rows;

    JARVIS_ASSERT_EQ(1ULL, g_null);
    JARVIS_ASSERT_EQ(1ULL, g_wide);
    JARVIS_ASSERT_EQ(13ULL, g_rows_ok);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Fail-safe declaration probe is fail-closed (issue #634): an
//        out-of-enum role answers false AND leaves bit == 0 (pre-#634
//        the false arm left bit == 1, a stale declaration).
// Input: static_cast<PdRole>(sdf::kPdRoleCount) with bit preset to 1.
// Expect: returns false; bit == 0.
// Depends: sdf_role_failsafe.
JARVIS_TEST(failsafe_undeclared_role_fails_closed,
            "PRE: none | POST: none") {
    uint32_t bit = 1;
    const bool ok = sdf::sdf_role_failsafe(
        static_cast<sdf::PdRole>(sdf::kPdRoleCount), bit);
    JARVIS_ASSERT(!ok);
    JARVIS_ASSERT_EQ(0U, bit);
    JARVIS_TEST_PASS();
}

#if CONFIG_DRIVER_PD_SERIAL || CONFIG_DRIVER_PD_KBD ||                        \
    CONFIG_DRIVER_PD_RTC || CONFIG_DRIVER_PD_FB ||                            \
    CONFIG_DRIVER_PD_BLOCK || CONFIG_DRIVER_PD_NET ||                         \
    CONFIG_VFS_SRV || CONFIG_BLOCK_SRV || CONFIG_TERM_SRV ||                  \
    CONFIG_LOG_SRV || CONFIG_CAP_BROKER || CONFIG_WDOG_MON ||                 \
    CONFIG_PROCFS_SRV || CONFIG_PROC_MGR || CONFIG_SERIAL_TX_SHM ||           \
    CONFIG_TIMER_SRV || CONFIG_SYNC_SRV
// Consumed only by the compose drive below (same TU guard); without
// it -Werror=unused-variable fires on all-PD-off builds (#643).
static uint64_t g_fs_refused = 0;
static uint64_t g_fs_slot_seen = 0;
#endif

// Runmode: kernel
// Testidea: Per-row fail-safe refusal (issue #634): composing an
//        undeclared row fails closed — the compose returns false, no
//        (slot, gen) is published, and the refusal emits the TASK+24
//        dmesg marker (the zero-cap path would also refuse, so the
//        TASK+24 emission is what proves the per-row gate ran).
// Input: dispatched fixture task runs sdf_compose(0xFF).
// Expect: compose false; sdf_role_cap(0xFF, 0) false; exactly one new
//         TASK/(BASE+24) ring entry. OFF (compose TU compiled out,
//         e.g. release): PASS by absence, link-clean (#643).
// Depends: sdf_compose, sdf_role_failsafe, sdf_role_cap,
//          DmesgService::instance().for_each.
JARVIS_TEST(failsafe_compose_refuses_undeclared_row,
            "PRE: none | POST: none") {
#if CONFIG_DRIVER_PD_SERIAL || CONFIG_DRIVER_PD_KBD ||                        \
    CONFIG_DRIVER_PD_RTC || CONFIG_DRIVER_PD_FB ||                            \
    CONFIG_DRIVER_PD_BLOCK || CONFIG_DRIVER_PD_NET ||                         \
    CONFIG_VFS_SRV || CONFIG_BLOCK_SRV || CONFIG_TERM_SRV ||                  \
    CONFIG_LOG_SRV || CONFIG_CAP_BROKER || CONFIG_WDOG_MON ||                 \
    CONFIG_PROCFS_SRV || CONFIG_PROC_MGR || CONFIG_SERIAL_TX_SHM ||           \
    CONFIG_TIMER_SRV || CONFIG_SYNC_SRV
    // sdf_compose/sdf_role_cap live in the PD compose TU (boot_sdf.cpp
    // guard, mirrored here): with every PD knob off the references
    // below would not link (#643).
    g_fs_refused = 0;
    g_fs_slot_seen = 0;
    auto &db = log::DmesgService::instance();
    uint64_t before = 0;
    db.for_each([&before](const log::LogEntry &entry) {
        if (entry.subsystem == log::ErrorSubsystem::TASK &&
            entry.error_code == log::kDmesgBase_TASK + 24) {
            ++before;
        }
    });
    auto *task = TaskControlBlock::create(
        []() {
            auto *cur = Scheduler::current_task();
            if (cur == nullptr) {
                Scheduler::terminate(*Scheduler::current_task(), 1);
                return;
            }
            if (!kernel::sdf::sdf_compose(
                    *cur, static_cast<kernel::sdf::PdRole>(0xFF))) {
                g_fs_refused = 1;
            }
            int slot = -1;
            uint32_t gen = 0;
            if (kernel::sdf::sdf_role_cap(
                    static_cast<kernel::sdf::PdRole>(0xFF), 0, slot,
                    gen)) {
                g_fs_slot_seen = 1;
            }
            Scheduler::terminate(*cur, 0);
        },
        11, 10);
    JARVIS_ASSERT(task != nullptr);
    Scheduler::add_task(*task);
    Scheduler::reschedule();
    kernel::test::wait_for_termination_safe(task);
    Scheduler::drain_zombie_list();
    uint64_t after = 0;
    db.for_each([&after](const log::LogEntry &entry) {
        if (entry.subsystem == log::ErrorSubsystem::TASK &&
            entry.error_code == log::kDmesgBase_TASK + 24) {
            ++after;
        }
    });
    JARVIS_ASSERT_EQ(1ULL, g_fs_refused);
    JARVIS_ASSERT_EQ(0ULL, g_fs_slot_seen);
    JARVIS_ASSERT_EQ(before + 1, after);
#else
    // Compose TU compiled out with the PD tables — the undeclared row
    // cannot exist where no rows exist; refusal by absence (#643).
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #655 knob-OFF metadata truthful — the hoisted row query
//        surface compiles in every build and stays true when
//        NEXIOS_SDF_COMPOSE_ENABLED==0: CAP_BROKER (zero-cap by
//        structural rule) reads an empty row, policy-only, and
//        zero-caps-allowed; an out-of-enum role resolves no cap.
// Input: sdf_row(CAP_BROKER) + policy/zero predicates +
//        sdf_role_cap(0xFF).
// Expect: row == 0; policy_only true; zero_allowed true;
//        role_cap(0xFF, 0) false. Unconditional: pure, no knobs.
// Depends: sdf_row/sdf_policy_only/sdf_zero_caps_allowed/
//        sdf_role_cap (hoisted above the compose guard, #655).
JARVIS_TEST(sdf_knoboff_metadata_truthful, "PRE: none | POST: none") {
    sdf::CapSpec specs[sdf::kMaxCapsPerRole] = {};
    JARVIS_ASSERT_EQ(0ULL, sdf::sdf_row(sdf::PdRole::CAP_BROKER, specs));
    JARVIS_ASSERT(sdf::sdf_policy_only(sdf::PdRole::CAP_BROKER));
    JARVIS_ASSERT(sdf::sdf_zero_caps_allowed(sdf::PdRole::CAP_BROKER));
    int cap_slot = -1;
    uint32_t cap_gen = 0;
    JARVIS_ASSERT(!sdf::sdf_role_cap(static_cast<sdf::PdRole>(0xFF), 0,
                                     cap_slot, cap_gen));
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #655 knob-OFF compose fails closed — with no PD/server
//        knob set the mint machinery is compiled out: composing an
//        out-of-enum role and a cap-bearing in-enum role (SERIAL)
//        both return false with nothing installed.
// Input: undispatched fixture task; sdf_compose(0xFF) +
//        sdf_compose(SERIAL); sdf_role_cap sweep over the row.
// Expect: both false; every role_cap(SERIAL, i) false; tracker
//        delta 0. Knob-ON builds: vacuous (mint covered by
//        serial_tx_sdf_compose_shm in drivers).
// Depends: sdf_compose fail-closed #else (issue #655).
JARVIS_TEST(sdf_knoboff_compose_fails_closed, "PRE: none | POST: none") {
#if !(CONFIG_DRIVER_PD_SERIAL || CONFIG_DRIVER_PD_KBD ||                    \
    CONFIG_DRIVER_PD_RTC || CONFIG_DRIVER_PD_FB ||                          \
    CONFIG_DRIVER_PD_BLOCK || CONFIG_DRIVER_PD_NET ||                       \
    CONFIG_VFS_SRV || CONFIG_BLOCK_SRV || CONFIG_TERM_SRV ||                \
    CONFIG_LOG_SRV || CONFIG_CAP_BROKER || CONFIG_WDOG_MON ||               \
    CONFIG_PROCFS_SRV || CONFIG_PROC_MGR || CONFIG_SERIAL_TX_SHM ||         \
    CONFIG_TIMER_SRV || CONFIG_SYNC_SRV)
    auto *task = TaskControlBlock::create([]() {}, 5, 10);
    JARVIS_ASSERT(task != nullptr);
    JARVIS_ASSERT(!sdf::sdf_compose(*task,
                                    static_cast<sdf::PdRole>(0xFF)));
    JARVIS_ASSERT(!sdf::sdf_compose(*task, sdf::PdRole::SERIAL));
    for (uint64_t i = 0; i < sdf::kMaxCapsPerRole; ++i) {
        int slot = -1;
        uint32_t gen = 0;
        JARVIS_ASSERT(!sdf::sdf_role_cap(sdf::PdRole::SERIAL, i, slot,
                                         gen));
    }
    task->cleanup();
    delete task;
#else
    // Knob-ON (debug): the mint machinery composes SERIAL for real
    // (pinned by serial_tx_sdf_compose_shm in drivers); this leg stays
    // vacuous so registration — and counts — stay arch/build-stable.
#endif
    JARVIS_TEST_PASS();
}

void register_sdf_bounds_tests() {
    Logger::info("Registering sdf_bounds tests");
    JARVIS_REGISTER_TEST(sdf_bounds_reject_over_demand);
    JARVIS_REGISTER_TEST(failsafe_undeclared_role_fails_closed);
    JARVIS_REGISTER_TEST(failsafe_compose_refuses_undeclared_row);
    JARVIS_REGISTER_RELEASE_TEST(sdf_knoboff_metadata_truthful);
    JARVIS_REGISTER_RELEASE_TEST(sdf_knoboff_compose_fails_closed);
}
