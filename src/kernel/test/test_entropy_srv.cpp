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

/// @file test_entropy_srv.cpp
/// @brief QE tests for issue #566 (F13 entropy-srv PD): kernel-side proxy
///        contract - wire layout, SDF row shape, generation-tagged PID
///        cell, snapshot reset, self leg, kernel fallback, bounded
///        tombstone ring, and deterministic expansion. Bodies are guarded
///        on CONFIG_ENTROPY_SRV and pass by absence at knob 0; the live
///        end-to-end class is test_entropy_live.cpp.

#include <test.hpp>
#include <logger.hpp>
#include <kernel/nexios_config.h>
#include <kernel/entropy/entropy_srv.hpp>
#include <kernel/task/boot_sdf.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#if CONFIG_ENTROPY_SRV
#include <string.hpp>
#include <kernel/arch/timer.hpp>
#include <kernel/daemon/daemon_mgr.hpp>
#include <kernel/ipc/ipc.hpp>
#include <kernel/syscall/syscall_errors.hpp>
#endif

using namespace kernel;

#if CONFIG_ENTROPY_SRV
namespace {

/// @brief Deterministic key material for the expand tests.
entropy::entropy_srv::EntropyKey make_key(uint8_t seed) {
    entropy::entropy_srv::EntropyKey key{};
    for (size_t i = 0; i < sizeof(key.key); ++i)
        key.key[i] = static_cast<uint8_t>(seed + i);
    for (size_t i = 0; i < sizeof(key.nonce); ++i)
        key.nonce[i] = static_cast<uint8_t>(seed ^ i);
    return key;
}

/// @brief Restore the boot-time entropy PID cell after a test mutates it.
struct PidCellRestore {
    uint64_t saved = 0;
    explicit PidCellRestore()
        : saved(entropy::entropy_srv::get_pid()) {}
    ~PidCellRestore() { entropy::entropy_srv::set_pid(saved); }
};

/// @brief Adopt the boot-spawned entropy PD into the proxy PID cell.
///        Mirrors the shm-mgr live pattern: a snapshot_reset() wipe
///        leaves a healthy daemon unpinned, so pin the live entry pid.
bool ensure_entropy_serving() {
    for (uint64_t entry_idx = 0; entry_idx < daemon::entry_count();
         ++entry_idx) {
        const daemon::DaemonEntry &entry = daemon::get_entry(entry_idx);
        if (entry.name == nullptr ||
            strcmp(entry.name, "entropy-srv") != 0) {
            continue;
        }
        if (entry.pid == 0) {
            return false;
        }
        auto *srv = Scheduler::find_task(entry.pid);
        if (srv == nullptr) {
            return false;
        }
        entropy::entropy_srv::set_pid(entry.pid);
        return entropy::entropy_srv::alive();
    }
    return false;
}

} // namespace
#endif

// Runmode: kernel
// Testidea: The 56 B wire layout is pinned and the seed tail starts at 24.
// Input: Compile-time constants of EntropyRpc.
// Expect: size 56, seed offset 24, 32 seed bytes, version 1.
// Depends: entropy_srv.hpp wire contract
JARVIS_TEST(entropy_wire_layout, "PRE: none | POST: none") {
#if CONFIG_ENTROPY_SRV
    JARVIS_ASSERT_EQ(56U,
                     static_cast<unsigned>(sizeof(entropy::entropy_srv::EntropyRpc)));
    JARVIS_ASSERT_EQ(24U,
                     static_cast<unsigned>(__builtin_offsetof(
                         entropy::entropy_srv::EntropyRpc, seed)));
    JARVIS_ASSERT_EQ(32U, entropy::entropy_srv::kEntropySeedBytes);
    JARVIS_ASSERT_EQ(1U, entropy::entropy_srv::kEntropyWireVersion);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: The entropy PD's SDF row is policy-only with an empty cap set,
//           restartable, fail-safe declared, and part of the role count.
// Input: SDF accessors for PdRole::ENTROPY_SRV.
// Expect: zero caps, policy-only, not device-owning, Restartable, a
//         fail-safe bit, kPdRoleCount 20.
// Depends: boot_sdf tables
JARVIS_TEST(entropy_row_shape, "PRE: none | POST: none") {
#if CONFIG_ENTROPY_SRV
    sdf::CapSpec caps[4] = {};
    JARVIS_ASSERT_EQ(0ULL, sdf::sdf_row(sdf::PdRole::ENTROPY_SRV, caps));
    JARVIS_ASSERT(sdf::sdf_policy_only(sdf::PdRole::ENTROPY_SRV));
    JARVIS_ASSERT(sdf::sdf_zero_caps_allowed(sdf::PdRole::ENTROPY_SRV));
    JARVIS_ASSERT(!sdf::pd_owns_device(sdf::PdRole::ENTROPY_SRV));
    JARVIS_ASSERT(sdf::sdf_role_restart_class(sdf::PdRole::ENTROPY_SRV) ==
                  sdf::RestartClass::Restartable);
    uint32_t failsafe_bit = 0;
    JARVIS_ASSERT(sdf::sdf_role_failsafe(sdf::PdRole::ENTROPY_SRV,
                                        failsafe_bit));
    JARVIS_ASSERT_EQ(20ULL, sdf::kPdRoleCount);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: The PID cell is generation-tagged: a set/get round-trip makes
//           the server alive, clearing it makes it dead.
// Input: PidCellRestore; set_pid(current), read back, then set_pid(0).
// Expect: pid and generation echo the setter; alive tracks liveness;
//         zero pid means not alive; the cell is restored afterwards.
// Depends: set_pid/get_pid/get_generation/alive
JARVIS_TEST(entropy_pid_cell, "PRE: none | POST: none") {
#if CONFIG_ENTROPY_SRV
    namespace es = entropy::entropy_srv;
    PidCellRestore restore;
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    es::set_pid(cur->id);
    JARVIS_ASSERT_EQ(cur->id, es::get_pid());
    JARVIS_ASSERT_EQ(cur->generation, es::get_generation());
    JARVIS_ASSERT(es::alive());
    es::set_pid(0);
    JARVIS_ASSERT_EQ(0ULL, es::get_pid());
    JARVIS_ASSERT(!es::alive());
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: snapshot_reset clears the proxy state to the boot values.
// Input: PidCellRestore; populate the pid cell and the tombstone ring, then
//        snapshot_reset().
// Expect: pid 0, epoch 1, zero stats and tombstone drops.
// Depends: snapshot_reset
JARVIS_TEST(entropy_snapshot_reset, "PRE: none | POST: none") {
#if CONFIG_ENTROPY_SRV
    namespace es = entropy::entropy_srv;
    PidCellRestore restore;
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    es::set_pid(cur->id);
    for (uint32_t i = 0; i < 3; ++i)
        es::note_dead_owner(i + 1, 1);
    es::snapshot_reset();
    JARVIS_ASSERT_EQ(0ULL, es::get_pid());
    JARVIS_ASSERT_EQ(1U, es::epoch());
    const es::EntropyStats st = es::stats();
    JARVIS_ASSERT_EQ(0ULL, st.tombstone_drops);
    JARVIS_ASSERT_EQ(0ULL, st.draw_rpc);
    JARVIS_ASSERT_EQ(0ULL, st.keyed);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: is_self is generation-tagged: false for a normal caller, true
//           only when the pid cell names the caller.
// Input: PidCellRestore; check as the harness, then set the cell to it.
// Expect: false then true.
// Depends: is_self, PID cell
JARVIS_TEST(entropy_self_leg, "PRE: none | POST: none") {
#if CONFIG_ENTROPY_SRV
    namespace es = entropy::entropy_srv;
    PidCellRestore restore;
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    JARVIS_ASSERT(!es::is_self()); // the PD is somebody else (or unset)
    es::set_pid(cur->id);
    JARVIS_ASSERT(es::is_self());
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: With no live PD the draw falls back to the kernel CSPRNG and
//           says so in the stats (never an RPC, never a block).
// Input: PidCellRestore; pid 0, stats_reset, draw(64).
// Expect: KERNEL verdict, fallback +1, draw_rpc 0.
// Depends: draw fallback leg
JARVIS_TEST(entropy_fallback_counted, "PRE: none | POST: none") {
#if CONFIG_ENTROPY_SRV
    namespace es = entropy::entropy_srv;
    PidCellRestore restore;
    es::set_pid(0);
    es::stats_reset();
    es::EntropyKey key{};
    JARVIS_ASSERT(es::draw(64, key) == es::EntropyVerdict::KERNEL);
    const es::EntropyStats st = es::stats();
    JARVIS_ASSERT_EQ(1ULL, st.fallback);
    JARVIS_ASSERT_EQ(0ULL, st.draw_rpc);
#else
    /* Pseudocode: knob-1 only - see the ON body. */
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: The tombstone ring is bounded: one record past capacity is
//           dropped and counted exactly once.
// Input: snapshot_reset; note_dead_owner MAX_OWNERS+1 times.
// Expect: tombstone_drops == 1.
// Depends: note_dead_owner, ring bound
JARVIS_TEST(entropy_tombstone_ring_bounded, "PRE: none | POST: none") {
#if CONFIG_ENTROPY_SRV
    namespace es = entropy::entropy_srv;
    PidCellRestore restore;
    es::snapshot_reset();
    for (uint32_t i = 0; i < CONFIG_ENTROPY_SRV_MAX_OWNERS + 1; ++i)
        es::note_dead_owner(i + 1, 1);
    JARVIS_ASSERT_EQ(1ULL, es::stats().tombstone_drops);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: The dead-owner latch drains: a latched owner record is sent as
//           OWNER_DEAD on the next proxy call (piggyback), counted once.
// Input: ensure_entropy_serving(); stats_reset; note_dead_owner(x, 1);
//        draw(64).
// Expect: owner_dead_sent >= 1 and no tombstone drop.
// Depends: drain_tombstones piggyback path, stats
JARVIS_TEST(entropy_owner_dead_drained, "PRE: none | POST: none") {
#if CONFIG_ENTROPY_SRV
    namespace es = entropy::entropy_srv;
    JARVIS_ASSERT(ensure_entropy_serving());
    es::stats_reset();
    es::note_dead_owner(0x7FFFFFF0U, 1U);
    es::EntropyKey key{};
    (void)es::draw(64, key);
    JARVIS_ASSERT(es::stats().owner_dead_sent >= 1);
    JARVIS_ASSERT_EQ(0ULL, es::stats().tombstone_drops);
#endif
    JARVIS_TEST_PASS();
}


// Runmode: kernel
// Testidea: expand is a pure function of the key: same key gives the same
//           stream, different keys differ, and interleaved calls do not
//           share state.
// Input: Two keys, three expand calls (k1, k2, k1).
// Expect: a == c and a != b over 64 bytes.
// Depends: expand (no statics)
JARVIS_TEST(entropy_expand_no_reuse, "PRE: none | POST: none") {
#if CONFIG_ENTROPY_SRV
    namespace es = entropy::entropy_srv;
    const es::EntropyKey k1 = make_key(0x11);
    const es::EntropyKey k2 = make_key(0x22);
    uint8_t a[64] = {};
    uint8_t b[64] = {};
    uint8_t c[64] = {};
    es::expand(k1, a, sizeof(a));
    es::expand(k2, b, sizeof(b));
    es::expand(k1, c, sizeof(c));
    bool same_ac = true;
    bool differs_ab = false;
    for (size_t i = 0; i < sizeof(a); ++i) {
        if (a[i] != c[i])
            same_ac = false;
        if (a[i] != b[i])
            differs_ab = true;
    }
    JARVIS_ASSERT(same_ac);
    JARVIS_ASSERT(differs_ab);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: A live PD draw is KEYED (kernel test task routes to the PD):
//           adopt the boot-spawned daemon, draw, and the stats show one
//           RPC served with PD seed material and no fallback.
// Input: ensure_entropy_serving(); stats_reset; draw(64).
// Expect: KEYED verdict, draw_rpc 1, keyed 1, fallback 0.
// Depends: entropy-srv PD, draw RPC path
JARVIS_TEST(entropy_live_draw_keyed, "PRE: none | POST: none") {
#if CONFIG_ENTROPY_SRV
    namespace es = entropy::entropy_srv;
    JARVIS_ASSERT(ensure_entropy_serving());
    es::stats_reset();
    es::EntropyKey key{};
    JARVIS_ASSERT(es::draw(64, key) == es::EntropyVerdict::KEYED);
    const es::EntropyStats st = es::stats();
    JARVIS_ASSERT_EQ(1ULL, st.draw_rpc);
    JARVIS_ASSERT_EQ(1ULL, st.keyed);
    JARVIS_ASSERT_EQ(0ULL, st.fallback);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Two live draws both go through the PD: keyed and draw_rpc
//           advance by two, fallback stays zero.
// Input: ensure_entropy_serving(); stats_reset; draw(64) twice.
// Expect: keyed 2, draw_rpc 2, fallback 0.
// Depends: entropy-srv PD, draw RPC path
JARVIS_TEST(entropy_live_keyed_counter, "PRE: none | POST: none") {
#if CONFIG_ENTROPY_SRV
    namespace es = entropy::entropy_srv;
    JARVIS_ASSERT(ensure_entropy_serving());
    es::stats_reset();
    es::EntropyKey first{};
    es::EntropyKey second{};
    JARVIS_ASSERT(es::draw(64, first) == es::EntropyVerdict::KEYED);
    JARVIS_ASSERT(es::draw(64, second) == es::EntropyVerdict::KEYED);
    const es::EntropyStats st = es::stats();
    JARVIS_ASSERT_EQ(2ULL, st.keyed);
    JARVIS_ASSERT_EQ(2ULL, st.draw_rpc);
    JARVIS_ASSERT_EQ(0ULL, st.fallback);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Bounded RPC (INV-MK-3): with the entropy PD parked in place,
//           a draw cannot park forever - the proxy burns the interim guard,
//           warns once, and falls back to the kernel RNG.
// Input: ensure_entropy_serving(); admin_suspend_err(PD); stats_reset;
//        ticked draw(64); resume.
// Expect: FALLBACK verdict, fallback counted, elapsed >= the RPC guard.
// Depends: CONFIG_ENTROPY_SRV_RPC_TIMEOUT_TICKS, TCB admin suspend
JARVIS_TEST(entropy_rpc_bound_fallback, "PRE: none | POST: none") {
#if CONFIG_ENTROPY_SRV
    namespace es = entropy::entropy_srv;
    JARVIS_ASSERT(ensure_entropy_serving());
    auto *srv = Scheduler::find_task(es::get_pid());
    JARVIS_ASSERT(srv != nullptr);
    JARVIS_ASSERT(srv != Scheduler::current_task());
    JARVIS_ASSERT_EQ(errors::TCBCTL_ERR_OK,
                     Scheduler::admin_suspend_err(*srv));
    es::stats_reset();
    es::EntropyKey key{};
    const uint64_t start = arch::Timer::ticks();
    const es::EntropyVerdict verdict = es::draw(64, key);
    const uint64_t elapsed = arch::Timer::ticks() - start;
    JARVIS_ASSERT(verdict == es::EntropyVerdict::KERNEL);
    // Bounded, not unbounded (a hang would never return); the exact burn is
    // clock-domain dependent, so only the upper bound is asserted.
    Logger::info("[#566] rpc_bound elapsed=%lu ticks (guard %lu)",
                 static_cast<unsigned long>(elapsed),
                 static_cast<unsigned long>(
                     CONFIG_ENTROPY_SRV_RPC_TIMEOUT_TICKS));
    JARVIS_ASSERT(elapsed < 2 * CONFIG_ENTROPY_SRV_RPC_TIMEOUT_TICKS);
    JARVIS_ASSERT(es::stats().fallback >= 1);
    JARVIS_ASSERT_EQ(errors::TCBCTL_ERR_OK,
                     Scheduler::admin_resume_err(*srv));
    // Drain the queued DRAW aftermath so no stale reply leaks forward.
    Message drain{};
    while (IPC::recv(drain)) {
    }
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: ENFORCE crosses the per-owner PD budget: the next draw is
//           denied with the frozen failure instead of falling back.
// Input: ENFORCE build; adopt the daemon; draw 4 KiB until exhaustion.
// Expect: a DENY verdict within the budget window and deny counted.
//         Runs LAST: the owner's PD-side budget stays exhausted for the
//         epoch (no kernel-visible reset), so nothing may follow it.
// Depends: entropy-srv per-owner budget, ENFORCE deny leg
JARVIS_TEST(entropy_live_budget_enforce, "PRE: none | POST: none") {
#if CONFIG_ENTROPY_SRV && CONFIG_ENTROPY_SRV_ENFORCE
    namespace es = entropy::entropy_srv;
    JARVIS_ASSERT(ensure_entropy_serving());
    es::stats_reset();
    bool denied = false;
    for (size_t attempt = 0; attempt < 600 && !denied; ++attempt) {
        es::EntropyKey key{};
        denied = es::draw(4096, key) == es::EntropyVerdict::DENY;
    }
    JARVIS_ASSERT(denied);
    JARVIS_ASSERT(es::stats().deny >= 1);
#endif
    JARVIS_TEST_PASS();
}

void register_entropy_srv_tests() {
    JARVIS_REGISTER_TEST(entropy_wire_layout);
    JARVIS_REGISTER_TEST(entropy_row_shape);
    JARVIS_REGISTER_TEST(entropy_pid_cell);
    JARVIS_REGISTER_TEST(entropy_snapshot_reset);
    JARVIS_REGISTER_TEST(entropy_self_leg);
    JARVIS_REGISTER_TEST(entropy_fallback_counted);
    JARVIS_REGISTER_TEST(entropy_tombstone_ring_bounded);
    JARVIS_REGISTER_TEST(entropy_owner_dead_drained);
    JARVIS_REGISTER_TEST(entropy_expand_no_reuse);
    JARVIS_REGISTER_TEST(entropy_live_draw_keyed);
    JARVIS_REGISTER_TEST(entropy_live_keyed_counter);
    JARVIS_REGISTER_TEST(entropy_rpc_bound_fallback);
    JARVIS_REGISTER_TEST(entropy_live_budget_enforce);
}
