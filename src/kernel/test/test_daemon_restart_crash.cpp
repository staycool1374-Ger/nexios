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

/// @file test_daemon_restart_crash.cpp
/// @brief Demonstrates the daemon restart crash after reload_daemon_tasks.
///
/// When restart_stale_daemons() is called after reload_daemon_tasks(),
/// the newly created daemon tasks crash on their first context switch
/// (no startup message printed).  This is a latent bug in the test
/// isolation teardown sequence: reload_daemon_tasks() leaves the kernel
/// in a state (corrupted page tables or MemPool) that makes userspace
/// ELF execution unsafe.
///
/// The crash is observable in the serial output:
///   [DAEMON] 'vfsd' restarted (PID=4, restart #1)   ← created
///   Scheduler: task '' (ID=4) terminated              ← crashes
///   [DAEMON] 'vfsd' died (PID=4), restart_count=1     ← notify_death in
///   cleanup
///
/// The dmesg_push_base(0xDA01) in notify_death persists the event
/// across reboot_from_table() because the dmesg buffer is never cleared.

#include <test.hpp>
#include <logger.hpp>
#include <kernel/test/test_isolate.hpp>
#include <kernel/daemon/daemon_mgr.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/ipc/vfs_types.hpp>
#include <kernel/ipc/vfs_client.hpp>
#include <kernel/ipc/iocd_client.hpp>
#include "test_sched_helpers.hpp"

using namespace kernel;

// Runmode: kernel
// Testidea: Restart daemons after reload to expose the post-cleanup crash
// Input: reload_daemon_tasks then restart_stale_daemons
// Expect: New daemon tasks die silently on first context switch
// Depends: kernel::daemon, kernel::Scheduler, kernel::test::reload_daemon_tasks
//
// GATED OUT (ROADMAP v0.3.13 T0-7): this test asserted only that the
// restarted daemons are PRESENT in the scheduler while its own docstring
// documents they crash on first dispatch — codifying a latent kernel
// daemon-restart bug as PASS.  Fixing the bug (teardown-state corruption in
// reload_daemon_tasks / daemon_mgr) is a kernel change tracked separately.
// Re-enable only together with that fix AND an execution-evidence assertion
// (e.g. the restarted vfsd/iocd reach their startup message).
#if 0
JARVIS_TEST(daemon_restart_after_cleanup_crash, "PRE: vfsd,iocd") {
    // Kill all tasks including daemons
    test::reload_daemon_tasks();

    // Recreate daemon tasks from initrd — these crash at first run
    daemon::restart_stale_daemons();

    // After restart_stale_daemons, the daemon tasks exist in the
    // scheduler but will crash when the timer ISR picks them.
    // Check they are at least present in the daemon entries.
    for (uint64_t i = 0; i < daemon::MAX_DAEMONS; ++i) {
        const auto &entry = daemon::get_entry(i);
        if (entry.pid == 0)
            continue;
        auto *t = Scheduler::find_task(entry.pid);
        JARVIS_ASSERT(t != nullptr);
    }

    JARVIS_TEST_PASS();
}
#endif

// Runmode: kernel
// Testidea: The daemon lifecycle entry points fail closed on unknown names
//           — a typo'd supervisor command must neither kill nor resurrect
//           anything and must leave both daemon PIDs and their tasks intact.
//           (Covers ensure_running/terminate/reset_restart_count, issue #135.
//           A full kill-and-resurrect cycle is NOT attempted here: a
//           resurrected daemon that dispatches hits the known teardown-state
//           crash documented above, and killing a real daemon desynchronises
//           the snapshot-restored entry PIDs from the live task set.)
// Input: ensure_running/terminate/reset_restart_count on "no-such-daemon"
//        and on "".
// Expect: Both daemon PIDs unchanged, both tasks still live.
// Depends: kernel::daemon lifecycle, vfsd/iocd pid getters
JARVIS_TEST(daemon_unknown_name_rejected, "PRE: vfsd, iocd | POST: none") {
    const uint64_t vfsd_before = vfs_client::get_pid();
    const uint64_t iocd_before = iocd::get_iocd_pid();
    JARVIS_ASSERT(vfsd_before != 0);
    JARVIS_ASSERT(iocd_before != 0);

    daemon::ensure_running("no-such-daemon");
    daemon::terminate("no-such-daemon");
    daemon::reset_restart_count("no-such-daemon");
    daemon::ensure_running("");
    daemon::terminate("");
    daemon::reset_restart_count("");

    JARVIS_ASSERT_EQ(vfsd_before, vfs_client::get_pid());
    JARVIS_ASSERT_EQ(iocd_before, iocd::get_iocd_pid());
    JARVIS_ASSERT(Scheduler::find_task(vfsd_before) != nullptr);
    JARVIS_ASSERT(Scheduler::find_task(iocd_before) != nullptr);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Full kill-and-resurrect cycle on a scratch-registered daemon
//           (issue #135): terminate() marks the task TERMINATED and clears
//           the entry PID, then ensure_running() reloads the ELF from initrd
//           with a fresh PID.  A scratch entry ("qe_probe" on vfsd's initrd
//           path) keeps the real vfsd/iocd tasks untouched and keeps the
//           snapshot-restored entry PIDs consistent — the isolator drops the
//           registration at test end, so no entry desync survives.
// Input: register qe_probe; ensure; terminate; ensure again.
// Expect: First ensure yields a live task; terminate clears the entry and
//         marks TERMINATED; second ensure yields a different live PID;
//         both tasks drained before return (no task delta).
// Depends: kernel::daemon lifecycle, elf::load, test isolation
JARVIS_TEST(daemon_terminate_ensure_resurrects,
            "PRE: vfsd, iocd | POST: none") {
    const char *vfsd_path = nullptr;
    for (uint64_t i = 0; i < daemon::MAX_DAEMONS; ++i) {
        const auto &entry = daemon::get_entry(i);
        if (entry.name != nullptr &&
            __builtin_strcmp(entry.name, "vfsd") == 0) {
            vfsd_path = entry.initrd_path;
            break;
        }
    }
    JARVIS_ASSERT(vfsd_path != nullptr);
    JARVIS_ASSERT(
        daemon::register_daemon("qe_probe", vfsd_path, nullptr, nullptr));

    daemon::ensure_running("qe_probe");
    uint64_t first_pid = 0;
    for (uint64_t i = 0; i < daemon::MAX_DAEMONS; ++i) {
        const auto &entry = daemon::get_entry(i);
        if (entry.name != nullptr &&
            __builtin_strcmp(entry.name, "qe_probe") == 0) {
            first_pid = entry.pid;
            break;
        }
    }
    JARVIS_ASSERT(first_pid != 0);
    auto *first_task = Scheduler::find_task(first_pid);
    JARVIS_ASSERT(first_task != nullptr);
    JARVIS_ASSERT(first_task->state != TaskState::TERMINATED);

    daemon::terminate("qe_probe");
    uint64_t cleared_pid = 1;
    for (uint64_t i = 0; i < daemon::MAX_DAEMONS; ++i) {
        const auto &entry = daemon::get_entry(i);
        if (entry.name != nullptr &&
            __builtin_strcmp(entry.name, "qe_probe") == 0) {
            cleared_pid = entry.pid;
            break;
        }
    }
    JARVIS_ASSERT_EQ(0ULL, cleared_pid);
    JARVIS_ASSERT(first_task->state == TaskState::TERMINATED);

    daemon::ensure_running("qe_probe");
    uint64_t second_pid = 0;
    for (uint64_t i = 0; i < daemon::MAX_DAEMONS; ++i) {
        const auto &entry = daemon::get_entry(i);
        if (entry.name != nullptr &&
            __builtin_strcmp(entry.name, "qe_probe") == 0) {
            second_pid = entry.pid;
            break;
        }
    }
    JARVIS_ASSERT(second_pid != 0);
    JARVIS_ASSERT(second_pid != first_pid);
    auto *second_task = Scheduler::find_task(second_pid);
    JARVIS_ASSERT(second_task != nullptr);
    JARVIS_ASSERT(second_task->state != TaskState::TERMINATED);

    // Teardown (issue #593 coupled edit): daemon::terminate() funnels
    // through terminate_err, which already dequeued, marked and
    // zombie-listed the corpse — drain frees it exactly once. The old
    // manual Scheduler::terminate() here would double-release
    // (duplicate zombie-list push, later double free).
    kernel::test::terminate_if_live(second_task);
    Scheduler::drain_zombie_list();
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #593 daemon funnel — register qe_probe, ensure_running,
//        terminate; entry PID cleared, corpse off find_task (released),
//        still TERMINATED via the held pointer, drain frees exactly
//        once (no Tasks/PMM delta).
// Input: qe_probe lifecycle through the funnel.
// Expect: PID 0; find null; held ptr TERMINATED; drain freed once;
//         delta 0.
// Depends: daemon::terminate funnel, drain_zombie_list
// Pseudocode: register; ensure (pid); terminate (PID 0, corpse
// TERMINATED but released); drain (freed, delta 0); teardown.
JARVIS_TEST(daemon_terminate_wakes_and_zombie_lists, "PRE: vfsd, iocd | POST: none") {
    static uint64_t g_cleared = 0;
    static uint64_t g_findnull = 0;
    static uint64_t g_term = 0;
    static uint64_t g_freed = 0;
    g_cleared = g_findnull = g_term = g_freed = 0;

    const char *vfsd_path = nullptr;
    for (uint64_t i = 0; i < daemon::MAX_DAEMONS; ++i) {
        const auto &entry = daemon::get_entry(i);
        if (entry.name != nullptr &&
            __builtin_strcmp(entry.name, "vfsd") == 0) {
            vfsd_path = entry.initrd_path;
            break;
        }
    }
    if (vfsd_path == nullptr)
        return;
    if (!daemon::register_daemon("qe_probe2", vfsd_path, nullptr,
                                 nullptr))
        return;
    daemon::ensure_running("qe_probe2");
    uint64_t pid = 0;
    for (uint64_t i = 0; i < daemon::MAX_DAEMONS; ++i) {
        const auto &entry = daemon::get_entry(i);
        if (entry.name != nullptr &&
            __builtin_strcmp(entry.name, "qe_probe2") == 0) {
            pid = entry.pid;
            break;
        }
    }
    if (pid == 0)
        return;
    auto *corpse = Scheduler::find_task(pid);
    if (corpse == nullptr)
        return;
    daemon::terminate("qe_probe2");
    uint64_t cleared = 1;
    for (uint64_t i = 0; i < daemon::MAX_DAEMONS; ++i) {
        const auto &entry = daemon::get_entry(i);
        if (entry.name != nullptr &&
            __builtin_strcmp(entry.name, "qe_probe2") == 0) {
            cleared = entry.pid;
            break;
        }
    }
    g_cleared = cleared;
    // Released from the tables but still TERMINATED via the held
    // pointer (reaped on drain, not on terminate). The held pointer
    // must NOT be touched after the drain below (freed memory).
    g_findnull = (Scheduler::find_task(pid) == nullptr) ? 1ULL : 0ULL;
    g_term = (corpse->state == TaskState::TERMINATED) ? 1ULL : 0ULL;
    Scheduler::drain_zombie_list();
    g_freed = (Scheduler::find_task(pid) == nullptr) ? 1ULL : 0ULL;

    JARVIS_ASSERT_EQ(0ULL, g_cleared);
    JARVIS_ASSERT_EQ(1ULL, g_findnull);
    JARVIS_ASSERT_EQ(1ULL, g_term);
    JARVIS_ASSERT_EQ(1ULL, g_freed);
    JARVIS_TEST_PASS();
}

namespace {

uint64_t daemon_index_of(const char *name) {
    for (uint64_t i = 0; i < daemon::MAX_DAEMONS; ++i) {
        const auto &entry = daemon::get_entry(i);
        if (entry.name != nullptr &&
            __builtin_strcmp(entry.name, name) == 0) {
            return i;
        }
    }
    return daemon::MAX_DAEMONS;
}

} // namespace

// Runmode: kernel
// Testidea: #573 F21 failure budget — an entry whose restart always fails
// (missing image) latches terminally after MAX_RESTART_COUNT consecutive
// failures: outcome LIMIT, restart_suppressed true, streak pinned at the
// max, further attempts stay silent (no spawn, no growth).
// Input: register qe_bud1 with a bogus image path; drive restart_index to
// the latch and one past it.
// Expect: terminal LIMIT; suppressed true; streak == MAX_RESTART_COUNT;
// post-latch attempt still LIMIT with unchanged streak.
// Depends: daemon::restart_index/suppressed/fail_streak, MAX_RESTART_COUNT
JARVIS_TEST(daemon_restart_failure_budget_terminates,
            "PRE: none | POST: none") {
    JARVIS_ASSERT(daemon::register_daemon("qe_bud1", "/nonexistent-qe-bud1",
                                          nullptr, nullptr));
    const uint64_t idx = daemon_index_of("qe_bud1");
    JARVIS_ASSERT(idx != daemon::MAX_DAEMONS);
    daemon::RestartOutcome last = daemon::RestartOutcome::OK;
    for (uint64_t n = 0;
         n < daemon::MAX_RESTART_COUNT + 2; ++n) {
        last = daemon::restart_index(idx);
        if (last == daemon::RestartOutcome::LIMIT) {
            break;
        }
    }
    JARVIS_ASSERT(last == daemon::RestartOutcome::LIMIT);
    JARVIS_ASSERT(daemon::restart_suppressed(idx));
    JARVIS_ASSERT_EQ(daemon::MAX_RESTART_COUNT,
                     daemon::restart_fail_streak(idx));
    const uint64_t s0 = daemon::restart_fail_streak(idx);
    JARVIS_ASSERT(daemon::restart_index(idx) ==
                  daemon::RestartOutcome::LIMIT);
    JARVIS_ASSERT_EQ(s0, daemon::restart_fail_streak(idx));
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #573 F21 streak hygiene — success-adjacent paths never consume
// the consecutive-failure budget: a live entry answers NOT_STALE with the
// streak pinned at zero.
// Input: register qe_bud2 on the vfsd image; ensure_running (live);
// restart_index on the live entry.
// Expect: NOT_STALE; fail streak 0; not suppressed.
// Depends: daemon::restart_index NOT_STALE leg (no streak take)
JARVIS_TEST(daemon_restart_fail_streak_resets_on_success,
            "PRE: vfsd image | POST: live probe entry") {
    const char *vfsd_path = nullptr;
    for (uint64_t i = 0; i < daemon::MAX_DAEMONS; ++i) {
        const auto &entry = daemon::get_entry(i);
        if (entry.name != nullptr &&
            __builtin_strcmp(entry.name, "vfsd") == 0) {
            vfsd_path = entry.initrd_path;
            break;
        }
    }
    JARVIS_ASSERT(vfsd_path != nullptr);
    JARVIS_ASSERT(daemon::register_daemon("qe_bud2", vfsd_path, nullptr,
                                          nullptr));
    daemon::ensure_running("qe_bud2");
    const uint64_t idx = daemon_index_of("qe_bud2");
    JARVIS_ASSERT(idx != daemon::MAX_DAEMONS);
    JARVIS_ASSERT(daemon::restart_index(idx) ==
                  daemon::RestartOutcome::NOT_STALE);
    JARVIS_ASSERT_EQ(0ULL, daemon::restart_fail_streak(idx));
    JARVIS_ASSERT(!daemon::restart_suppressed(idx));
    daemon::terminate("qe_bud2");
    Scheduler::drain_zombie_list();
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #573 F21 budget isolation — the consecutive-failure streak is
// per-entry: driving entry A to a failure leaves a sibling entry at zero.
// Input: register qe_bud3a (bogus) + qe_bud3b (bogus); one failure on A.
// Expect: streak(A) == 1; streak(B) == 0; neither suppressed.
// Depends: per-entry streak slots (no cross-talk)
JARVIS_TEST(daemon_restart_budget_snapshot_isolated,
            "PRE: none | POST: none") {
    JARVIS_ASSERT(daemon::register_daemon("qe_bud3a", "/nonexistent-qe-bud3a",
                                          nullptr, nullptr));
    JARVIS_ASSERT(daemon::register_daemon("qe_bud3b", "/nonexistent-qe-bud3b",
                                          nullptr, nullptr));
    const uint64_t ia = daemon_index_of("qe_bud3a");
    const uint64_t ib = daemon_index_of("qe_bud3b");
    JARVIS_ASSERT(ia != daemon::MAX_DAEMONS);
    JARVIS_ASSERT(ib != daemon::MAX_DAEMONS);
    JARVIS_ASSERT(ia != ib);
    (void)daemon::restart_index(ia);
    JARVIS_ASSERT_EQ(1ULL, daemon::restart_fail_streak(ia));
    JARVIS_ASSERT_EQ(0ULL, daemon::restart_fail_streak(ib));
    JARVIS_ASSERT(!daemon::restart_suppressed(ia));
    JARVIS_ASSERT(!daemon::restart_suppressed(ib));
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #573 F21 frozen-budget leg — under a denied spawn the latch is
// silent: once latched, restart_index answers LIMIT without spawning and
// the pid cell stays empty (the pools1 frozen-PMM shape shares this leg;
// the pools1 e2e pins the frozen mode itself).
// Input: register qe_bud4 (bogus); drive to latch; one more attempt.
// Expect: suppressed; pid cell 0; post-latch attempt LIMIT.
// Depends: terminal latch (F21), daemon pid cell discipline
JARVIS_TEST(daemon_restart_suppressed_under_frozen_pmm,
            "PRE: none | POST: none") {
    JARVIS_ASSERT(daemon::register_daemon("qe_bud4", "/nonexistent-qe-bud4",
                                          nullptr, nullptr));
    const uint64_t idx = daemon_index_of("qe_bud4");
    JARVIS_ASSERT(idx != daemon::MAX_DAEMONS);
    for (uint64_t n = 0;
         n < daemon::MAX_RESTART_COUNT + 1; ++n) {
        (void)daemon::restart_index(idx);
    }
    JARVIS_ASSERT(daemon::restart_suppressed(idx));
    JARVIS_ASSERT_EQ(0ULL, daemon::get_entry(idx).pid);
    JARVIS_ASSERT(daemon::restart_index(idx) ==
                  daemon::RestartOutcome::LIMIT);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #573 F21 supervisor silence — a latched entry is skipped by the
// stale pass without respawn: restart_stale_daemons leaves the pid empty
// and the latch set (exactly one terminal row was emitted at latch time,
// then silence).
// Input: register qe_bud5 (bogus); drive to latch; run the stale pass.
// Expect: suppressed still true; pid still 0 (no respawn).
// Depends: restart_stale_daemons stale gating on the latch
JARVIS_TEST(daemon_restart_supervisor_silent_when_latched,
            "PRE: none | POST: none") {
    JARVIS_ASSERT(daemon::register_daemon("qe_bud5", "/nonexistent-qe-bud5",
                                          nullptr, nullptr));
    const uint64_t idx = daemon_index_of("qe_bud5");
    JARVIS_ASSERT(idx != daemon::MAX_DAEMONS);
    for (uint64_t n = 0;
         n < daemon::MAX_RESTART_COUNT + 1; ++n) {
        (void)daemon::restart_index(idx);
    }
    JARVIS_ASSERT(daemon::restart_suppressed(idx));
    daemon::restart_stale_daemons();
    JARVIS_ASSERT(daemon::restart_suppressed(idx));
    JARVIS_ASSERT_EQ(0ULL, daemon::get_entry(idx).pid);
    JARVIS_TEST_PASS();
}

// ---- #707: daemon restore reconciles against the restored live set ----

namespace {
uint64_t g_dr1_proxy = 0;
uint64_t g_dr2_proxy = 0;
uint64_t g_dr3_proxy = 0;
uint64_t g_dr4_proxy = 0;
void dr1_set_pid(uint64_t pid) { g_dr1_proxy = pid; }
uint64_t dr1_get_pid() { return g_dr1_proxy; }
void dr2_set_pid(uint64_t pid) { g_dr2_proxy = pid; }
uint64_t dr2_get_pid() { return g_dr2_proxy; }
void dr3_set_pid(uint64_t pid) { g_dr3_proxy = pid; }
uint64_t dr3_get_pid() { return g_dr3_proxy; }
void dr4_set_pid(uint64_t pid) { g_dr4_proxy = pid; }
uint64_t dr4_get_pid() { return g_dr4_proxy; }
#if defined(CONFIG_DEBUG)
uint64_t g_dr5_proxy = 0;
void dr5_set_pid(uint64_t pid) { g_dr5_proxy = pid; }
uint64_t dr5_get_pid() { return g_dr5_proxy; }
#endif
// Far above any live task id: find_task() can never resolve it.
constexpr uint64_t kAbsentPid = 60000;
} // namespace

// Runmode: kernel
// Testidea: #707 restore reconcile - a restored entry naming a dead/absent
//        task is cleared through the single-writer proxy cell (never left
//        pointing at a corpse) and, under the crash-restart knob, arms
//        exactly one restart request.
// Input: register qe_dr1 with a proxy cell; capture; craft the captured
//        copy's pid to an absent id and the cell to the same; restore.
// Expect: entry pid 0; cell 0; no task for the absent id; (knob) wanted
//         armed; second restore idempotent.
// Depends: daemon::restore_state reconcile, capture_state, set_pid_fn
JARVIS_TEST(daemon_restore_dead_pid_cleared_proxy_zeroed,
            "PRE: none | POST: none") {
    JARVIS_ASSERT(daemon::register_daemon("qe_dr1", "/nonexistent-qe-dr1",
                                          dr1_set_pid, dr1_get_pid));
    const uint64_t idx = daemon_index_of("qe_dr1");
    JARVIS_ASSERT(idx != daemon::MAX_DAEMONS);
    daemon::DaemonEntry saved[daemon::MAX_DAEMONS]{};
    uint64_t saved_num = 0;
    daemon::capture_state(saved, saved_num);
    saved[idx].pid = kAbsentPid;
    g_dr1_proxy = kAbsentPid;
    daemon::restore_state(saved, saved_num);
    JARVIS_ASSERT_EQ(0ULL, daemon::get_entry(idx).pid);
    JARVIS_ASSERT_EQ(0ULL, g_dr1_proxy);
    JARVIS_ASSERT(Scheduler::find_task(kAbsentPid) == nullptr);
#if CONFIG_DAEMON_CRASH_RESTART
    JARVIS_ASSERT(daemon::restart_wanted(idx));
#endif
    // Idempotent: the same captured table again clears again.
    saved[idx].pid = kAbsentPid;
    g_dr1_proxy = kAbsentPid;
    daemon::restore_state(saved, saved_num);
    JARVIS_ASSERT_EQ(0ULL, daemon::get_entry(idx).pid);
    JARVIS_ASSERT_EQ(0ULL, g_dr1_proxy);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #707 restore reconcile - a live restored pid keeps its entry
//        and re-derives the proxy cell from the restored world (a
//        post-snapshot restart residue in the cell is overwritten).
// Input: register qe_dr2, ensure it runs; capture; clobber the cell;
//        restore twice.
// Expect: entry pid unchanged; cell == entry pid after each restore.
// Depends: daemon::ensure_running, restore_state, set_pid_fn
JARVIS_TEST(daemon_restore_live_pid_proxy_rederived,
            "PRE: vfsd image | POST: none") {
    const char *vfsd_path = nullptr;
    for (uint64_t i = 0; i < daemon::MAX_DAEMONS; ++i) {
        const auto &entry = daemon::get_entry(i);
        if (entry.name != nullptr &&
            __builtin_strcmp(entry.name, "vfsd") == 0) {
            vfsd_path = entry.initrd_path;
            break;
        }
    }
    JARVIS_ASSERT(vfsd_path != nullptr);
    JARVIS_ASSERT(daemon::register_daemon("qe_dr2", vfsd_path, dr2_set_pid,
                                          dr2_get_pid));
    daemon::ensure_running("qe_dr2");
    const uint64_t idx = daemon_index_of("qe_dr2");
    JARVIS_ASSERT(idx != daemon::MAX_DAEMONS);
    const uint64_t live_pid = daemon::get_entry(idx).pid;
    JARVIS_ASSERT(live_pid != 0);
    daemon::DaemonEntry saved[daemon::MAX_DAEMONS]{};
    uint64_t saved_num = 0;
    daemon::capture_state(saved, saved_num);
    g_dr2_proxy = kAbsentPid; // post-snapshot restart residue
    daemon::restore_state(saved, saved_num);
    JARVIS_ASSERT_EQ(live_pid, daemon::get_entry(idx).pid);
    JARVIS_ASSERT_EQ(live_pid, g_dr2_proxy);
    daemon::restore_state(saved, saved_num);
    JARVIS_ASSERT_EQ(live_pid, g_dr2_proxy);
    daemon::terminate("qe_dr2");
    Scheduler::drain_zombie_list();
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #707 restore reconcile - a restored pid of 0 wipes stale proxy
//        residue and arms nothing.
// Input: register qe_dr3 (never spawned); capture; force the captured pid
//        to 0 and the cell to a stale id; restore.
// Expect: entry pid 0; cell 0; (knob) no restart request armed.
// Depends: daemon::restore_state reconcile zero-pid leg
JARVIS_TEST(daemon_restore_zero_pid_clears_proxy_residue,
            "PRE: none | POST: none") {
    JARVIS_ASSERT(daemon::register_daemon("qe_dr3", "/nonexistent-qe-dr3",
                                          dr3_set_pid, dr3_get_pid));
    const uint64_t idx = daemon_index_of("qe_dr3");
    JARVIS_ASSERT(idx != daemon::MAX_DAEMONS);
    daemon::DaemonEntry saved[daemon::MAX_DAEMONS]{};
    uint64_t saved_num = 0;
    daemon::capture_state(saved, saved_num);
    saved[idx].pid = 0;
    g_dr3_proxy = kAbsentPid;
    daemon::restore_state(saved, saved_num);
    JARVIS_ASSERT_EQ(0ULL, daemon::get_entry(idx).pid);
    JARVIS_ASSERT_EQ(0ULL, g_dr3_proxy);
#if CONFIG_DAEMON_CRASH_RESTART
    JARVIS_ASSERT(!daemon::restart_wanted(idx));
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #707 restore reconcile - reconcile never adopts or destroys a
//        TCB: the task count is unchanged across a restore that clears a
//        dead pid, and a live sibling entry is untouched.
// Input: register qe_dr4; capture; craft its pid to an absent id; note
//        task_count and the vfsd entry pid; restore.
// Expect: task_count unchanged; absent id still unresolvable; qe_dr4 pid
//         0; vfsd pid unchanged.
// Depends: daemon::restore_state no-adoption contract
JARVIS_TEST(daemon_restore_no_tcb_adoption_tracker_zero,
            "PRE: none | POST: none") {
    JARVIS_ASSERT(daemon::register_daemon("qe_dr4", "/nonexistent-qe-dr4",
                                          dr4_set_pid, dr4_get_pid));
    const uint64_t idx = daemon_index_of("qe_dr4");
    JARVIS_ASSERT(idx != daemon::MAX_DAEMONS);
    const uint64_t vfsd_idx = daemon_index_of("vfsd");
    JARVIS_ASSERT(vfsd_idx != daemon::MAX_DAEMONS);
    const uint64_t vfsd_pid = daemon::get_entry(vfsd_idx).pid;
    daemon::DaemonEntry saved[daemon::MAX_DAEMONS]{};
    uint64_t saved_num = 0;
    daemon::capture_state(saved, saved_num);
    saved[idx].pid = kAbsentPid;
    const uint64_t tasks_before = Scheduler::task_count();
    daemon::restore_state(saved, saved_num);
    JARVIS_ASSERT_EQ(tasks_before, Scheduler::task_count());
    JARVIS_ASSERT(Scheduler::find_task(kAbsentPid) == nullptr);
    JARVIS_ASSERT_EQ(0ULL, daemon::get_entry(idx).pid);
    JARVIS_ASSERT_EQ(vfsd_pid, daemon::get_entry(vfsd_idx).pid);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #719 restore reconcile - a restart claim is owned by a call frame
//        that the snapshot rewind discards, so restore_state() must clear the
//        claim word; a leaked bit would block that entry for the rest of the
//        boot. Inject an orphaned claim, rewind, observe it clear.
// Input: register qe_dr5 (never spawned); capture; inject a claim bit;
//        restore twice.
// Expect: bit set after inject; cleared by the first restore; second restore
//          idempotent (still clear).
// Depends: daemon::restart_claim_inject_for_test, capture/restore_state
#if defined(CONFIG_DEBUG)
JARVIS_TEST(daemon_restore_clears_restart_claim, "PRE: none | POST: none") {
    JARVIS_ASSERT(daemon::register_daemon("qe_dr5", "/nonexistent-qe-dr5",
                                          dr5_set_pid, dr5_get_pid));
    const uint64_t idx = daemon_index_of("qe_dr5");
    JARVIS_ASSERT(idx != daemon::MAX_DAEMONS);
    daemon::DaemonEntry saved[daemon::MAX_DAEMONS]{};
    uint64_t saved_num = 0;
    daemon::capture_state(saved, saved_num);
    daemon::restart_claim_inject_for_test(idx);
    JARVIS_ASSERT(daemon::restart_claim_busy_for_test(idx));
    daemon::restore_state(saved, saved_num);
    JARVIS_ASSERT(!daemon::restart_claim_busy_for_test(idx));
    // Idempotent: a second rewind leaves it clear as well.
    daemon::restore_state(saved, saved_num);
    JARVIS_ASSERT(!daemon::restart_claim_busy_for_test(idx));
    JARVIS_TEST_PASS();
}
#endif

void register_daemon_restart_crash_tests() {
    Logger::info("Registering daemon restart crash tests");
#if 0
    JARVIS_REGISTER_TEST(daemon_restart_after_cleanup_crash);
#endif
    JARVIS_REGISTER_TEST(daemon_unknown_name_rejected);
    JARVIS_REGISTER_TEST(daemon_terminate_ensure_resurrects);
    JARVIS_REGISTER_TEST(daemon_terminate_wakes_and_zombie_lists);
    JARVIS_REGISTER_TEST(daemon_restart_failure_budget_terminates);
    JARVIS_REGISTER_TEST(daemon_restart_fail_streak_resets_on_success);
    JARVIS_REGISTER_TEST(daemon_restart_budget_snapshot_isolated);
    JARVIS_REGISTER_TEST(daemon_restart_suppressed_under_frozen_pmm);
    JARVIS_REGISTER_TEST(daemon_restart_supervisor_silent_when_latched);
    JARVIS_REGISTER_TEST(daemon_restore_dead_pid_cleared_proxy_zeroed);
    JARVIS_REGISTER_TEST(daemon_restore_live_pid_proxy_rederived);
    JARVIS_REGISTER_TEST(daemon_restore_zero_pid_clears_proxy_residue);
    JARVIS_REGISTER_TEST(daemon_restore_no_tcb_adoption_tracker_zero);
#if defined(CONFIG_DEBUG)
    JARVIS_REGISTER_TEST(daemon_restore_clears_restart_claim);
#endif
}
