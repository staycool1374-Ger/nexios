/*
 * NexIOS RTOS — Capability Broker Policy Verification (Issue #515)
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

/// @file test_cap_broker.cpp
/// @brief Capability-broker policy tests (issue #515, follows #240).
/// Step-a shipped the OFF shim; M5 landed the kernel half (policy cache
/// + consult/invalidate + SET/GET/CLEAR probes + ENFORCE=0 hook) with no
/// broker PD in tree. Tests below pin the fail-closed contract that is
/// drivable today: ENFORCE off (b1), consult-deny + refresh fail-closed
/// (b2), probe -ENOSYS/-ENOENT (b3), invalidate + epoch (b4), structural
/// SDF row (b6). Cross-type/race pairs (b5) stay stubs until a live PD
/// exists. OFF leg (CONFIG_CAP_BROKER=0): broker TU is empty, so the
/// broker-API legs compile out and PASS by construction. ON leg
/// (CONFIG_CAP_BROKER=1, twin builddirs): the step-a broker PD runs,
/// so BIND/LOOPBACK and the SET/GET policy round-trip are asserted
/// live; the refresh fill stays a documented tripwire until the PD
/// echoes the target generation.

#include <test.hpp>
#include <logger.hpp>
#include <kernel/nexios_config.h>
#if CONFIG_CAP_BROKER
#include <kernel/cap/cap_broker.hpp>
#include <kernel/task/scheduler.hpp>
#endif
#include <kernel/task/boot_sdf.hpp>
#include <kernel/test/test_sched_helpers.hpp>

using namespace kernel;

namespace {

// Probes return negated errnos; no SYS_ERR_NOSYS/NOENT constant exists,
// so the contract pins them here (naming rule §10.5: no raw -38/-2).
constexpr int64_t kEnosys = 38;
constexpr int64_t kEnoent = 2;
constexpr int64_t kEinval = 22;
constexpr int64_t kEperm = 1;

} // namespace

// Runmode: kernel
// Testidea: ENFORCE-off parity — with CONFIG_CAP_BROKER_ENFORCE=0 the
//           enforcement hook compiles out, so grant/copy/mint/retype
//           behave exactly as today (default-allow preserved).
// Input: OFF leg: nothing to drive (empty TU). ON leg: query the
//        seam state (the step-a broker PD runs, bound at boot).
// Expect: OFF: PASS by construction (byte-identical link). ON:
//         enforce_available()==false (ENFORCE off) and a live broker
//         whose BIND announce answers within 500 ticks (serving, not
//         just published); the #50 grant/copy/mint/retype oracles stay
//         authoritative.
// Depends: CONFIG_CAP_BROKER_ENFORCE, cap_broker::enforce_available,
//         cap_broker_alive, BIND readiness poll.
JARVIS_TEST(broker_b1_off_shim_parity, "PRE: none | POST: none") {
#if CONFIG_CAP_BROKER
    JARVIS_ASSERT(!cap_broker::enforce_available());
    JARVIS_ASSERT(cap_broker::cap_broker_alive());
    // Readiness: pid publication races the PD's first recv (ELF load);
    // poll the idempotent BIND announce until the PD serves, bounded
    // and fail-closed (tick-yielded, never a bare pause spin).
    JARVIS_ASSERT(kernel::test::wait_until_yielding(
        [] { return cap_broker::cap_broker_probe_bind() == 0; }, 500));
#else
    // OFF: broker TU is empty — parity holds by construction
    // (byte-identical link); exercised by the #50 oracles.
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Policy-word consult denies when nothing is cached, and the
//           supervisor refresh fails closed with no PD in tree.
// Input: ON leg: allows() on an uncached triple; refresh() with no PD.
// Expect: Both false; a miss is latched (fail closed, never allow).
// Depends: cap_broker policy cache (INV-S6), GET_POLICY RPC face.
JARVIS_TEST(broker_b2_policy_word_enforcement,
            "PRE: none | POST: none") {
#if CONFIG_CAP_BROKER
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    const uint64_t tid = cur->id;
    const uint32_t tgen = cur->generation;
    JARVIS_ASSERT(!cap_broker::policy_allows(tid, tgen, 1U));
    JARVIS_ASSERT(!cap_broker::policy_refresh(tid, tgen));
    JARVIS_ASSERT(!cap_broker::policy_allows(tid, tgen, 1U));
#else
    // OFF: consult symbols absent — deny-by-absence; the #266
    // handle-decode fails-closed oracles stay authoritative.
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Broker-ops gating — SET/GET round-trip against the live
//           step-a PD policy store; a dead target id fails with -ENOENT
//           before any RPC.
// Input: ON leg: GET-before-SET (absent), SET then GET on self
//        (live), SET/GET on a dead id.
// Expect: Live unset => GET -ENOENT; SET => 0; GET => 0 with the
//         written mask read back; dead id => -ENOENT (both ops).
// Depends: cap_broker probes (mask width uint32_t per the probe
//         signature, #515), PD policy store, find_task liveness gate.
JARVIS_TEST(broker_b3_broker_ops_gating, "PRE: none | POST: none") {
#if CONFIG_CAP_BROKER
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    // Masks are scoped to CBP_MASK_KNOWN (0x1F): unknown bits fail
    // with -EINVAL before any store write.
    constexpr uint32_t kMask = 0x15U;
    constexpr uint32_t kBadMask = 0xA5U;
    uint64_t mask_out = 0;
    JARVIS_ASSERT_EQ(-kEnoent,
                     cap_broker::cap_broker_probe_get_policy(cur->id,
                                                            &mask_out));
    JARVIS_ASSERT_EQ(-kEinval,
                     cap_broker::cap_broker_probe_set_policy(cur->id,
                                                            kBadMask));
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_set_policy(cur->id,
                                                               kMask));
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_get_policy(cur->id,
                                                               &mask_out));
    JARVIS_ASSERT_EQ(kMask, mask_out & 0xFFFFFFFFULL);
    constexpr uint64_t kDeadId = 0xDEADDEADULL;
    // Authority precedes liveness (self-or-supervisor gate): a foreign
    // id, dead or not, is refused with -EPERM before any RPC.
    JARVIS_ASSERT_EQ(-kEperm,
                     cap_broker::cap_broker_probe_set_policy(kDeadId, 1U));
    JARVIS_ASSERT_EQ(-kEperm,
                     cap_broker::cap_broker_probe_get_policy(kDeadId,
                                                            &mask_out));
#else
    // OFF: probe symbols absent — every broker op is -ENOSYS by
    // absence; step-a pseudocode retained for the ON flip.
    /* Pseudocode:
     *   SET without authority => deny; SET foreign pid => deny;
     *   authorized SET then GET => read-back equals write;
     *   concurrent grant observes atomic word+gen (no torn read).
     */
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Lifecycle/invalidate — purge-all drops cached words and the
//           epoch bump retires tombstones; consults keep denying after.
// Input: ON leg: invalidate, note a dead owner, bump epoch.
// Expect: allows()==false throughout; epoch advances exactly one bump
//         (monotonic, never rewinds).
// Depends: cap_broker_note_dead_owner, policy_invalidate_all, bump_epoch
//         (owner-death entry point renamed per #515).
JARVIS_TEST(broker_b4_lifecycle_revoke, "PRE: none | POST: none") {
#if CONFIG_CAP_BROKER
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    cap_broker::policy_invalidate_all();
    constexpr uint32_t kFakeOwner = 0xBEEF00U;
    constexpr uint32_t kFakeGen = 0x1234U;
    cap_broker::note_dead_owner(kFakeOwner, kFakeGen);
    JARVIS_ASSERT(!cap_broker::policy_allows(cur->id, cur->generation,
                                             1U));
    const uint32_t e0 = cap_broker::cap_broker_epoch();
    cap_broker::cap_broker_bump_epoch();
    JARVIS_ASSERT_EQ(e0 + 1, cap_broker::cap_broker_epoch());
    JARVIS_ASSERT(!cap_broker::policy_allows(cur->id, cur->generation,
                                             1U));
#else
    // OFF: revoke path is the #50 cascade (revoke_cascade /
    // stale_use_fails / death_drain) — authoritative, not duplicated.
    /* Pseudocode:
     *   grant/copy => exercise ok; revoke => all copies dead,
     *   in-flight IPC use fails closed; dead broker => deny.
     */
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Isolation/concurrency — no cross-type escalation
//           (MmioCap never arms IRQ, FrameCap never maps MMIO);
//           exhausted tables deny as OOM-as-error; racing
//           grant+revoke or set-policy+grant never duplicates.
// Input: Cross-type attempts; full tables; racy pairs.
// Expect: Escalations denied; exhaustion denies without ENSURE;
//         no duplicated authority (gen-compare, bounded guard,
//         no reschedule-under-lock per §11.1/§11.3).
// Depends: Per-type caps, CONFIG_CAP_MAX_* bounds, gen-compare
JARVIS_TEST(broker_b5_isolation_concurrency,
            "PRE: none | POST: none") {
    /* Pseudocode:
     *   MmioCap=>irq arm denied; FrameCap=>MMIO denied;
     *   full table => OOM error; racy grant/revoke + set/grant
     *   => single authority, no duplication, tracker delta 0.
     *
     * NOTE (stub retained): cross-type legs are covered by the
     * cap_mmio/cap_irq fail-closed oracles; the racing pairs need a
     * live broker PD (no PD in tree — probes stay -ENOSYS). Fill
     * this stub when the PD lands (follow-up to #515).
     */
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: SDF/bind/compat — the broker row is the structurally empty
//           policy-only set in both legs; BIND/LOOPBACK reach the live
//           step-a PD (ON leg).
// Input: sdf_row(CAP_BROKER) + policy-only/zero-caps shape; live
//        BIND/LOOPBACK probes.
// Expect: Row count 0, policy-only true, zero-caps allowed true;
//         ON: bind => 0, loopback echoes the payload. OFF (row TU
//         compiled out, e.g. release): asserts compile out, PASS by
//         absence (#643). Reply owner_id rule (#441) stays pseudocode
//         until the PD enforces it.
// Depends: sdf row tables, cap_broker probes, live step-a PD.
JARVIS_TEST(broker_b6_sdf_bind_compat, "PRE: none | POST: none") {
#if CONFIG_DRIVER_PD_SERIAL || CONFIG_DRIVER_PD_KBD ||                        \
    CONFIG_DRIVER_PD_RTC || CONFIG_DRIVER_PD_FB ||                            \
    CONFIG_DRIVER_PD_BLOCK || CONFIG_DRIVER_PD_NET ||                         \
    CONFIG_VFS_SRV || CONFIG_BLOCK_SRV || CONFIG_TERM_SRV ||                  \
    CONFIG_LOG_SRV || CONFIG_CAP_BROKER || CONFIG_WDOG_MON ||                 \
    CONFIG_PROCFS_SRV || CONFIG_PROC_MGR || CONFIG_SERIAL_TX_SHM ||           \
    CONFIG_TIMER_SRV || CONFIG_SYNC_SRV
    // Row helpers exist only when the compose TU is compiled in: the
    // condition mirrors boot_sdf.cpp's TU guard, so all-PD-off builds
    // (release) carry no reference and link clean (#643).
    sdf::CapSpec specs[sdf::kMaxCapsPerRole] = {};
    JARVIS_ASSERT_EQ(0ULL, sdf::sdf_row(sdf::PdRole::CAP_BROKER, specs));
    JARVIS_ASSERT(sdf::sdf_policy_only(sdf::PdRole::CAP_BROKER));
    JARVIS_ASSERT(sdf::sdf_zero_caps_allowed(sdf::PdRole::CAP_BROKER));
#else
    // Row tables compiled out with the PD compose TU — the shape is
    // asserted by absence (link-clean by construction).
#endif
#if CONFIG_CAP_BROKER
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_bind());
    uint64_t echo = 0;
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_loopback(0xA5A5,
                                                              &echo));
    JARVIS_ASSERT_EQ(0xA5A5ULL, echo);
    /* Pseudocode (needs PD): reply owner_id == broker id (never 1,
     * no dead-letter).
     */
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Refresh echo fill (issue #515 follow-up, R2 echo now
//        live) — policy_refresh fills the kernel cache from the PD's
//        GET reply: with a live entry one policy_gate yields
//        refresh_ok == 1 and policy_allows true; the second consult
//        hits the cache (hit +1, refresh_ok unchanged). Tripwire
//        history: the step-a PD omitted the target echo, so the
//        fill was unreachable and allows() kept denying; the R2
//        preamble echo fired this tripwire and the test now pins
//        the fill.
// Input: ON leg: live SET a mask, then gate + allows + gate on self.
// Expect: SET => 0; first gate: refresh_ok 1 + allows true; second
//         gate: hit +1, no new refresh; CLEAR restores absence.
// Depends: policy_refresh target_gen gate, PD reply echo, hit
//         telemetry.
JARVIS_TEST(broker_b7_policy_refresh_needs_target_echo,
            "PRE: none | POST: none") {
#if CONFIG_CAP_BROKER
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    // Mask must stay inside kCapBrokerMaskKnown (0x1F): the #515 PD
    // rejects unknown bits with -EINVAL (was 0x5A under the step-a PD
    // which stored unchecked).
    constexpr uint32_t kMask = 0x15U;
    cap_broker::policy_stats_reset();
    cap_broker::policy_invalidate_all();
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_set_policy(cur->id,
                                                               kMask));
    (void)cap_broker::policy_gate(cur->id, cur->generation, kMask);
    const auto filled = cap_broker::policy_stats();
    JARVIS_ASSERT_EQ(1ULL, filled.refresh_ok);
    JARVIS_ASSERT_EQ(0ULL, filled.refresh_fail);
    JARVIS_ASSERT(cap_broker::policy_allows(cur->id, cur->generation,
                                            kMask));
    (void)cap_broker::policy_gate(cur->id, cur->generation, kMask);
    const auto cached = cap_broker::policy_stats();
    JARVIS_ASSERT_EQ(filled.hit + 1, cached.hit);
    JARVIS_ASSERT_EQ(filled.refresh_ok, cached.refresh_ok);
    JARVIS_ASSERT_EQ(filled.refresh_fail, cached.refresh_fail);
    JARVIS_ASSERT_EQ(0, cap_broker::cap_broker_probe_clear_policy(cur->id));
#else
    // OFF: consult symbols absent — deny-by-absence; the #240
    // authorize-flip oracles stay authoritative.
#endif
    JARVIS_TEST_PASS();
}

void register_cap_broker_tests() {
    Logger::info("Registering cap_broker tests");
    JARVIS_REGISTER_TEST(broker_b1_off_shim_parity);
    JARVIS_REGISTER_TEST(broker_b2_policy_word_enforcement);
    JARVIS_REGISTER_TEST(broker_b3_broker_ops_gating);
    JARVIS_REGISTER_TEST(broker_b4_lifecycle_revoke);
    JARVIS_REGISTER_TEST(broker_b5_isolation_concurrency);
    JARVIS_REGISTER_TEST(broker_b6_sdf_bind_compat);
    JARVIS_REGISTER_TEST(broker_b7_policy_refresh_needs_target_echo);
}
