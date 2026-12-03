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
    // TEMP-DIAG (#564 fault_drill triage): where is the reloaded PD
    // parked? parked_on_q != 0 => stuck SENDING (startup READY send
    // into a full init inbox); 0 => parked in recv (probe path
    // suspect instead). Revert before close.
    {
        auto *init_task = Scheduler::find_task(1);
        const uint64_t init_qcount =
            (init_task != nullptr) ? init_task->msg_queue.count : 9999ULL;
        const uint64_t parked_on_q =
            (restored->blocked_on_queue != nullptr) ? 1ULL : 0ULL;
        Logger::warn("TEMP-DIAG proc-mgr restore: pid=%lu init_q=%lu "
                     "parked_on_q=%lu state=%lu",
                     pid1, init_qcount, parked_on_q,
                     static_cast<uint64_t>(restored->state));
    }
    const uint64_t kPayload = 0x50524F43ULL; // 'PROC'
    int64_t bind_rc = -999;
    int64_t loop_rc = -999;
    uint64_t loop_echo = 0;
    // TEMP-DIAG v3: manual poll with per-iteration codes — which call
    // fails first and how (TIMEOUT vs BAD_REQUEST), + iteration count.
    // Revert before close.
    int64_t first_bind_rc = -999;
    int64_t first_loop_rc = -999;
    uint64_t first_bind_tick = 0;
    uint64_t first_loop_tick = 0;
    uint64_t poll_iters = 0;
    const uint64_t poll_t0 = arch::Timer::ticks();
    auto *diag_self = Scheduler::current_task();
    const uint64_t inbox_at_entry =
        (diag_self != nullptr) ? diag_self->msg_queue.count : 9999ULL;
    bool probe_ok = false;
    while (true) {
        kernel::proc::ProcMgrRpc breq{};
        breq.op = static_cast<uint8_t>(kernel::proc::ProcMgrOp::BIND);
        breq.epoch = proxy::proc_mgr_epoch();
        breq.owner_id = static_cast<uint32_t>(diag_self->id);
        breq.owner_gen = diag_self->generation;
        kernel::proc::ProcMgrRpc brep{};
        const auto berc = proxy::proc_mgr_call(breq, brep);
        kernel::proc::ProcMgrRpc lreq = breq;
        lreq.op = static_cast<uint8_t>(kernel::proc::ProcMgrOp::LOOPBACK);
        lreq.arg0 = kPayload;
        kernel::proc::ProcMgrRpc lrep{};
        const auto lerc = proxy::proc_mgr_call(lreq, lrep);
        if (poll_iters < 4) {
            if (poll_iters == 0) {
                first_bind_rc = static_cast<int64_t>(berc);
                first_loop_rc = static_cast<int64_t>(lerc);
                first_bind_tick = arch::Timer::ticks() - poll_t0;
            }
            if (poll_iters == 1) {
                first_loop_tick = arch::Timer::ticks() - poll_t0;
            }
        }
        ++poll_iters;
        if (poll_iters == 1) {
            // TEMP-DIAG v4: the first failure arrives with an empty
            // inbox, so name the stranger: sender + size + body of
            // whatever the next raw call consumes.
            using namespace kernel::ipc;
            Message vraw{};
            vraw.type = 0;
            vraw.priority = diag_self->priority;
            kernel::proc::ProcMgrRpc vreq{};
            vreq.op = 0;
            vreq.epoch = proxy::proc_mgr_epoch();
            vreq.owner_id = static_cast<uint32_t>(diag_self->id);
            vreq.owner_gen = diag_self->generation;
            __builtin_memcpy(vraw.data, &vreq, sizeof(vreq));
            vraw.data_size = sizeof(vreq);
            Message vrep{};
            const auto vcall =
                IPC::send_sync_bounded_err(pid1, vraw, vrep,
                                           CONFIG_PROC_MGR_RPC_TIMEOUT_TICKS);
            uint32_t vo_epoch = 0xFFFFFFFFUL;
            uint16_t vo_sop = 0xFFFFU;
            uint8_t vo_op = 0xFFU;
            if (vrep.data_size == sizeof(vreq)) {
                kernel::proc::ProcMgrRpc vu{};
                __builtin_memcpy(&vu, vrep.data, sizeof(vu));
                vo_epoch = vu.epoch;
                vo_sop = vu.status_op;
                vo_op = vu.op;
            }
            Logger::warn("TEMP-DIAG v4: berc=%d lerc=%d vcall=%s "
                         "vsender=%lu vpid=%lu vdsize=%lu vepoch=%lu "
                         "vsop=%u vop=%u inbox_now=%lu",
                         static_cast<int>(berc), static_cast<int>(lerc),
                         kernel::errors::error_string(vcall), vrep.sender_id,
                         pid1, vrep.data_size,
                         static_cast<uint64_t>(vo_epoch),
                         static_cast<unsigned>(vo_sop),
                         static_cast<unsigned>(vo_op),
                         diag_self->msg_queue.count);
        }
        if (berc == errors::PROC_ERR_OK && lerc == errors::PROC_ERR_OK &&
            lrep.arg0 == kPayload) {
            bind_rc = 0;
            loop_rc = 0;
            loop_echo = lrep.arg0;
            probe_ok = true;
            break;
        }
        bind_rc = static_cast<int64_t>(berc);
        loop_rc = static_cast<int64_t>(lerc);
        if (arch::Timer::ticks() - poll_t0 >= 2000) {
            break;
        }
        __atomic_store_n(&::kernel::Scheduler::SwSlots::need_resched(), true,
                         __ATOMIC_RELEASE);
        arch::hlt();
    }
    Logger::warn("TEMP-DIAG poll: iters=%lu inbox_entry=%lu "
                 "first_bind=%ld first_loop=%ld bind_tick=%lu loop1_tick=%lu",
                 poll_iters, inbox_at_entry, first_bind_rc, first_loop_rc,
                 first_bind_tick, first_loop_tick);
    // TEMP-DIAG: direct call exposes the typed refusal the probe
    // helper folds to -38 (NO_SERVER vs RPC_BOUND vs BAD_REQUEST).
    kernel::proc::ProcMgrRpc direct_req{};
    direct_req.op = static_cast<uint8_t>(kernel::proc::ProcMgrOp::BIND);
    direct_req.epoch = proxy::proc_mgr_epoch();
    auto *diag_cur = Scheduler::current_task();
    if (diag_cur != nullptr) {
        direct_req.owner_id = static_cast<uint32_t>(diag_cur->id);
        direct_req.owner_gen = diag_cur->generation;
    }
    kernel::proc::ProcMgrRpc direct_rep{};
    const auto direct_err =
        proxy::proc_mgr_call(direct_req, direct_rep);
    Logger::warn("TEMP-DIAG call: err=%s rep_status=%u",
                 kernel::errors::error_string(direct_err),
                 static_cast<unsigned>(direct_rep.status));
    // TEMP-DIAG field split: which identity conjunct refuses?
    {
        using namespace kernel::ipc;
        Message raw_msg{};
        raw_msg.type = static_cast<uint64_t>(direct_req.op);
        auto *diag_cur2 = Scheduler::current_task();
        raw_msg.priority =
            (diag_cur2 != nullptr) ? diag_cur2->priority : 0ULL;
        __builtin_memcpy(raw_msg.data, &direct_req, sizeof(direct_req));
        raw_msg.data_size = sizeof(direct_req);
        Message raw_rep{};
        const auto call_err = IPC::send_sync_bounded_err(
            pid1, raw_msg, raw_rep, CONFIG_PROC_MGR_RPC_TIMEOUT_TICKS);
        uint32_t rep_epoch = 0xFFFFFFFFUL;
        uint32_t rep_owner = 0xFFFFFFFFUL;
        uint32_t rep_gen = 0xFFFFFFFFUL;
        uint16_t rep_sop = 0xFFFFU;
        uint16_t rep_st = 0xFFFFU;
        uint8_t rep_op = 0xFFU;
        if (raw_rep.data_size == sizeof(direct_rep)) {
            kernel::proc::ProcMgrRpc unpacked{};
            __builtin_memcpy(&unpacked, raw_rep.data, sizeof(unpacked));
            rep_epoch = unpacked.epoch;
            rep_owner = unpacked.owner_id;
            rep_gen = unpacked.owner_gen;
            rep_sop = unpacked.status_op;
            rep_st = unpacked.status;
            rep_op = unpacked.op;
        }
        Logger::warn("TEMP-DIAG raw: call=%s sender=%lu pid=%lu "
                     "dsize=%lu exp_epoch=%lu got_epoch=%lu "
                     "exp_owner=%lu got_owner=%lu exp_gen=%lu got_gen=%lu "
                     "exp_sop=%u got_sop=%u got_op=%u got_st=%u",
                     kernel::errors::error_string(call_err),
                     raw_rep.sender_id, pid1, raw_rep.data_size,
                     static_cast<uint64_t>(proxy::proc_mgr_epoch()),
                     static_cast<uint64_t>(rep_epoch),
                     static_cast<uint64_t>(direct_req.owner_id),
                     static_cast<uint64_t>(rep_owner),
                     static_cast<uint64_t>(direct_req.owner_gen),
                     static_cast<uint64_t>(rep_gen),
                     static_cast<unsigned>(direct_req.op),
                     static_cast<unsigned>(rep_sop),
                     static_cast<unsigned>(rep_op),
                     static_cast<unsigned>(rep_st));
    }
    const uint32_t sup_tick =
        supervisor::record(sdf::PdRole::PROC_MGR).last_observed_tick;
    Logger::warn("TEMP-DIAG probe: bind=%ld loop=%ld echo=%lu sup_tick=%lu "
                 "ticks=%lu",
                 bind_rc, loop_rc, loop_echo,
                 static_cast<uint64_t>(sup_tick), arch::Timer::ticks());
    JARVIS_ASSERT(probe_ok);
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
