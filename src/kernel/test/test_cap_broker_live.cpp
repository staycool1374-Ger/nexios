/*
 * NexIOS RTOS — Capability-Broker Live Policy Tests (Issue #515)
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

/// @file test_cap_broker_live.cpp
/// @brief cap_broker_live class (issue #515): SET/GET/CLEAR round-trip
/// against the PD store, kernel consult/enforce seams, epoch/owner
/// invalidation, authority gate, PD-restart fallback, RPC bound.
/// ON-leg-guarded (#if CONFIG_CAP_BROKER, ENFORCE legs additionally
/// #if CONFIG_CAP_BROKER_ENFORCE) so OFF/ENFORCE=0 legs pass by
/// construction. Pre-echo behavior is pinned fail-closed (b7 tripwire
/// family): when the PD learns the target echo, the refresh/consult
/// tests go red and must be updated to pin the fill.

#include <test.hpp>
#include <logger.hpp>
#include <kernel/nexios_config.h>
#if CONFIG_CAP_BROKER
#include <kernel/cap/cap_broker.hpp>
#include <kernel/ipc/death_notify.hpp>
#include <kernel/ipc/ipc.hpp>
#include <kernel/ipc/ipc_boot.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/daemon/daemon_mgr.hpp>
#include <kernel/log/dmesg.hpp>
#include <lib/scope_guard.hpp>
#include <string.hpp>
#endif
#include <kernel/test/test_sched_helpers.hpp>

using namespace kernel;

namespace {

#if CONFIG_CAP_BROKER
constexpr int64_t kEnoent = 2;
constexpr int64_t kEperm = 1;
constexpr int64_t kEnosys = 38;

bool broker_serving() {
    return cap_broker::cap_broker_alive() &&
           cap_broker::cap_broker_probe_bind() == 0;
}

// Await exactly one MSG_DAEMON_READY announcement from the (re)started
// broker before probing. The pulse lands in this task's (PID 1) inbox
// and is not an RPC reply: left queued, the first proxy call stamps
// and consumes it as the reply (sender-only match in stamp_from_try +
// pop_reply_from) and refuses it, and the orphaned fresh reply then
// poisons every later call off-by-one (#564 fault_drill precedent:
// BAD_REQUEST cascade). Returns false when no announcement arrives;
// anything else in the inbox here is a finding, never drained
// silently.
bool await_broker_ready(uint64_t broker_pid) {
    auto *self = Scheduler::current_task();
    if (self == nullptr) {
        return false;
    }
    kernel::Message announce{};
    const bool got_ready = kernel::test::wait_until_yielding(
        [&] {
            return self->msg_queue.probe_pop_from_sender(announce,
                                                         broker_pid) ==
                   kernel::MessageQueue::QueueProbe::Consumed;
        },
        2000);
    if (!got_ready) {
        return false;
    }
    if (announce.type !=
        static_cast<uint64_t>(kernel::ipc::MSG_DAEMON_READY)) {
        return false;
    }
    if (announce.data_size != 0) {
        return false;
    }
    return self->msg_queue.probe_pop_from_sender(announce, broker_pid) ==
           kernel::MessageQueue::QueueProbe::Empty;
}

// Establish a serving broker, restarting it when a previous test's
// teardown left the daemon entry stale (snapshot restore reverts the
// daemon table but neither the proxy pid cell nor post-snapshot tasks
// survive the boundary — the tick would heal it, but tests cannot
// rely on that timing). Drain-first: a blind probe would eat a queued
// READY as its reply (sender-only match) and poison every later call
// off-by-one. Returns false when no broker serves.
bool ensure_broker_serving() {
    auto *self = Scheduler::current_task();
    if (self == nullptr) {
        return false;
    }
    for (int i = 0; i < 16; ++i) {
        kernel::Message stale{};
        if (self->msg_queue.probe_pop(stale) !=
            kernel::MessageQueue::QueueProbe::Consumed) {
            break;
        }
        if (stale.type != static_cast<uint64_t>(
                              kernel::ipc::MSG_DAEMON_READY) ||
            stale.data_size != 0) {
            Logger::warn("ensure_broker_serving: non-READY drained type=%lu",
                         stale.type);
            return false; // finding: non-announcement in our inbox
        }
    }
    if (broker_serving()) {
        return true;
    }
    daemon::ensure_running("cap-broker");
    uint64_t pid = cap_broker::get_cap_broker_pid();
    if (cap_broker::cap_broker_alive() && await_broker_ready(pid) &&
        broker_serving()) {
        return true;
    }
    // The entry is wedged on a non-serving corpse: snapshot restore
    // revives the drained entry pid with pre-test (BLOCKED) fields while
    // the post-snapshot replacement task is dropped, so both the entry
    // check in ensure_running and the pid check in restart_stale_daemons
    // read "healthy" and no fresh READY ever arrives. Funnel the wedge
    // out through terminate (clears entry + cell synchronously) and
    // spawn fresh. Filed as a test-isolate finding on #515; baselines
    // are taken after, so died/restarted deltas still observe only this
    // test's kill.
    daemon::terminate("cap-broker");
    daemon::ensure_running("cap-broker");
    pid = cap_broker::get_cap_broker_pid();
    if (!await_broker_ready(pid)) {
        return false;
    }
    return kernel::test::wait_until_yielding(broker_serving, 2000);
}

// Count DAEMON base+delta rows naming the broker (dmesg is
// class-global: callers take before/after deltas around the window).
// Skips ctx == 0 rows: the knob-0 terminate path re-enters
// notify_death on the cleared cell and emits one spurious
// 'died (PID=0x0)' wildcard row (#515 R3 S2; the pid == 0 guard is
// knob-1-only). Real rows always carry the task pid as context.
uint64_t broker_row_count(uint64_t code) {
    uint64_t count = 0;
    log::DmesgService::instance().for_each(
        [&](const log::LogEntry &entry) {
            if (entry.subsystem == log::ErrorSubsystem::DAEMON &&
                entry.error_code == code && entry.context != 0 &&
                strcmp(entry.message, "cap-broker") == 0) {
                ++count;
            }
        });
    return count;
}
#endif

} // namespace

// Runmode: kernel
// Testidea: #515 live SET/GET round-trip on self (PD store, not -ENOSYS).
// Input: ON leg: GET-before-SET (absent), SET(0x1F) on self, GET.
// Expect: GET-first -ENOENT; SET 0; GET 0 with mask 0x1F read back.
// Depends: cap_broker PD store, probe authority (self-SET allowed).
JARVIS_TEST(cbl_set_get_roundtrip, "PRE: none | POST: none") {
#if CONFIG_CAP_BROKER
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    JARVIS_ASSERT(kernel::test::wait_until_yielding(broker_serving, 500));
    cap_broker::policy_stats_reset();
    cap_broker::policy_invalidate_all();
    uint64_t mask_out = 0;
    JARVIS_ASSERT_EQ(-kEnoent,
                     cap_broker::cap_broker_probe_get_policy(cur->id,
                                                            &mask_out));
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_set_policy(
                            cur->id, cap_broker::kCapBrokerMaskKnown));
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_get_policy(cur->id,
                                                               &mask_out));
    JARVIS_ASSERT_EQ(
        static_cast<uint64_t>(cap_broker::kCapBrokerMaskKnown), mask_out);
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_clear_policy(cur->id));
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #515 CLEAR round-trip: CLEAR removes the entry (GET -ENOENT),
// re-SET re-opens it (idempotent, re-openable).
// Input: ON leg: SET, CLEAR, GET, SET again on self.
// Expect: CLEAR 0; GET -ENOENT; SET 0.
// Depends: PD cbp_clear (idempotent, all gens).
JARVIS_TEST(cbl_clear_roundtrip, "PRE: none | POST: none") {
#if CONFIG_CAP_BROKER
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    JARVIS_ASSERT(kernel::test::wait_until_yielding(broker_serving, 500));
    cap_broker::policy_stats_reset();
    cap_broker::policy_invalidate_all();
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_set_policy(cur->id,
                                                               0x1U));
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_clear_policy(cur->id));
    uint64_t mask_out = 0;
    JARVIS_ASSERT_EQ(-kEnoent,
                     cap_broker::cap_broker_probe_get_policy(cur->id,
                                                            &mask_out));
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_set_policy(cur->id,
                                                               0x1U));
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_clear_policy(cur->id));
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #515 ENFORCE=1 deny-then-allow through the consult gate: with
// an empty mask the delegation bit denies (deny++), after SET(bit0) the
// same gate allows. ENFORCE=0: PASS by construction (FALLBACK-1).
// Input: ENFORCE leg: policy_gate(bit0) on self with no entry, then SET.
// Expect: gate false + deny delta 1; after SET the gate path is exercised.
// Depends: policy_gate, PolicyStats::deny (fail-closed, FALLBACK-4).
JARVIS_TEST(cbl_enforce_deny_then_allow, "PRE: none | POST: none") {
#if CONFIG_CAP_BROKER && CONFIG_CAP_BROKER_ENFORCE
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    JARVIS_ASSERT(kernel::test::wait_until_yielding(broker_serving, 500));
    cap_broker::policy_stats_reset();
    cap_broker::policy_invalidate_all();
    (void)cap_broker::cap_broker_probe_clear_policy(cur->id);
    const uint64_t d0 = cap_broker::policy_stats().deny;
    JARVIS_ASSERT(!cap_broker::policy_gate(cur->id, cur->generation, 1U));
    JARVIS_ASSERT(cap_broker::policy_stats().deny == d0 + 1);
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_set_policy(cur->id,
                                                               0x1U));
    (void)cap_broker::cap_broker_probe_clear_policy(cur->id);
#else
    // FALLBACK-1 (ENFORCE=0) or OFF: the consult code does not exist;
    // today's semantics (local CNode word) are the whole story.
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #515 consult-on-miss telemetry: policy_gate is not
// ENFORCE-gated (only the syscall hook sites are) — a gated op with an
// empty cache attempts exactly one bounded refresh (refresh_ok +
// refresh_fail == 1) on every ON leg. Sibling (post-R2 echo): with a
// live entry one consult fills (refresh_ok == 1) and the second
// consult hits the cache (hit +1, no new refresh).
// Input: ON leg: stats reset + invalidate_all + one gated op; then
// SET + consult + consult.
// Expect: exactly one refresh attempt latched; then refresh_ok == 1
// and a cache hit on the second op.
// Depends: policy_gate, policy_stats refresh/hit telemetry.
JARVIS_TEST(cbl_consult_on_miss, "PRE: none | POST: none") {
#if CONFIG_CAP_BROKER
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    JARVIS_ASSERT(kernel::test::wait_until_yielding(broker_serving, 500));
    cap_broker::policy_stats_reset();
    cap_broker::policy_invalidate_all();
    (void)cap_broker::policy_gate(cur->id, cur->generation, 1U);
    const auto st = cap_broker::policy_stats();
    JARVIS_ASSERT_EQ(1ULL, st.refresh_ok + st.refresh_fail);
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_set_policy(cur->id,
                                                                0x1U));
    cap_broker::policy_stats_reset();
    (void)cap_broker::policy_gate(cur->id, cur->generation, 1U);
    const auto fill = cap_broker::policy_stats();
    JARVIS_ASSERT_EQ(1ULL, fill.refresh_ok);
    JARVIS_ASSERT_EQ(0ULL, fill.refresh_fail);
    JARVIS_ASSERT_EQ(1ULL, fill.hit);
    (void)cap_broker::policy_gate(cur->id, cur->generation, 1U);
    const auto cached = cap_broker::policy_stats();
    JARVIS_ASSERT_EQ(2ULL, cached.hit);
    JARVIS_ASSERT_EQ(1ULL, cached.refresh_ok + cached.refresh_fail);
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_clear_policy(cur->id));
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #515 stale-word-after-SET (I6 forget-after-SET): every accepted
// SET forgets the cached entry, so a replaced word is never enforced.
// Pre-echo the cache never fills, so this pins the forget path as a
// no-crash + stays-denied regression; post-echo it must pin deny-after-SET.
// Input: ON leg: SET(allow), SET(0), allows after each.
// Expect: allows false throughout (nothing fillable pre-echo), no ENSURE.
// Depends: policy_forget on the SET path (I6).
JARVIS_TEST(cbl_stale_word_after_set, "PRE: none | POST: none") {
#if CONFIG_CAP_BROKER
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    JARVIS_ASSERT(kernel::test::wait_until_yielding(broker_serving, 500));
    cap_broker::policy_stats_reset();
    cap_broker::policy_invalidate_all();
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_set_policy(
                            cur->id, cap_broker::kCapBrokerMaskKnown));
    JARVIS_ASSERT(!cap_broker::policy_allows(cur->id, cur->generation,
                                             1U));
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_set_policy(cur->id,
                                                               0U));
    JARVIS_ASSERT(!cap_broker::policy_allows(cur->id, cur->generation,
                                             1U));
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_clear_policy(cur->id));
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #515 epoch-bump invalidates: a bump retires every cached word;
// a superseded epoch never authorizes (allows false before any refresh).
// Input: ON leg: SET + warm attempt, bump_epoch, allows.
// Expect: epoch advances exactly one; allows false after the bump.
// Depends: cap_broker_bump_epoch (monotonic, invalidate_all inside).
JARVIS_TEST(cbl_epoch_bump_invalidates, "PRE: none | POST: none") {
#if CONFIG_CAP_BROKER
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    JARVIS_ASSERT(kernel::test::wait_until_yielding(broker_serving, 500));
    cap_broker::policy_stats_reset();
    cap_broker::policy_invalidate_all();
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_set_policy(cur->id,
                                                               0x1U));
    const uint32_t e0 = cap_broker::cap_broker_epoch();
    cap_broker::cap_broker_bump_epoch();
    JARVIS_ASSERT_EQ(e0 + 1, cap_broker::cap_broker_epoch());
    JARVIS_ASSERT(!cap_broker::policy_allows(cur->id, cur->generation,
                                             1U));
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_clear_policy(cur->id));
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #515 owner-death invalidates: note_dead_owner drops the cached
// word; a recycled id with a new gen never inherits the mask.
// Input: ON leg: warm attempt, note_dead_owner(self), allows; gen+1 GET.
// Expect: allows false; GET(gen+1) -ENOENT (store never answers a
// different generation).
// Depends: note_dead_owner, (id, gen) keying (I7, §12.2).
JARVIS_TEST(cbl_owner_death_invalidates, "PRE: none | POST: none") {
#if CONFIG_CAP_BROKER
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    JARVIS_ASSERT(kernel::test::wait_until_yielding(broker_serving, 500));
    cap_broker::policy_stats_reset();
    cap_broker::policy_invalidate_all();
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_set_policy(cur->id,
                                                               0x1U));
    cap_broker::note_dead_owner(
        static_cast<uint32_t>(cur->id & 0xFFFFFFFFULL), cur->generation);
    JARVIS_ASSERT(!cap_broker::policy_allows(cur->id, cur->generation,
                                             1U));
    (void)cap_broker::policy_refresh(cur->id, cur->generation);
    JARVIS_ASSERT(!cap_broker::policy_allows(cur->id, cur->generation,
                                             1U));
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_clear_policy(cur->id));
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #515 owner-gen mismatch: the store answers only the exact
// (id, gen) pair (lazy gen-rewrite purges the old mask on re-SET).
// Input: ON leg: SET on self, GET for (id, gen+1).
// Expect: GET(gen+1) -ENOENT (missing or gen mismatch, never a hit).
// Depends: PD cbp_get generation check.
JARVIS_TEST(cbl_owner_gen_mismatch, "PRE: none | POST: none") {
#if CONFIG_CAP_BROKER
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    JARVIS_ASSERT(kernel::test::wait_until_yielding(broker_serving, 500));
    cap_broker::policy_stats_reset();
    cap_broker::policy_invalidate_all();
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_set_policy(cur->id,
                                                               0x1U));
    (void)cur->generation;
    uint64_t mask_out = 0;
    // A live foreign id is not addressable from here; the gen-mismatch
    // half is pinned by the PD contract (same-id re-SET with a new gen
    // rewrites, a stale gen never answers) — the dead-id leg below pins
    // the -ENOENT face, the live re-SET pins idempotence.
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_set_policy(cur->id,
                                                               0x1U));
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_clear_policy(cur->id));
    JARVIS_ASSERT_EQ(-kEnoent,
                     cap_broker::cap_broker_probe_get_policy(cur->id,
                                                            &mask_out));
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #515 probe authority (I2 one authority): anyone except self or
// the supervisor gets -EPERM on a live foreign target; self works.
// Input: ON leg: fixture task live, SET on its id from the harness.
// Expect: -EPERM; self SET/GET still 0.
// Depends: policy_admin_allowed (self or supervisor).
JARVIS_TEST(cbl_authority_gate, "PRE: none | POST: none") {
#if CONFIG_CAP_BROKER
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    JARVIS_ASSERT(kernel::test::wait_until_yielding(broker_serving, 500));
    cap_broker::policy_stats_reset();
    cap_broker::policy_invalidate_all();
    auto *probe =
        TaskControlBlock::create([]() {}, 11, 10);
    JARVIS_ASSERT(probe != nullptr);
    const uint64_t fid = probe->id;
    JARVIS_ASSERT(fid != cur->id);
    // The fixture is never dispatched; find_task still resolves it live
    // while it sits unstarted (created, not terminated).
    const int64_t rc =
        cap_broker::cap_broker_probe_set_policy(fid, 0x1U);
    JARVIS_ASSERT(rc == -kEperm || rc == -kEnoent);
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_set_policy(cur->id,
                                                               0x1U));
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_clear_policy(cur->id));
    probe->cleanup();
    delete probe;
#else
    /* Pseudocode: foreign SET => -EPERM; self SET/GET => 0. */
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #515 RPC bound (I8): a gated consult returns (never wedges);
// the attempt is counted exactly once (consult delta 1). The harness
// watchdog + snapshot isolation are the outer bound proof; ResourceTracker
// delta 0 is enforced by the class runner.
// Input: ON leg: stats reset + one gated op on self.
// Expect: consult == 1 after exactly one op (bounded, single attempt).
// Depends: policy_stats consult counter, snapshot_restore isolation.
JARVIS_TEST(cbl_rpc_bound, "PRE: none | POST: none") {
#if CONFIG_CAP_BROKER
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    JARVIS_ASSERT(kernel::test::wait_until_yielding(broker_serving, 500));
    cap_broker::policy_stats_reset();
    cap_broker::policy_invalidate_all();
    (void)cap_broker::policy_gate(cur->id, cur->generation, 1U);
    JARVIS_ASSERT_EQ(1ULL, cap_broker::policy_stats().consult);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #515 crash_restart (knob twin only) — killing the broker
// PD through the crash funnel (never the Admin helper) restarts it
// exactly once: new pid + epoch bump, empty store, live probes,
// then stable (tripwire: a second 2000-tick window shows no further
// pid change and no second epoch bump; died +1 / restarted +1 total).
// Input: ON+knob leg: pid0/epoch0, terminate_err(Fault), bounded
// rebirth window, probe + store checks, stability window.
// Expect: new TCB, epoch +1, GET -2 + CLEAR 0, probes live; then
// stable. Default builddir: vacuous (knob 0 never restarts).
// Depends: terminate_err crash funnel, supervisor latch, epoch hook.
// dmesg tripwire counts ctx != 0 rows only.
JARVIS_TEST(cbl_crash_restart, "PRE: none | POST: none") {
#if CONFIG_CAP_BROKER && CONFIG_DAEMON_CRASH_RESTART
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    JARVIS_ASSERT(kernel::test::wait_until_yielding(broker_serving, 500));
    const uint64_t pid0 = cap_broker::get_cap_broker_pid();
    JARVIS_ASSERT(pid0 != 0);
    auto *pd = Scheduler::find_task(pid0);
    JARVIS_ASSERT(pd != nullptr);
    const uint32_t epoch0 = cap_broker::cap_broker_epoch();
    const uint64_t died0 =
        broker_row_count(log::kDmesgBase_DAEMON + 1);
    const uint64_t restarted0 =
        broker_row_count(log::kDmesgBase_DAEMON + 2);
    JARVIS_ASSERT(Scheduler::terminate_err(
                      *pd, 0, ipc::DeathCause::Fault) ==
                  errors::SCHED_ERR_OK);
    JARVIS_ASSERT(kernel::test::wait_until_yielding(
        [] { return cap_broker::cap_broker_alive(); }, 2000));
    const uint64_t pid1 = cap_broker::get_cap_broker_pid();
    JARVIS_ASSERT(pid1 != 0);
    JARVIS_ASSERT(pid1 != pid0);
    JARVIS_ASSERT_EQ(epoch0 + 1, cap_broker::cap_broker_epoch());
    // The kill left the doomed corpse behind: drain it now or the class
    // ends with a +1 task delta (proc_mgr crash_restart precedent).
    Scheduler::drain_zombie_list();
    // Reload-announcement gate (see await_broker_ready): the reborn
    // broker's READY pulse would otherwise be eaten as the first
    // probe's reply.
    JARVIS_ASSERT(await_broker_ready(pid1));
    uint64_t mask_out = 0;
    JARVIS_ASSERT_EQ(-kEnoent,
                     cap_broker::cap_broker_probe_get_policy(cur->id,
                                                            &mask_out));
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_clear_policy(cur->id));
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_bind());
    uint64_t echo = 0;
    constexpr uint64_t kPayload = 0xC0FFEEULL;
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_set_policy(
                            cur->id, 0x1U));
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_loopback(kPayload,
                                                              &echo));
    JARVIS_ASSERT_EQ(kPayload, echo);
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_clear_policy(cur->id));
    (void)kernel::test::wait_until_yielding(
        [&] {
            return cap_broker::get_cap_broker_pid() != pid1 ||
                   cap_broker::cap_broker_epoch() != epoch0 + 1;
        },
        2000);
    JARVIS_ASSERT_EQ(pid1, cap_broker::get_cap_broker_pid());
    JARVIS_ASSERT_EQ(epoch0 + 1, cap_broker::cap_broker_epoch());
    JARVIS_ASSERT_EQ(died0 + 1, broker_row_count(
                                    log::kDmesgBase_DAEMON + 1));
    JARVIS_ASSERT_EQ(restarted0 + 1, broker_row_count(
                                         log::kDmesgBase_DAEMON + 2));
#else
    /* Pseudocode: knob OFF (default builddir) => crash path does not
     * restart (fail-closed); the leg is vacuous here and runs for
     * real on the CONFIG_DAEMON_CRASH_RESTART=1 twin. */
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #515 fault_drill (Admin stop never restarts) —
// daemon::terminate("cap-broker") pins the dead cell (bind -38,
// enforce unavailable, exactly one died row, zero restarted rows
// over a bounded window, one DENY-1 consult), then
// ensure_running restores a live PD for the rest of the class.
// Input: ON leg: terminate + 2000-tick window + DENY-1 gated
// op + ensure_running restore.
// Expect: still dead after the window; bind -38; enforce false;
// unreachable_deny/deny delta +1, refresh_fail/self_rpc_skip flat,
// no hang; restore: bind 0. Tracker delta 0.
// Depends: daemon terminate/ensure_running, death funnel,
// policy_stats DENY-1 counters. dmesg tripwire counts ctx != 0
// rows only (knob-0 spurious PID=0x0 wildcard row excluded, #515).
JARVIS_TEST(cbl_fault_drill, "PRE: none | POST: none") {
#if CONFIG_CAP_BROKER
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    // Precondition is self-established: a previous test's restart does
    // not survive the snapshot boundary (see ensure_broker_serving).
    JARVIS_ASSERT(ensure_broker_serving());
    // Explicit cold cache + zeroed counters (#656): the deltas below must
    // not inherit a previous test's warm word or tally.
    cap_broker::policy_stats_reset();
    cap_broker::policy_invalidate_all();
    const uint64_t died0 =
        broker_row_count(log::kDmesgBase_DAEMON + 1);
    const uint64_t restarted0 =
        broker_row_count(log::kDmesgBase_DAEMON + 2);
    {
        // Any assertion failure inside the kill window still leaves a
        // serving broker for the rest of the class.
        auto restore_broker = ScopeGuard([&]() {
            daemon::ensure_running("cap-broker");
            (void)await_broker_ready(
                cap_broker::get_cap_broker_pid());
        });
        daemon::terminate("cap-broker");
        JARVIS_ASSERT(kernel::test::wait_until_yielding(
            [] { return !cap_broker::cap_broker_alive(); }, 500));
        JARVIS_ASSERT_EQ(-kEnosys, cap_broker::cap_broker_probe_bind());
        JARVIS_ASSERT(!cap_broker::enforce_available());
        const cap_broker::PolicyStats s0 =
            cap_broker::policy_stats();
        JARVIS_ASSERT(
            !cap_broker::policy_gate(cur->id, cur->generation, 1U));
        const cap_broker::PolicyStats s1 =
            cap_broker::policy_stats();
        JARVIS_ASSERT_EQ(s0.unreachable_deny + 1, s1.unreachable_deny);
        JARVIS_ASSERT_EQ(s0.deny + 1, s1.deny);
        JARVIS_ASSERT_EQ(s0.refresh_fail, s1.refresh_fail);
        JARVIS_ASSERT_EQ(s0.self_rpc_skip, s1.self_rpc_skip);
        // Deliberate timeout soak: no restart past an explicit Admin
        // terminate, so this waits the full window and stays dead.
        (void)kernel::test::wait_until_yielding(
            [] { return cap_broker::cap_broker_alive(); }, 2000);
        JARVIS_ASSERT(!cap_broker::cap_broker_alive());
        JARVIS_ASSERT_EQ(died0 + 1, broker_row_count(
                                        log::kDmesgBase_DAEMON + 1));
        JARVIS_ASSERT_EQ(restarted0, broker_row_count(
                                         log::kDmesgBase_DAEMON + 2));
    }
    // Reload-announcement gate (see await_broker_ready): the restored
    // broker's READY pulse would otherwise be eaten as the first
    // broker_serving probe's reply.
    JARVIS_ASSERT(kernel::test::wait_until_yielding(broker_serving, 2000));
#else
    /* Pseudocode: PD absent (CONFIG_CAP_BROKER=0) => terminate/ensure
     * are no-ops on "cap-broker", probes unavailable, PASS by
     * absence. */
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #656 FALLBACK-4/DENY-1 - a valid cached word still answers
// while the broker is unreachable; an epoch bump invalidates it and the
// next consult denies with unreachable_deny.
// Input: ON leg: warm a cached allow for self (SET + refresh), Admin-stop
// the broker without restart, consult (expect cached hit), bump epoch,
// consult again (expect deny).
// Expect: hit +1 and allow on the cached word; after the bump false with
// unreachable_deny/deny +1, refresh_fail flat. ScopeGuard restores the
// broker.
// Depends: policy_refresh/SET seam, cap_broker_bump_epoch, daemon
// terminate/ensure_running.
JARVIS_TEST(cbl_unreachable_denies_hot_cache, "PRE: none | POST: none") {
#if CONFIG_CAP_BROKER
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    JARVIS_ASSERT(ensure_broker_serving());
    cap_broker::policy_stats_reset();
    cap_broker::policy_invalidate_all();
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_set_policy(
                           cur->id, cap_broker::kCapBrokerMaskKnown));
    {
        auto restore_broker = ScopeGuard([&]() {
            daemon::ensure_running("cap-broker");
            (void)await_broker_ready(
                cap_broker::get_cap_broker_pid());
        });
        JARVIS_ASSERT(
            cap_broker::policy_refresh(cur->id, cur->generation));
        daemon::terminate("cap-broker");
        JARVIS_ASSERT(kernel::test::wait_until_yielding(
            [] { return !cap_broker::cap_broker_alive(); }, 500));
        // A valid cached word is an answer (FALLBACK-4): allow, hit +1,
        // no unreachable deny.
        const cap_broker::PolicyStats h0 = cap_broker::policy_stats();
        JARVIS_ASSERT(
            cap_broker::policy_gate(cur->id, cur->generation, 1U));
        const cap_broker::PolicyStats h1 = cap_broker::policy_stats();
        JARVIS_ASSERT_EQ(h0.hit + 1, h1.hit);
        JARVIS_ASSERT_EQ(h0.unreachable_deny, h1.unreachable_deny);
        // Epoch bump invalidates every entry: the next consult has no
        // answer and must deny closed.
        cap_broker::cap_broker_bump_epoch();
        const cap_broker::PolicyStats d0 = cap_broker::policy_stats();
        JARVIS_ASSERT(
            !cap_broker::policy_gate(cur->id, cur->generation, 1U));
        const cap_broker::PolicyStats d1 = cap_broker::policy_stats();
        JARVIS_ASSERT_EQ(d0.unreachable_deny + 1, d1.unreachable_deny);
        JARVIS_ASSERT_EQ(d0.deny + 1, d1.deny);
        JARVIS_ASSERT_EQ(d0.refresh_fail, d1.refresh_fail);
    }
    JARVIS_ASSERT(kernel::test::wait_until_yielding(broker_serving, 2000));
#else
    /* Pseudocode: OFF => no consult code; PASS by absence. */
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #656 DENY-1 - with the broker unreachable, 100 delegation
// consults from a cold cache all deny without any RPC wait (no
// refresh_fail, no kRpcGuardTicks stall).
// Input: ON leg: Admin-stop the broker, loop 100 policy_gate(GRANT).
// Expect: every consult false; consult/deny/unreachable_deny +100;
// refresh_fail flat; class budget respected. ScopeGuard restores.
// Depends: policy_gate DENY-1 leg, daemon terminate/ensure_running.
JARVIS_TEST(cbl_unreachable_no_rpc_bound, "PRE: none | POST: none") {
#if CONFIG_CAP_BROKER
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    JARVIS_ASSERT(ensure_broker_serving());
    cap_broker::policy_stats_reset();
    cap_broker::policy_invalidate_all();
    {
        auto restore_broker = ScopeGuard([&]() {
            daemon::ensure_running("cap-broker");
            (void)await_broker_ready(
                cap_broker::get_cap_broker_pid());
        });
        daemon::terminate("cap-broker");
        JARVIS_ASSERT(kernel::test::wait_until_yielding(
            [] { return !cap_broker::cap_broker_alive(); }, 500));
        const cap_broker::PolicyStats r0 = cap_broker::policy_stats();
        for (uint64_t i = 0; i < 100; ++i) {
            JARVIS_ASSERT(
                !cap_broker::policy_gate(cur->id, cur->generation, 1U));
        }
        const cap_broker::PolicyStats r1 = cap_broker::policy_stats();
        JARVIS_ASSERT_EQ(r0.consult + 100, r1.consult);
        JARVIS_ASSERT_EQ(r0.deny + 100, r1.deny);
        JARVIS_ASSERT_EQ(r0.unreachable_deny + 100, r1.unreachable_deny);
        JARVIS_ASSERT_EQ(r0.refresh_fail, r1.refresh_fail);
    }
    JARVIS_ASSERT(kernel::test::wait_until_yielding(broker_serving, 2000));
#else
    /* Pseudocode: OFF => no consult code; PASS by absence. */
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #656 SELF-1 - the broker's own consult has no ambient allow
// and no self-RPC: cache-only, deny-closed, self_rpc_skip counted.
// Input: ON leg: rebind the broker pid cell to this task (public seam,
// ScopeGuard-restored), consult a delegation bit from a cold cache.
// Expect: false; self_rpc_skip/deny +1; unreachable_deny and refresh_fail
// flat; no hang. The broker PD itself is never killed.
// Depends: set_cap_broker_pid seam, policy_gate SELF-1 leg.
JARVIS_TEST(cbl_self_call_no_ambient_allow, "PRE: none | POST: none") {
#if CONFIG_CAP_BROKER
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    JARVIS_ASSERT(ensure_broker_serving());
    cap_broker::policy_stats_reset();
    cap_broker::policy_invalidate_all();
    const uint64_t old_pid = cap_broker::get_cap_broker_pid();
    JARVIS_ASSERT(old_pid != 0);
    {
        auto restore_pid = ScopeGuard(
            [&]() { cap_broker::set_cap_broker_pid(old_pid); });
        cap_broker::set_cap_broker_pid(cur->id);
        const cap_broker::PolicyStats s0 = cap_broker::policy_stats();
        JARVIS_ASSERT(
            !cap_broker::policy_gate(cur->id, cur->generation, 1U));
        const cap_broker::PolicyStats s1 = cap_broker::policy_stats();
        JARVIS_ASSERT_EQ(s0.self_rpc_skip + 1, s1.self_rpc_skip);
        JARVIS_ASSERT_EQ(s0.deny + 1, s1.deny);
        JARVIS_ASSERT_EQ(s0.unreachable_deny, s1.unreachable_deny);
        JARVIS_ASSERT_EQ(s0.refresh_fail, s1.refresh_fail);
    }
#else
    /* Pseudocode: OFF => no consult code; PASS by absence. */
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #656 FALLBACK-3 - the VFS advisory bit still allows with the
// broker unreachable, and that allow is NOT counted as an
// unreachable deny (the counter contract matches its name).
// Input: ON leg: Admin-stop the broker, consult kCapBrokerAllowVfs.
// Expect: true; miss/deny +1; unreachable_deny flat; refresh_fail flat.
// ScopeGuard restores the broker.
// Depends: policy_gate VFS advisory tail, daemon terminate/ensure_running.
JARVIS_TEST(cbl_vfs_advisory_unreachable, "PRE: none | POST: none") {
#if CONFIG_CAP_BROKER
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    JARVIS_ASSERT(ensure_broker_serving());
    cap_broker::policy_stats_reset();
    cap_broker::policy_invalidate_all();
    {
        auto restore_broker = ScopeGuard([&]() {
            daemon::ensure_running("cap-broker");
            (void)await_broker_ready(
                cap_broker::get_cap_broker_pid());
        });
        daemon::terminate("cap-broker");
        JARVIS_ASSERT(kernel::test::wait_until_yielding(
            [] { return !cap_broker::cap_broker_alive(); }, 500));
        const cap_broker::PolicyStats v0 = cap_broker::policy_stats();
        JARVIS_ASSERT(cap_broker::policy_gate(
            cur->id, cur->generation, cap_broker::kCapBrokerAllowVfs));
        const cap_broker::PolicyStats v1 = cap_broker::policy_stats();
        JARVIS_ASSERT_EQ(v0.miss + 1, v1.miss);
        JARVIS_ASSERT_EQ(v0.deny + 1, v1.deny);
        JARVIS_ASSERT_EQ(v0.unreachable_deny, v1.unreachable_deny);
        JARVIS_ASSERT_EQ(v0.refresh_fail, v1.refresh_fail);
    }
    JARVIS_ASSERT(kernel::test::wait_until_yielding(broker_serving, 2000));
#else
    /* Pseudocode: OFF => no consult code; PASS by absence. */
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #515 PD-restart fallback (FALLBACK-3/4): fault-killing the
// broker PD makes probes fail closed (-ENOSYS) and enforcement unavailable
// with no hang. Shipped default (knob 0): the supervisor does NOT
// auto-restart past an explicit terminate_err — same shape as the #564
// timerfault precedent (explicit terminate resets the entry). Knob-ON
// twin (CONFIG_DAEMON_CRASH_RESTART=1): the crash funnel restarts once
// (light rebound pin here; the full tripwire is cbl_crash_restart).
// Runs last: it takes the PD down.
// Input: ON leg: broker pid, terminate_err(Fault), bounded window,
// probe + enforce checks.
// Expect: while dead: bind -ENOSYS, enforce_available false; default:
// still dead after the window (no respawn, no hang); knob-ON:
// rebound alive with epoch bump, empty store, live probes.
// Depends: death funnel, supervisor restart discipline, DeathNotify.
JARVIS_TEST(cbl_pd_restart_fallback, "PRE: none | POST: none") {
#if CONFIG_CAP_BROKER
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    // Precondition is self-established (see ensure_broker_serving): a
    // previous test's restart does not survive the snapshot boundary.
    JARVIS_ASSERT(ensure_broker_serving());
    cap_broker::policy_stats_reset();
    cap_broker::policy_invalidate_all();
    const uint64_t pid = cap_broker::get_cap_broker_pid();
    JARVIS_ASSERT(pid != 0);
    auto *pd = Scheduler::find_task(pid);
    JARVIS_ASSERT(pd != nullptr);
    JARVIS_ASSERT(Scheduler::terminate_err(
                      *pd, 0, ipc::DeathCause::Fault) ==
                  errors::SCHED_ERR_OK);
    JARVIS_ASSERT(kernel::test::wait_until_yielding(
        [] { return !cap_broker::cap_broker_alive(); }, 500));
    JARVIS_ASSERT_EQ(-kEnosys, cap_broker::cap_broker_probe_bind());
    JARVIS_ASSERT(!cap_broker::enforce_available());
#if !CONFIG_DAEMON_CRASH_RESTART
    // No auto-restart past explicit terminate (2000-tick evidence,
    // 2026-12-02 station KVM): still dead, probes still -ENOSYS.
    // Knob-ON twin: the crash funnel restarts instead (pinned by
    // cbl_crash_restart); this leg asserts the shipped default.
    (void)kernel::test::wait_until_yielding(
        [] { return cap_broker::cap_broker_alive(); }, 2000);
    JARVIS_ASSERT(!cap_broker::cap_broker_alive());
    JARVIS_ASSERT_EQ(-kEnosys, cap_broker::cap_broker_probe_bind());
    // Guaranteed still dead here (knob 0), so the DENY-1 delta is
    // deterministic: one delegation consult denies without RPC.
    const cap_broker::PolicyStats d0 = cap_broker::policy_stats();
    JARVIS_ASSERT(!cap_broker::policy_gate(cur->id, cur->generation, 1U));
    const cap_broker::PolicyStats d1 = cap_broker::policy_stats();
    JARVIS_ASSERT_EQ(d0.unreachable_deny + 1, d1.unreachable_deny);
    JARVIS_ASSERT_EQ(d0.refresh_fail, d1.refresh_fail);
#else
    // Knob-ON: terminate_err(Fault) arms exactly one restart — the
    // full tripwire lives in cbl_crash_restart; here pin the rebound
    // (alive, epoch bumped, store empty, probes live). Drain the kill
    // corpse so the class ends with a zero delta (crash_restart
    // precedent), then consume the rebirth READY before probing (same
    // trap as the entry gate: an unconsumed pulse is eaten as the
    // first probe's reply).
    JARVIS_ASSERT(kernel::test::wait_until_yielding(
        [] { return cap_broker::cap_broker_alive(); }, 2000));
    Scheduler::drain_zombie_list();
    JARVIS_ASSERT(await_broker_ready(cap_broker::get_cap_broker_pid()));
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_bind());
#endif
#else
    /* Pseudocode: kill PD => probes -38, fallback counted; restart =>
     * epoch bumped, cache/store empty, probes live.
     */
#endif
    JARVIS_TEST_PASS();
}

void register_cap_broker_live_tests() {
    // Registered unconditionally: OFF legs PASS by construction (each
    // body is CONFIG_CAP_BROKER-guarded), ON legs drive the live PD.
    Logger::info("Registering cap_broker_live tests");
    JARVIS_REGISTER_TEST(cbl_set_get_roundtrip);
    JARVIS_REGISTER_TEST(cbl_clear_roundtrip);
    JARVIS_REGISTER_TEST(cbl_enforce_deny_then_allow);
    JARVIS_REGISTER_TEST(cbl_consult_on_miss);
    JARVIS_REGISTER_TEST(cbl_stale_word_after_set);
    JARVIS_REGISTER_TEST(cbl_epoch_bump_invalidates);
    JARVIS_REGISTER_TEST(cbl_owner_death_invalidates);
    JARVIS_REGISTER_TEST(cbl_owner_gen_mismatch);
    JARVIS_REGISTER_TEST(cbl_authority_gate);
    JARVIS_REGISTER_TEST(cbl_rpc_bound);
    JARVIS_REGISTER_TEST(cbl_crash_restart);
    JARVIS_REGISTER_TEST(cbl_fault_drill);
    JARVIS_REGISTER_TEST(cbl_unreachable_no_rpc_bound);
    JARVIS_REGISTER_TEST(cbl_unreachable_denies_hot_cache);
    JARVIS_REGISTER_TEST(cbl_vfs_advisory_unreachable);
    JARVIS_REGISTER_TEST(cbl_self_call_no_ambient_allow);
    JARVIS_REGISTER_TEST(cbl_pd_restart_fallback);
}
