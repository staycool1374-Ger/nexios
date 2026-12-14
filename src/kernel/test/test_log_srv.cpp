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

/// @file test_log_srv.cpp
/// @brief QE tests for issue #569 (log-srv completion): kernel-side proxy
///        contract - 64 B structured wire, SDF row shape, PID cell,
///        snapshot reset, self leg (bool + counter), kernel fallback,
///        bounded tombstone ring, epoch bump, stats reset. Bodies are
///        guarded on CONFIG_LOG_SRV and pass by absence at knob 0; the
///        live end-to-end class is test_log_srv_live.cpp.

#include <test.hpp>
#include <logger.hpp>
#include <kernel/nexios_config.h>
#include <kernel/log/log_srv.hpp>
#include <kernel/task/boot_sdf.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#if CONFIG_LOG_SRV
#include <string.hpp>
#include <kernel/daemon/daemon_mgr.hpp>
#endif

using namespace kernel;

#if CONFIG_LOG_SRV
namespace {

/// @brief Restore the boot-time log-srv PID cell after a test.
struct LogPidCellRestore {
    uint64_t saved = 0;
    explicit LogPidCellRestore() : saved(log_srv::get_log_srv_pid()) {}
    ~LogPidCellRestore() { log_srv::set_log_srv_pid(saved); }
};

/// @brief Adopt the boot-spawned log-srv PD into the proxy PID cell
///        (shm-mgr live pattern: a snapshot_reset() wipe leaves the
///        daemon healthy but unpinned).
bool ensure_log_serving() {
    for (uint64_t entry_idx = 0; entry_idx < daemon::entry_count();
         ++entry_idx) {
        const daemon::DaemonEntry &entry = daemon::get_entry(entry_idx);
        if (entry.name == nullptr || strcmp(entry.name, "log-srv") != 0) {
            continue;
        }
        if (entry.pid == 0 || Scheduler::find_task(entry.pid) == nullptr) {
            return false;
        }
        log_srv::set_log_srv_pid(entry.pid);
        return log_srv::log_srv_alive();
    }
    return false;
}

} // namespace
#endif

// Runmode: kernel
// Testidea: The 64 B structured-record wire is pinned: arg0@20,
//           err_code@24, op@30, text@36, 28 B chunks x4, version 2.
// Input: Compile-time constants of LogRpc.
// Expect: every pinned value holds.
// Depends: log_srv.hpp wire contract
JARVIS_TEST(lgs_wire_layout, "PRE: none | POST: none") {
#if CONFIG_LOG_SRV
    JARVIS_ASSERT_EQ(64U,
                     static_cast<unsigned>(sizeof(log_srv::LogRpc)));
    JARVIS_ASSERT_EQ(
        20U, static_cast<unsigned>(
                 __builtin_offsetof(log_srv::LogRpc, arg0)));
    JARVIS_ASSERT_EQ(
        24U, static_cast<unsigned>(
                 __builtin_offsetof(log_srv::LogRpc, err_code)));
    JARVIS_ASSERT_EQ(
        30U, static_cast<unsigned>(__builtin_offsetof(log_srv::LogRpc, op)));
    JARVIS_ASSERT_EQ(
        36U,
        static_cast<unsigned>(__builtin_offsetof(log_srv::LogRpc, text)));
    JARVIS_ASSERT_EQ(28U, log_srv::kLogTextChunkBytes);
    JARVIS_ASSERT_EQ(4U, log_srv::kLogRecordChunks);
    JARVIS_ASSERT_EQ(2U, log_srv::kLogSrvWireVersion);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: The log PD's SDF row is policy-only with an empty cap set and
//           a fail-safe declaration.
// Input: SDF accessors for PdRole::LOG_SRV.
// Expect: zero caps, policy-only, not device-owning, fail-safe bit.
// Depends: boot_sdf tables
JARVIS_TEST(lgs_row_shape, "PRE: none | POST: none") {
#if CONFIG_LOG_SRV
    sdf::CapSpec caps[4] = {};
    JARVIS_ASSERT_EQ(0ULL, sdf::sdf_row(sdf::PdRole::LOG_SRV, caps));
    JARVIS_ASSERT(sdf::sdf_policy_only(sdf::PdRole::LOG_SRV));
    JARVIS_ASSERT(sdf::sdf_zero_caps_allowed(sdf::PdRole::LOG_SRV));
    JARVIS_ASSERT(!sdf::pd_owns_device(sdf::PdRole::LOG_SRV));
    uint32_t failsafe_bit = 0;
    JARVIS_ASSERT(sdf::sdf_role_failsafe(sdf::PdRole::LOG_SRV, failsafe_bit));
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: The PID cell is generation-tagged and alive() tracks it.
// Input: LogPidCellRestore; set to the harness, read back, clear.
// Expect: echo of id/generation, alive true then false.
// Depends: set_log_srv_pid/get_log_srv_pid/get_log_srv_generation/alive
JARVIS_TEST(lgs_pid_cell, "PRE: none | POST: none") {
#if CONFIG_LOG_SRV
    LogPidCellRestore restore;
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    log_srv::set_log_srv_pid(cur->id);
    JARVIS_ASSERT_EQ(cur->id, log_srv::get_log_srv_pid());
    JARVIS_ASSERT_EQ(cur->generation, log_srv::get_log_srv_generation());
    JARVIS_ASSERT(log_srv::log_srv_alive());
    log_srv::set_log_srv_pid(0);
    JARVIS_ASSERT_EQ(0ULL, log_srv::get_log_srv_pid());
    JARVIS_ASSERT(!log_srv::log_srv_alive());
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: snapshot_reset clears the proxy to its boot values.
// Input: LogPidCellRestore; populate the cell + a tombstone, then reset.
// Expect: pid 0, zero counters.
// Depends: snapshot_reset
JARVIS_TEST(lgs_snapshot_reset, "PRE: none | POST: none") {
#if CONFIG_LOG_SRV
    LogPidCellRestore restore;
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    log_srv::set_log_srv_pid(cur->id);
    log_srv::log_srv_note_dead_owner(1, 1);
    log_srv::snapshot_reset();
    JARVIS_ASSERT_EQ(0ULL, log_srv::get_log_srv_pid());
    JARVIS_ASSERT_EQ(0ULL, log_srv::stats().tombstone_drops);
    JARVIS_ASSERT_EQ(0ULL, log_srv::stats().read_rpc);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: is_self is true only when the cell names the caller.
// Input: LogPidCellRestore; check as harness, then set the cell to it.
// Expect: false then true.
// Depends: is_self
JARVIS_TEST(lgs_self_leg, "PRE: none | POST: none") {
#if CONFIG_LOG_SRV
    LogPidCellRestore restore;
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    JARVIS_ASSERT(!log_srv::is_self());
    log_srv::set_log_srv_pid(cur->id);
    JARVIS_ASSERT(log_srv::is_self());
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: The PD's own read never RPCs itself: self_leg counts, the
//           kernel leg serves it.
// Input: LogPidCellRestore; cell = harness, stats_reset, admit_read(64).
// Expect: KERNEL verdict, self_leg +1, read_rpc 0.
// Depends: admit_read self-leg branch
JARVIS_TEST(lgs_self_leg_counted, "PRE: none | POST: none") {
#if CONFIG_LOG_SRV
    LogPidCellRestore restore;
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    log_srv::set_log_srv_pid(cur->id);
    log_srv::stats_reset();
    uint64_t admitted = 0;
    JARVIS_ASSERT(log_srv::admit_read(64, admitted) ==
                  log_srv::LogVerdict::KERNEL);
    JARVIS_ASSERT_EQ(1ULL, log_srv::stats().self_leg);
    JARVIS_ASSERT_EQ(0ULL, log_srv::stats().read_rpc);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: With no live PD the read falls back to the kernel ring leg
//           and counts it; the admitted out-param is untouched.
// Input: LogPidCellRestore; pid 0, stats_reset, admit_read(64).
// Expect: KERNEL verdict, fallback +1, read_rpc 0, sentinel intact.
// Depends: admit_read fallback leg
JARVIS_TEST(lgs_admit_read_fallback_no_pd, "PRE: none | POST: none") {
#if CONFIG_LOG_SRV
    LogPidCellRestore restore;
    log_srv::set_log_srv_pid(0);
    log_srv::stats_reset();
    uint64_t admitted = 0xA5A5A5A5ULL;
    JARVIS_ASSERT(log_srv::admit_read(64, admitted) ==
                  log_srv::LogVerdict::KERNEL);
    JARVIS_ASSERT_EQ(1ULL, log_srv::stats().fallback);
    JARVIS_ASSERT_EQ(0ULL, log_srv::stats().read_rpc);
    JARVIS_ASSERT_EQ(0xA5A5A5A5ULL, admitted);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: The tombstone ring is bounded: one record past capacity is
//           dropped and counted exactly once.
// Input: snapshot_reset; note_dead_owner MAX_OWNERS+1 times.
// Expect: tombstone_drops == 1.
// Depends: log_srv_note_dead_owner, ring bound
JARVIS_TEST(lgs_tombstone_ring_bounded, "PRE: none | POST: none") {
#if CONFIG_LOG_SRV
    LogPidCellRestore restore;
    log_srv::snapshot_reset();
    for (uint32_t i = 0; i < CONFIG_LOG_SRV_MAX_OWNERS + 1; ++i)
        log_srv::log_srv_note_dead_owner(i + 1, 1);
    JARVIS_ASSERT_EQ(1ULL, log_srv::stats().tombstone_drops);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: A supervisor restart bumps the epoch and adopts the new pid.
// Input: LogPidCellRestore; record epoch, log_srv_on_restart(self).
// Expect: epoch == old + 1, pid == self.
// Depends: log_srv_on_restart
JARVIS_TEST(lgs_epoch_bump_on_restart, "PRE: none | POST: none") {
#if CONFIG_LOG_SRV
    LogPidCellRestore restore;
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    const uint32_t before = log_srv::log_srv_epoch();
    log_srv::log_srv_on_restart(cur->id);
    JARVIS_ASSERT_EQ(before + 1, log_srv::log_srv_epoch());
    JARVIS_ASSERT_EQ(cur->id, log_srv::get_log_srv_pid());
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: stats_reset zeroes every evidence counter.
// Input: LogPidCellRestore; pid 0, one fallback read, stats_reset.
// Expect: fallback back to 0.
// Depends: stats/stats_reset
JARVIS_TEST(lgs_stats_reset, "PRE: none | POST: none") {
#if CONFIG_LOG_SRV
    LogPidCellRestore restore;
    log_srv::set_log_srv_pid(0);
    uint64_t admitted = 0;
    (void)log_srv::admit_read(64, admitted);
    JARVIS_ASSERT_EQ(1ULL, log_srv::stats().fallback);
    log_srv::stats_reset();
    JARVIS_ASSERT_EQ(0ULL, log_srv::stats().fallback);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: A live PD read verdict goes over the wire: the adopted
//           daemon answers one KLOG_VERDICT RPC, kernel leg not used.
// Input: ensure_log_serving(); stats_reset; admit_read(64).
// Expect: read_rpc 1, fallback 0, self_leg 0, verdict not DENY.
// Depends: log-srv PD, KLOG_VERDICT RPC path
JARVIS_TEST(lgs_admit_read_live, "PRE: none | POST: none") {
#if CONFIG_LOG_SRV
    LogPidCellRestore restore;
    JARVIS_ASSERT(ensure_log_serving());
    log_srv::stats_reset();
    uint64_t admitted = 0;
    const log_srv::LogVerdict verdict = log_srv::admit_read(64, admitted);
    JARVIS_ASSERT(verdict != log_srv::LogVerdict::DENY);
    const log_srv::LogStats st = log_srv::stats();
    JARVIS_ASSERT_EQ(1ULL, st.read_rpc);
    JARVIS_ASSERT_EQ(0ULL, st.fallback);
    JARVIS_ASSERT_EQ(0ULL, st.self_leg);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: The dead-owner latch drains: a latched owner record is sent as
//           OWNER_DEAD on the next live verdict (piggyback), counted once.
// Input: ensure_log_serving(); stats_reset; log_srv_note_dead_owner(x,1);
//        admit_read(64).
// Expect: owner_dead_sent >= 1 and a non-DENY verdict.
// Depends: drain_tombstones piggyback path, stats
JARVIS_TEST(lgs_owner_dead_drained, "PRE: none | POST: none") {
#if CONFIG_LOG_SRV
    LogPidCellRestore restore;
    JARVIS_ASSERT(ensure_log_serving());
    log_srv::stats_reset();
    log_srv::log_srv_note_dead_owner(0x7FFFFFF0U, 1U);
    uint64_t admitted = 0;
    const log_srv::LogVerdict verdict = log_srv::admit_read(64, admitted);
    JARVIS_ASSERT(verdict != log_srv::LogVerdict::DENY);
    JARVIS_ASSERT(log_srv::stats().owner_dead_sent >= 1);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: A reply whose epoch does not match the request is never
//           consumed as a verdict: the read fails open to the kernel
//           ring leg and the channel serves again once unforced.
// Input: FAULT_INJECT build; adopt the daemon, force the epoch
//        mismatch, admit_read, unforce, admit_read.
// Expect: KERNEL + fallback 1 while forced; not DENY afterwards.
// Depends: force_epoch_mismatch seam, check_reply epoch conjunct
JARVIS_TEST(lgs_epoch_mismatch_forced, "PRE: none | POST: none") {
#if CONFIG_LOG_SRV && CONFIG_LOG_SRV_FAULT_INJECT
    LogPidCellRestore restore;
    JARVIS_ASSERT(ensure_log_serving());
    log_srv::stats_reset();
    log_srv::force_epoch_mismatch(true);
    JARVIS_ASSERT(log_srv::epoch_mismatch_forced());
    uint64_t admitted = 0;
    JARVIS_ASSERT(log_srv::admit_read(64, admitted) ==
                  log_srv::LogVerdict::KERNEL);
    JARVIS_ASSERT_EQ(1ULL, log_srv::stats().fallback);
    log_srv::force_epoch_mismatch(false);
    JARVIS_ASSERT(!log_srv::epoch_mismatch_forced());
    JARVIS_ASSERT(log_srv::admit_read(64, admitted) !=
                  log_srv::LogVerdict::DENY);
#endif
    JARVIS_TEST_PASS();
}

void register_log_srv_tests() {
    JARVIS_REGISTER_TEST(lgs_wire_layout);
    JARVIS_REGISTER_TEST(lgs_row_shape);
    JARVIS_REGISTER_TEST(lgs_pid_cell);
    JARVIS_REGISTER_TEST(lgs_snapshot_reset);
    JARVIS_REGISTER_TEST(lgs_self_leg);
    JARVIS_REGISTER_TEST(lgs_self_leg_counted);
    JARVIS_REGISTER_TEST(lgs_admit_read_fallback_no_pd);
    JARVIS_REGISTER_TEST(lgs_tombstone_ring_bounded);
    JARVIS_REGISTER_TEST(lgs_epoch_bump_on_restart);
    JARVIS_REGISTER_TEST(lgs_stats_reset);
    JARVIS_REGISTER_TEST(lgs_admit_read_live);
    JARVIS_REGISTER_TEST(lgs_owner_dead_drained);
    JARVIS_REGISTER_TEST(lgs_epoch_mismatch_forced);
}
