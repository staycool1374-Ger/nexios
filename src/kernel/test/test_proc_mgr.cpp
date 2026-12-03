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
#include <kernel/daemon/daemon_mgr.hpp>
#include <kernel/daemon/supervisor.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/task/boot_sdf.hpp>
#include <kernel/ipc/death_notify.hpp>
#include <kernel/ipc/ipc.hpp>
#include <kernel/ipc/ipc_boot.hpp>
#include <kernel/ipc/ipc_errors.hpp>
#include <kernel/log/dmesg.hpp>
#include <string.hpp>
#endif
#include <kernel/test/test_sched_helpers.hpp>

using namespace kernel;

#if CONFIG_PROC_MGR
namespace {

// Count DAEMON base+delta rows naming role_name (dmesg is
// class-global: callers take before/after deltas around the window).
// Skips ctx == 0 rows: with CONFIG_DAEMON_CRASH_RESTART=0,
// daemon::terminate re-enters notify_death on the already-cleared
// cell and the wildcard match emits one spurious 'died (PID=0x0)'
// row (#515 R3 S2; the pid == 0 guard is knob-1-only). Real death
// and restart rows always carry the task pid as context.
uint64_t daemon_row_count(const char *role_name, uint64_t code) {
    uint64_t count = 0;
    log::DmesgService::instance().for_each(
        [&](const log::LogEntry &entry) {
            if (entry.subsystem == log::ErrorSubsystem::DAEMON &&
                entry.error_code == code && entry.context != 0 &&
                strcmp(entry.message, role_name) == 0) {
                ++count;
            }
        });
    return count;
}

uint64_t daemon_entry_index(const char *role_name) {
    for (uint64_t i = 0; i < daemon::entry_count(); ++i) {
        const auto &entry = daemon::get_entry(i);
        if (entry.name != nullptr && strcmp(entry.name, role_name) == 0) {
            return i;
        }
    }
    return daemon::entry_count();
}

} // namespace
#endif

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

// Runmode: kernel
// Testidea: #564 Stage E C1 fault drill (Admin stop never restarts)
//        — daemon::terminate("proc-mgr") pins the dead cell (pid 0,
//        bind -38, no epoch motion, exactly one died row, zero
//        restarted rows over two bounded windows), then
//        ensure_running restores a live PD at row priority 4 with
//        epoch +1 and working probes. Leaving proc-mgr dead is not
//        an option: later fork/exec denies via PROC_ERR_NO_SERVER.
// Input: terminate + 2x2000-tick windows + ensure_running.
// Expect: dead asserts; tripwire (no pid change, died +1,
//        restarted +0); restore: alive, new pid, prio == base == 4,
//        epoch +1, probes rc 0 + echo. Tracker delta 0.
// Depends: daemon terminate/ensure_running/get_entry, proc-mgr
//        proxy pid/epoch/probes, supervisor::server_epoch,
//        wait_until_yielding (harness band). dmesg tripwire counts
//        ctx != 0 rows only (knob-0 spurious PID=0x0 row excluded).
JARVIS_TEST(proc_mgr_fault_drill, "PRE: proc-mgr | POST: proc-mgr live") {
#if CONFIG_PROC_MGR
    namespace proxy = kernel::proc::proc_mgr_proxy;
    const uint64_t entry_idx = daemon_entry_index("proc-mgr");
    JARVIS_ASSERT(entry_idx < daemon::entry_count());
    const uint64_t pid0 = proxy::get_proc_mgr_pid();
    JARVIS_ASSERT(pid0 != 0);
    JARVIS_ASSERT(proxy::proc_mgr_alive());
    const uint32_t epoch0 = proxy::proc_mgr_epoch();
    const uint32_t sepoch0 =
        supervisor::server_epoch(sdf::PdRole::PROC_MGR);
    const uint64_t died0 = daemon_row_count(
        "proc-mgr", log::kDmesgBase_DAEMON + 1);
    const uint64_t restarted0 = daemon_row_count(
        "proc-mgr", log::kDmesgBase_DAEMON + 2);
    daemon::terminate("proc-mgr");
    JARVIS_ASSERT(kernel::test::wait_until_yielding(
        [] { return !proxy::proc_mgr_alive(); }, 2000));
    JARVIS_ASSERT_EQ(0ULL, proxy::get_proc_mgr_pid());
    JARVIS_ASSERT_EQ(-38, proxy::proc_mgr_probe_bind());
    JARVIS_ASSERT_EQ(0ULL, daemon::get_entry(entry_idx).pid);
    JARVIS_ASSERT_EQ(0ULL, daemon::get_entry(entry_idx).restart_count);
    JARVIS_ASSERT_EQ(epoch0, proxy::proc_mgr_epoch());
    JARVIS_ASSERT_EQ(sepoch0,
                     supervisor::server_epoch(sdf::PdRole::PROC_MGR));
    // The corpse is zombie-listed, never auto-reaped: drain it now or
    // the class ends with a +1 task delta (see the resurrect test's
    // teardown precedent). Safe: the entry holds no TCB reference.
    Scheduler::drain_zombie_list();
    (void)kernel::test::wait_until_yielding(
        [] { return proxy::proc_mgr_alive(); }, 2000);
    JARVIS_ASSERT(!proxy::proc_mgr_alive());
    JARVIS_ASSERT_EQ(0ULL, proxy::get_proc_mgr_pid());
    JARVIS_ASSERT_EQ(died0 + 1, daemon_row_count(
                                    "proc-mgr",
                                    log::kDmesgBase_DAEMON + 1));
    JARVIS_ASSERT_EQ(restarted0, daemon_row_count(
                                     "proc-mgr",
                                     log::kDmesgBase_DAEMON + 2));
    daemon::ensure_running("proc-mgr");
    JARVIS_ASSERT(proxy::proc_mgr_alive());
    const uint64_t pid1 = proxy::get_proc_mgr_pid();
    JARVIS_ASSERT(pid1 != 0);
    JARVIS_ASSERT(pid1 != pid0);
    auto *restored = Scheduler::find_task(pid1);
    JARVIS_ASSERT(restored != nullptr);
    JARVIS_ASSERT_EQ(4ULL, restored->priority);
    JARVIS_ASSERT_EQ(4ULL, restored->base_priority);
    JARVIS_ASSERT_EQ(epoch0 + 1, proxy::proc_mgr_epoch());
    JARVIS_ASSERT_EQ(sepoch0, supervisor::server_epoch(
                                  sdf::PdRole::PROC_MGR));
    JARVIS_ASSERT_EQ(0ULL, daemon::get_entry(entry_idx).restart_count);
    // The reloaded PD announces itself with MSG_DAEMON_READY to PID 1
    // (this task) before entering its receive loop. That pulse is not
    // an RPC reply: left queued, the first proxy call stamps and
    // consumes it as the reply (sender-only match in stamp_from_try +
    // pop_reply_from) and refuses it (BAD_REQUEST), and the orphaned
    // fresh reply then poisons every later call off-by-one. Await
    // exactly one READY announcement before probing; anything else in
    // the inbox at this point is a finding, never drained silently.
    {
        auto *self = Scheduler::current_task();
        JARVIS_ASSERT(self != nullptr);
        kernel::ipc::Message announce{};
        const bool got_ready = kernel::test::wait_until_yielding(
            [&] {
                return self->msg_queue.probe_pop_from_sender(announce,
                                                             pid1) ==
                       kernel::ipc::MessageQueue::QueueProbe::Consumed;
            },
            2000);
        JARVIS_ASSERT(got_ready);
        JARVIS_ASSERT(announce.type ==
                      static_cast<uint64_t>(
                          kernel::ipc::MSG_DAEMON_READY));
        JARVIS_ASSERT_EQ(0ULL, static_cast<uint64_t>(announce.data_size));
        JARVIS_ASSERT(self->msg_queue.probe_pop_from_sender(announce,
                                                            pid1) ==
                      kernel::ipc::MessageQueue::QueueProbe::Empty);
    }
    const uint64_t kPayload = 0x50524F43ULL; // 'PROC'
    uint64_t echo = 0;
    JARVIS_ASSERT(kernel::test::wait_until_yielding(
        [&] {
            return proxy::proc_mgr_probe_bind() == 0 &&
                   proxy::proc_mgr_probe_loopback(kPayload, &echo) == 0 &&
                   echo == kPayload;
        },
        2000));
#else
    /* Pseudocode: PD absent (CONFIG_PROC_MGR=0) => terminate/ensure are
     * no-ops on "proc-mgr", probes unavailable, PASS by absence. */
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #564 Stage E C2 crash restart (knob leg only) — a
//        Fault-cause kill through the crash funnel (never the Admin
//        helper) restarts the PD exactly once: new pid at priority 4,
//        proxy epoch +1 AND supervisor server_epoch +1,
//        restart_count 0 -> 1, probes live, then stable (tripwire:
//        no second pid/epoch change, died +1 / restarted +1 total).
// Input: terminate_err(Fault) + 2x2000-tick windows (knob twin).
// Expect: restart asserts + tripwire; tracker delta 0 (corpse
//        reaped in-window; a surviving residual is a filed finding,
//        never a weakened assert). Default builddir: vacuous pass.
// Depends: terminate_err crash funnel, supervisor restart,
//        on_restart epoch hook, wait_until_yielding. dmesg tripwire
//        counts ctx != 0 rows only (spurious PID=0x0 row excluded).
JARVIS_TEST(proc_mgr_crash_restart, "PRE: proc-mgr | POST: proc-mgr live") {
#if CONFIG_PROC_MGR && CONFIG_DAEMON_CRASH_RESTART
    namespace proxy = kernel::proc::proc_mgr_proxy;
    const uint64_t entry_idx = daemon_entry_index("proc-mgr");
    JARVIS_ASSERT(entry_idx < daemon::entry_count());
    const uint64_t pid0 = proxy::get_proc_mgr_pid();
    JARVIS_ASSERT(pid0 != 0);
    auto *doomed = Scheduler::find_task(pid0);
    JARVIS_ASSERT(doomed != nullptr);
    const uint32_t epoch0 = proxy::proc_mgr_epoch();
    const uint32_t sepoch0 =
        supervisor::server_epoch(sdf::PdRole::PROC_MGR);
    const uint64_t died0 = daemon_row_count(
        "proc-mgr", log::kDmesgBase_DAEMON + 1);
    const uint64_t restarted0 = daemon_row_count(
        "proc-mgr", log::kDmesgBase_DAEMON + 2);
    JARVIS_ASSERT(Scheduler::terminate_err(*doomed, 0,
                                           ipc::DeathCause::Fault) ==
                  errors::SCHED_ERR_OK);
    JARVIS_ASSERT(kernel::test::wait_until_yielding(
        [] { return proxy::proc_mgr_alive(); }, 2000));
    const uint64_t pid1 = proxy::get_proc_mgr_pid();
    JARVIS_ASSERT(pid1 != 0);
    JARVIS_ASSERT(pid1 != pid0);
    auto *reborn = Scheduler::find_task(pid1);
    JARVIS_ASSERT(reborn != nullptr);
    JARVIS_ASSERT_EQ(4ULL, reborn->priority);
    JARVIS_ASSERT_EQ(4ULL, reborn->base_priority);
    JARVIS_ASSERT_EQ(epoch0 + 1, proxy::proc_mgr_epoch());
    JARVIS_ASSERT_EQ(sepoch0 + 1, supervisor::server_epoch(
                                      sdf::PdRole::PROC_MGR));
    JARVIS_ASSERT_EQ(1ULL, daemon::get_entry(entry_idx).restart_count);
    // Same reload-announcement gate as fault_drill: the reborn PD
    // sends MSG_DAEMON_READY to PID 1 (this task) before receiving;
    // an unconsumed pulse is eaten as the first probe's reply and
    // poisons the poll off-by-one (BAD_REQUEST cascade).
    {
        auto *self = Scheduler::current_task();
        JARVIS_ASSERT(self != nullptr);
        kernel::ipc::Message announce{};
        const bool got_ready = kernel::test::wait_until_yielding(
            [&] {
                return self->msg_queue.probe_pop_from_sender(announce,
                                                             pid1) ==
                       kernel::ipc::MessageQueue::QueueProbe::Consumed;
            },
            2000);
        JARVIS_ASSERT(got_ready);
        JARVIS_ASSERT(announce.type ==
                      static_cast<uint64_t>(
                          kernel::ipc::MSG_DAEMON_READY));
        JARVIS_ASSERT_EQ(0ULL, static_cast<uint64_t>(announce.data_size));
        JARVIS_ASSERT(self->msg_queue.probe_pop_from_sender(announce,
                                                            pid1) ==
                      kernel::ipc::MessageQueue::QueueProbe::Empty);
    }
    const uint64_t kPayload = 0x50524F43ULL; // 'PROC'
    uint64_t echo = 0;
    JARVIS_ASSERT(kernel::test::wait_until_yielding(
        [&] {
            return proxy::proc_mgr_probe_bind() == 0 &&
                   proxy::proc_mgr_probe_loopback(kPayload, &echo) == 0 &&
                   echo == kPayload;
        },
        2000));
    (void)kernel::test::wait_until_yielding(
        [&] {
            return proxy::get_proc_mgr_pid() != pid1 ||
                   proxy::proc_mgr_epoch() != epoch0 + 1;
        },
        2000);
    JARVIS_ASSERT_EQ(pid1, proxy::get_proc_mgr_pid());
    JARVIS_ASSERT_EQ(epoch0 + 1, proxy::proc_mgr_epoch());
    JARVIS_ASSERT_EQ(died0 + 1, daemon_row_count(
                                    "proc-mgr",
                                    log::kDmesgBase_DAEMON + 1));
    JARVIS_ASSERT_EQ(restarted0 + 1, daemon_row_count(
                                         "proc-mgr",
                                         log::kDmesgBase_DAEMON + 2));
#else
    /* Pseudocode: knob OFF (default builddir) => crash path does not
     * restart (fail-closed deny-only); the leg is vacuous here and
     * runs for real on the CONFIG_DAEMON_CRASH_RESTART=1 twin. */
#endif
    JARVIS_TEST_PASS();
}

void register_proc_mgr_tests() {
    Logger::info("Registering proc_mgr tests");
    JARVIS_REGISTER_TEST(proc_mgr_loopback);
    JARVIS_REGISTER_TEST(proc_mgr_fault_drill);
    JARVIS_REGISTER_TEST(proc_mgr_crash_restart);
}
