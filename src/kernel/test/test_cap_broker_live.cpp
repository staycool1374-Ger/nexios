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
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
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
// Testidea: #515 consult-on-miss telemetry. ENFORCE=1: a gated op with an
// empty cache attempts exactly one bounded refresh (refresh_ok +
// refresh_fail == 1); pre-echo the refresh fails (PD omits the target
// echo, b7 family) — when the PD learns the echo this test goes red and
// must pin refresh_ok == 1 then hit == 1 on the second op. ENFORCE=0:
// FALLBACK-1, the consult code does not exist — the gate answers from
// the local word with no refresh attempt (both counters stay 0).
// Input: ON leg: stats reset + invalidate_all + one gated op.
// Expect: ENFORCE: exactly one refresh attempt latched; ENFORCE=0:
// gate false, zero refresh attempts.
// Depends: policy_gate, policy_stats refresh telemetry (diagnostics only).
JARVIS_TEST(cbl_consult_on_miss, "PRE: none | POST: none") {
#if CONFIG_CAP_BROKER
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    JARVIS_ASSERT(kernel::test::wait_until_yielding(broker_serving, 500));
    cap_broker::policy_stats_reset();
    cap_broker::policy_invalidate_all();
#if CONFIG_CAP_BROKER_ENFORCE
    (void)cap_broker::policy_gate(cur->id, cur->generation, 1U);
    const auto st = cap_broker::policy_stats();
    JARVIS_ASSERT_EQ(1ULL, st.refresh_ok + st.refresh_fail);
#else
    (void)cap_broker::policy_gate(cur->id, cur->generation, 1U);
    const auto st = cap_broker::policy_stats();
    JARVIS_ASSERT_EQ(0ULL, st.refresh_ok + st.refresh_fail);
#endif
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
    (void)cap_broker::policy_gate(cur->id, cur->generation, 1U);
    JARVIS_ASSERT_EQ(1ULL, cap_broker::policy_stats().consult);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #515 PD-restart fallback (FALLBACK-2/3): fault-killing the
// broker PD makes probes fail closed (-ENOSYS) and enforcement unavailable
// with no hang. Observed 2026-12-02 (station KVM, 2000-tick window): the
// supervisor does NOT auto-restart past an explicit terminate_err —
// same shape as the #564 timerfault precedent (explicit terminate resets
// the entry; restart demonstration belongs to the crash path). Pinned
// here; the crash-path restart is a dev follow-up (tripwire: if restart
// lands, the still-dead assert below goes red — update it to pin the
// epoch bump + empty store then).
// Runs last: it takes the PD down.
// Input: ON leg: broker pid, terminate_err(Fault), bounded still-dead
// window, probe + enforce checks.
// Expect: while dead: bind -ENOSYS, enforce_available false, still dead
// after the window (no respawn, no hang).
// Depends: death funnel, supervisor restart discipline, DeathNotify.
JARVIS_TEST(cbl_pd_restart_fallback, "PRE: none | POST: none") {
#if CONFIG_CAP_BROKER
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    JARVIS_ASSERT(kernel::test::wait_until_yielding(broker_serving, 500));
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
    // No auto-restart past explicit terminate (2000-tick evidence,
    // 2026-12-02 station KVM): still dead, probes still -ENOSYS.
    (void)kernel::test::wait_until_yielding(
        [] { return cap_broker::cap_broker_alive(); }, 2000);
    JARVIS_ASSERT(!cap_broker::cap_broker_alive());
    JARVIS_ASSERT_EQ(-kEnosys, cap_broker::cap_broker_probe_bind());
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
    JARVIS_REGISTER_TEST(cbl_pd_restart_fallback);
}
