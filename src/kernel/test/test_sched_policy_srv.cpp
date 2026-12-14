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

/// @file test_sched_policy_srv.cpp
/// @brief QE tests for issue #568 (F15 sched-policy server): kernel-side
///        proxy contract - wire layout, SDF row shape, generation-tagged
///        PID cell, snapshot reset, self leg, kernel fallback, target
///        liveness predicates, bounded tombstone ring, epoch bump.
///        Bodies are guarded on CONFIG_SCHED_POLICY_SRV and pass by
///        absence at knob 0; the live end-to-end class is
///        test_sched_policy_live.cpp.

#include <test.hpp>
#include <logger.hpp>
#include <kernel/nexios_config.h>
#include <kernel/task/boot_sdf.hpp>
#include <kernel/task/sched_policy_srv.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include "test_sched_helpers.hpp"
#if CONFIG_SCHED_POLICY_SRV
#include <string.hpp>
#include <kernel/daemon/daemon_mgr.hpp>
#endif

using namespace kernel;

#if CONFIG_SCHED_POLICY_SRV
namespace {

/// @brief Restore the boot-time sched-policy PID cell after a test.
struct PidCellRestore {
    uint64_t saved = 0;
    explicit PidCellRestore() : saved(sched::sched_policy_srv::get_pid()) {}
    ~PidCellRestore() { sched::sched_policy_srv::set_pid(saved); }
};

/// @brief Adopt the boot-spawned sched-policy PD into the proxy PID cell
///        (shm-mgr live pattern: a snapshot_reset() wipe leaves the
///        daemon healthy but unpinned).
bool ensure_sched_policy_serving() {
    for (uint64_t entry_idx = 0; entry_idx < daemon::entry_count();
         ++entry_idx) {
        const daemon::DaemonEntry &entry = daemon::get_entry(entry_idx);
        if (entry.name == nullptr ||
            strcmp(entry.name, "sched-policy") != 0) {
            continue;
        }
        if (entry.pid == 0 || Scheduler::find_task(entry.pid) == nullptr) {
            return false;
        }
        sched::sched_policy_srv::set_pid(entry.pid);
        return sched::sched_policy_srv::alive();
    }
    return false;
}

} // namespace
#endif

// Runmode: kernel
// Testidea: The 48 B wire layout is pinned: requested_mask at 32,
//           granted_mask at 40.
// Input: Compile-time constants of SchedPolicyRpc.
// Expect: size 48, both offsets, wire version 1.
// Depends: sched_policy_srv.hpp wire contract
JARVIS_TEST(sps_wire_layout, "PRE: none | POST: none") {
#if CONFIG_SCHED_POLICY_SRV
    using Rpc = sched::sched_policy_srv::SchedPolicyRpc;
    JARVIS_ASSERT_EQ(48U, static_cast<unsigned>(sizeof(Rpc)));
    JARVIS_ASSERT_EQ(
        32U, static_cast<unsigned>(__builtin_offsetof(Rpc, requested_mask)));
    JARVIS_ASSERT_EQ(
        40U, static_cast<unsigned>(__builtin_offsetof(Rpc, granted_mask)));
    JARVIS_ASSERT_EQ(1U, sched::sched_policy_srv::kSchedPolicyWireVersion);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: The sched-policy SDF row is policy-only with an empty cap set,
//           restartable and fail-safe declared.
// Input: SDF accessors for PdRole::SCHED_POLICY_SRV.
// Expect: zero caps, policy-only, not device-owning, fail-safe bit,
//         role count 20.
// Depends: boot_sdf tables
JARVIS_TEST(sps_row_shape, "PRE: none | POST: none") {
#if CONFIG_SCHED_POLICY_SRV
    sdf::CapSpec caps[4] = {};
    JARVIS_ASSERT_EQ(
        0ULL, sdf::sdf_row(sdf::PdRole::SCHED_POLICY_SRV, caps));
    JARVIS_ASSERT(sdf::sdf_policy_only(sdf::PdRole::SCHED_POLICY_SRV));
    JARVIS_ASSERT(
        sdf::sdf_zero_caps_allowed(sdf::PdRole::SCHED_POLICY_SRV));
    JARVIS_ASSERT(!sdf::pd_owns_device(sdf::PdRole::SCHED_POLICY_SRV));
    uint32_t failsafe_bit = 0;
    JARVIS_ASSERT(sdf::sdf_role_failsafe(sdf::PdRole::SCHED_POLICY_SRV,
                                        failsafe_bit));
    JARVIS_ASSERT_EQ(20ULL, sdf::kPdRoleCount);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: The PID cell is generation-tagged and alive() tracks it.
// Input: PidCellRestore; set to the harness, read back, then clear.
// Expect: echo of id/generation, alive true then false.
// Depends: set_pid/get_pid/get_generation/alive
JARVIS_TEST(sps_pid_cell, "PRE: none | POST: none") {
#if CONFIG_SCHED_POLICY_SRV
    namespace sps = sched::sched_policy_srv;
    PidCellRestore restore;
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    sps::set_pid(cur->id);
    JARVIS_ASSERT_EQ(cur->id, sps::get_pid());
    JARVIS_ASSERT_EQ(cur->generation, sps::get_generation());
    JARVIS_ASSERT(sps::alive());
    sps::set_pid(0);
    JARVIS_ASSERT_EQ(0ULL, sps::get_pid());
    JARVIS_ASSERT(!sps::alive());
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: snapshot_reset clears the proxy to its boot values.
// Input: PidCellRestore; populate the cell and a tombstone, then reset.
// Expect: pid 0, epoch 1, zero counters.
// Depends: snapshot_reset
JARVIS_TEST(sps_snapshot_reset, "PRE: none | POST: none") {
#if CONFIG_SCHED_POLICY_SRV
    namespace sps = sched::sched_policy_srv;
    PidCellRestore restore;
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    sps::set_pid(cur->id);
    sps::note_dead_owner(1, 1);
    sps::snapshot_reset();
    JARVIS_ASSERT_EQ(0ULL, sps::get_pid());
    JARVIS_ASSERT_EQ(1U, sps::epoch());
    JARVIS_ASSERT_EQ(0ULL, sps::stats().tombstone_drops);
    JARVIS_ASSERT_EQ(0ULL, sps::stats().place_rpc);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: is_self is true only when the cell names the caller.
// Input: PidCellRestore; check as the harness, then set the cell to it.
// Expect: false then true.
// Depends: is_self
JARVIS_TEST(sps_self_leg, "PRE: none | POST: none") {
#if CONFIG_SCHED_POLICY_SRV
    namespace sps = sched::sched_policy_srv;
    PidCellRestore restore;
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    JARVIS_ASSERT(!sps::is_self());
    sps::set_pid(cur->id);
    JARVIS_ASSERT(sps::is_self());
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: With no live PD the placement falls back to the kernel
//           mechanism and counts it; the out-mask is untouched.
// Input: PidCellRestore; pid 0, stats_reset, place(target, mask).
// Expect: KERNEL verdict, fallback +1, place_rpc 0, mask_out sentinel.
// Depends: place fallback leg
JARVIS_TEST(sps_place_fallback_no_pd, "PRE: none | POST: none") {
#if CONFIG_SCHED_POLICY_SRV
    namespace sps = sched::sched_policy_srv;
    PidCellRestore restore;
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    sps::set_pid(0);
    sps::stats_reset();
    uint64_t mask_out = 0xA5A5A5A5ULL;
    JARVIS_ASSERT(sps::place(*cur, 0x3ULL, mask_out) ==
                  sps::PlaceVerdict::KERNEL);
    JARVIS_ASSERT_EQ(1ULL, sps::stats().fallback);
    JARVIS_ASSERT_EQ(0ULL, sps::stats().place_rpc);
    JARVIS_ASSERT_EQ(0xA5A5A5A5ULL, mask_out);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: target_live accepts a live task with the matching generation
//           and rejects a generation mismatch (counting it).
// Input: Parked helper; check with its generation, then gen+1.
// Expect: true then false, stale_target +1.
// Depends: target_live generation conjunct
JARVIS_TEST(sps_target_live_generation, "PRE: none | POST: none") {
#if CONFIG_SCHED_POLICY_SRV
    namespace sps = sched::sched_policy_srv;
    uint64_t hid = 0;
    auto *h = TaskControlBlock::create(
        []() {
            for (;;)
                Scheduler::reschedule();
        },
        2, 0);
    JARVIS_ASSERT(h != nullptr);
    hid = h->id;
    Scheduler::add_task(*h);
    JARVIS_ASSERT(hid != 0);
    sps::stats_reset();
    JARVIS_ASSERT(sps::target_live(h, h->generation));
    JARVIS_ASSERT(!sps::target_live(h, h->generation + 1));
    JARVIS_ASSERT_EQ(1ULL, sps::stats().stale_target);
    kernel::test::terminate_and_drain(*h);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: target_live rejects a TERMINATED-but-registered task (state
//           conjunct) and counts it.
// Input: Parked helper terminated without a drain, then checked.
// Expect: false, stale_target +1; drained afterwards.
// Depends: target_live state conjunct
JARVIS_TEST(sps_target_live_state, "PRE: none | POST: none") {
#if CONFIG_SCHED_POLICY_SRV
    namespace sps = sched::sched_policy_srv;
    auto *h = TaskControlBlock::create(
        []() {
            for (;;)
                Scheduler::reschedule();
        },
        2, 0);
    JARVIS_ASSERT(h != nullptr);
    const uint32_t hgen = h->generation;
    Scheduler::add_task(*h);
    sps::stats_reset();
    Scheduler::terminate(*h, 0); // registered, TERMINATED
    JARVIS_ASSERT(!sps::target_live(h, hgen));
    JARVIS_ASSERT_EQ(1ULL, sps::stats().stale_target);
    Scheduler::drain_zombie_list();
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: The tombstone ring is bounded: one record past capacity is
//           dropped and counted exactly once.
// Input: snapshot_reset; note_dead_owner MAX_OWNERS+1 times.
// Expect: tombstone_drops == 1.
// Depends: note_dead_owner, ring bound
JARVIS_TEST(sps_tombstone_ring_bounded, "PRE: none | POST: none") {
#if CONFIG_SCHED_POLICY_SRV
    namespace sps = sched::sched_policy_srv;
    PidCellRestore restore;
    sps::snapshot_reset();
    for (uint32_t i = 0; i < CONFIG_SCHED_POLICY_SRV_MAX_OWNERS + 1; ++i)
        sps::note_dead_owner(i + 1, 1);
    JARVIS_ASSERT_EQ(1ULL, sps::stats().tombstone_drops);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: The dead-owner latch drains: a latched owner record is sent as
//           OWNER_DEAD on the next PLACE (piggyback), counted once.
// Input: ensure_sched_policy_serving(); stats_reset; note_dead_owner(x,1);
//        place(self, 0x1).
// Expect: owner_dead_sent >= 1, no tombstone drop, placement still ADMIT.
// Depends: drain_tombstones piggyback path, stats
JARVIS_TEST(sps_owner_dead_drained, "PRE: none | POST: none") {
#if CONFIG_SCHED_POLICY_SRV
    namespace sps = sched::sched_policy_srv;
    PidCellRestore restore;
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    JARVIS_ASSERT(ensure_sched_policy_serving());
    sps::stats_reset();
    sps::note_dead_owner(0x7FFFFFF0U, 1U);
    uint64_t mask_out = 0;
    JARVIS_ASSERT(sps::place(*cur, 0x1ULL, mask_out) ==
                  sps::PlaceVerdict::ADMIT);
    const sps::PlaceStats st = sps::stats();
    JARVIS_ASSERT(st.owner_dead_sent >= 1);
    JARVIS_ASSERT_EQ(0ULL, st.tombstone_drops);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: A supervisor restart bumps the epoch (server purges on it).
// Input: PidCellRestore; record epoch, on_restart(self).
// Expect: epoch == old + 1.
// Depends: on_restart
JARVIS_TEST(sps_epoch_bump_on_restart, "PRE: none | POST: none") {
#if CONFIG_SCHED_POLICY_SRV
    namespace sps = sched::sched_policy_srv;
    PidCellRestore restore;
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    const uint32_t before = sps::epoch();
    sps::on_restart(cur->id);
    JARVIS_ASSERT_EQ(before + 1, sps::epoch());
    JARVIS_ASSERT_EQ(cur->id, sps::get_pid());
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: A live PD placement goes over the wire: the adopted daemon
//           answers one PLACE RPC and the kernel leg is not used.
// Input: ensure_sched_policy_serving(); stats_reset; place(self, 0x1).
// Expect: place_rpc 1, fallback 0, self_leg 0, ADMIT with mask 0x1.
// Depends: sched-policy PD, PLACE RPC path
JARVIS_TEST(sps_place_live, "PRE: none | POST: none") {
#if CONFIG_SCHED_POLICY_SRV
    namespace sps = sched::sched_policy_srv;
    PidCellRestore restore;
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    JARVIS_ASSERT(ensure_sched_policy_serving());
    sps::stats_reset();
    uint64_t mask_out = 0;
    JARVIS_ASSERT(sps::place(*cur, 0x1ULL, mask_out) ==
                  sps::PlaceVerdict::ADMIT);
    const sps::PlaceStats st = sps::stats();
    JARVIS_ASSERT_EQ(1ULL, st.place_rpc);
    JARVIS_ASSERT_EQ(0ULL, st.fallback);
    JARVIS_ASSERT_EQ(0ULL, st.self_leg);
    JARVIS_ASSERT_EQ(0x1ULL, mask_out);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: The forced-generation seam drives the stale_target conjunct:
//           a live target is refused while the seam is on, and accepted
//           again once it is off.
// Input: FAULT_INJECT build; force_stale_target(true/false).
// Expect: false + stale_target 1 while forced; true afterwards.
// Depends: force_stale_target seam, target_live generation conjunct
JARVIS_TEST(sps_forced_stale_target, "PRE: none | POST: none") {
#if CONFIG_SCHED_POLICY_SRV && CONFIG_SCHED_POLICY_SRV_FAULT_INJECT
    namespace sps = sched::sched_policy_srv;
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    sps::stats_reset();
    sps::force_stale_target(true);
    JARVIS_ASSERT(sps::stale_target_forced());
    JARVIS_ASSERT(!sps::target_live(cur, cur->generation));
    JARVIS_ASSERT_EQ(1ULL, sps::stats().stale_target);
    sps::force_stale_target(false);
    JARVIS_ASSERT(!sps::stale_target_forced());
    JARVIS_ASSERT(sps::target_live(cur, cur->generation));
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: The forced-state seam drives the zombie conjunct: a live
//           target is refused while the seam is on, accepted afterwards.
// Input: FAULT_INJECT build; force_dead_target(true/false).
// Expect: false + stale_target 1 while forced; true afterwards.
// Depends: force_dead_target seam, target_live state conjunct
JARVIS_TEST(sps_forced_dead_target, "PRE: none | POST: none") {
#if CONFIG_SCHED_POLICY_SRV && CONFIG_SCHED_POLICY_SRV_FAULT_INJECT
    namespace sps = sched::sched_policy_srv;
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    sps::stats_reset();
    sps::force_dead_target(true);
    JARVIS_ASSERT(sps::dead_target_forced());
    JARVIS_ASSERT(!sps::target_live(cur, cur->generation));
    JARVIS_ASSERT_EQ(1ULL, sps::stats().stale_target);
    sps::force_dead_target(false);
    JARVIS_ASSERT(!sps::dead_target_forced());
    JARVIS_ASSERT(sps::target_live(cur, cur->generation));
#endif
    JARVIS_TEST_PASS();
}

void register_sched_policy_srv_tests() {
    JARVIS_REGISTER_TEST(sps_wire_layout);
    JARVIS_REGISTER_TEST(sps_row_shape);
    JARVIS_REGISTER_TEST(sps_pid_cell);
    JARVIS_REGISTER_TEST(sps_snapshot_reset);
    JARVIS_REGISTER_TEST(sps_self_leg);
    JARVIS_REGISTER_TEST(sps_place_fallback_no_pd);
    JARVIS_REGISTER_TEST(sps_target_live_generation);
    JARVIS_REGISTER_TEST(sps_target_live_state);
    JARVIS_REGISTER_TEST(sps_tombstone_ring_bounded);
    JARVIS_REGISTER_TEST(sps_owner_dead_drained);
    JARVIS_REGISTER_TEST(sps_epoch_bump_on_restart);
    JARVIS_REGISTER_TEST(sps_place_live);
    JARVIS_REGISTER_TEST(sps_forced_stale_target);
    JARVIS_REGISTER_TEST(sps_forced_dead_target);
}
