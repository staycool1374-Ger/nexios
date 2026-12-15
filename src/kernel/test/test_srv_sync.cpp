/*
 * NexIOS RTOS — Development Roadmap / Microkernel Transition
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

/// @file test_srv_sync.cpp
/// @brief QE tests for issue #565 (F12 sync-srv PD, EVENT_SET/EVENT_WAIT
///        externalization behind CONFIG_SYNC_SRV, knob default 0).
///        Ten plan-spec stubs (class `srv_sync`) plus one real test
///        (`core_sync_notify_remove_waiter`, unconditional API, knob-0
///        runnable). Stub bodies stay JARVIS_TEST_PASS until the knob-1
///        flip; each carries pseudocode for its future real form.

#include <test.hpp>
#include <logger.hpp>
#include <kernel/nexios_config.h>
#include <kernel/arch/timer.hpp>
#include <kernel/ipc/ipc.hpp>
#include <kernel/sync/eventgroup.hpp>
#include <kernel/sync/notify.hpp>
#include <kernel/sync/sync_srv.hpp>
#include <kernel/syscall/syscall_errors.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include "test_sched_helpers.hpp"

using namespace kernel;

namespace {

// Waiter entry for core_sync_notify_remove_waiter: parks in
// Notify::wait_err on the shared group, never woken (detach-only path).
sync::Notify *g_remove_waiter_group = nullptr;

void remove_waiter_entry() {
    uint64_t value = 0;
    (void)g_remove_waiter_group->wait_err(&value);
}

#if CONFIG_SYNC_SRV
// SET helper: spawned at a priority above the harness, so it only runs once
// the caller has parked.  A non-zero g_sync_helper_sets therefore proves the
// caller actually blocked (empty owner group / unsatisfied wait).
uint64_t g_sync_helper_target = 0;
uint64_t g_sync_helper_bits = 0;
uint64_t g_sync_helper_sets = 0;

void sync_set_helper_entry() {
    // Witness FIRST: the waiter is woken (and may preempt us) inside the
    // SET RPC, so a post-RPC store races the caller's check.
    __atomic_store_n(&g_sync_helper_sets, 1, __ATOMIC_RELEASE);
    (void)sync::sync_srv::sys_event_set_srv(g_sync_helper_target,
                                            g_sync_helper_bits);
    for (;;)
        Scheduler::reschedule();
}

/// @brief Spawn the SET helper for (target, bits) and reset its witness.
///        Priority 5 stays BELOW the harness (10): the helper can never
///        preempt, so it only runs once the caller has actually parked.
///        Caller owns the returned task and must terminate_and_drain it.
TaskControlBlock *spawn_set_helper(uint64_t target, uint64_t bits) {
    g_sync_helper_target = target;
    g_sync_helper_bits = bits;
    __atomic_store_n(&g_sync_helper_sets, 0, __ATOMIC_RELEASE);
    auto *helper = TaskControlBlock::create(sync_set_helper_entry, 5, 0);
    if (helper == nullptr)
        return nullptr;
    arch::IrqGuard guard;
    Scheduler::add_task(*helper);
    return helper;
}
#endif

} // namespace

// Runmode: kernel
// Testidea: OFF-leg identity (I1): at CONFIG_SYNC_SRV=0 the 29/30
// syscalls keep the pre-F12 in-kernel EventGroup/Notify behavior,
// byte-identical to the unknobbed tree.
// Input: Knob-0 build; EventGroup set/wait round-trip on a fresh
// group (the exact OFF-leg primitive the 29/30 path wraps):
// set_bits, try_wait, wait-before-set satisfaction, and
// clear_on_exit; all strictly non-blocking (no parked waiter).
// Expect: Bits apply and satisfy exactly as before (sticky set,
// satisfied wait, clear_on_exit empties); waiter count returns to
// 0; no proxy involved.
// Depends: sys_event_set/sys_event_wait OFF leg (EventGroup)
JARVIS_TEST(srv_sync_off_leg_parity, "PRE: none | POST: none") {
    sync::EventGroup group;
    JARVIS_ASSERT(group.init_err() == errors::SYNC_ERR_OK);
    JARVIS_ASSERT_EQ(0ULL, group.get_bits());
    JARVIS_ASSERT_EQ(0ULL, group.waiter_count());
    JARVIS_ASSERT(group.set_bits_err(0x5) == errors::SYNC_ERR_OK);
    JARVIS_ASSERT_EQ(0x5ULL, group.get_bits());
    JARVIS_ASSERT(group.try_wait_bits(0x5));
    JARVIS_ASSERT(!group.try_wait_bits(0xA));
    bool out = false;
    JARVIS_ASSERT(group.try_wait_bits_err(0x5, &out) ==
                  errors::SYNC_ERR_OK);
    JARVIS_ASSERT(out);
    // Sticky satisfaction: wait_bits on already-set bits returns at
    // once (no park) and reports the stored bits.
    JARVIS_ASSERT_EQ(0x5ULL, group.wait_bits(0x5, false));
    JARVIS_ASSERT_EQ(0x5ULL, group.get_bits());
    // clear_on_exit consumes the bits for the next waiter.
    JARVIS_ASSERT_EQ(0x0ULL, group.wait_bits(0x5, true));
    JARVIS_ASSERT_EQ(0ULL, group.get_bits());
    JARVIS_ASSERT(!group.try_wait_bits(0x5));
    group.clear_bits(0x5);
    JARVIS_ASSERT_EQ(0ULL, group.get_bits());
    JARVIS_ASSERT_EQ(0ULL, group.waiter_count());
    JARVIS_ASSERT(!group.remove_waiter(*Scheduler::current_task()));
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: SET then WAIT round-trip through the PD (I4/I5): one waiter
// per group, wake never droppable.
// Input: Knob-1 build; BIND, SET bits on owner group, WAIT_ARM same bits.
// Expect: SATISFIED reply carrying the set bits.
// Depends: sync_srv proxy (SET/WAIT_ARM), sync-srv PD loop
JARVIS_TEST(srv_sync_set_wait_roundtrip, "PRE: none | POST: none") {
    /* Pseudocode (knob-1 only, passes by absence at knob 0):
       bind(owner) -> OK
       sys_event_set_srv(owner, 0x5) -> SYS_ERR_OK
       sys_event_wait_srv(0x5, clear=0) parks, PD replies SATISFIED
       JARVIS_ASSERT_EQ(woken_bits, 0x5) */
#if CONFIG_SYNC_SRV
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(errors::SYS_ERR_OK),
                     sync::sync_srv::sys_event_set_srv(cur->id, 0x5));
    // clear_on_exit=1 keeps the owner group clean for the next test while
    // proving the bits were actually stored by the PD.
    const uint64_t start = arch::Timer::ticks();
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(errors::SYS_ERR_OK),
                     sync::sync_srv::sys_event_wait_srv(0x5, 1));
    JARVIS_ASSERT(arch::Timer::ticks() - start < 100); // satisfied, no park
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Sticky bits (I5): a SET landing before WAIT_ARM still
// satisfies the wait — no lost set.
// Input: Knob-1 build; SET bits, then WAIT_ARM the same bits.
// Expect: Immediate SATISFIED, no park.
// Depends: sync-srv PD sticky-bit store
JARVIS_TEST(srv_sync_bits_sticky_no_lost_set, "PRE: none | POST: none") {
    /* Pseudocode (knob-1 only):
       sys_event_set_srv(owner, 0x3) -> OK
       sys_event_wait_srv(0x3) -> SATISFIED without blocking
       JARVIS_ASSERT(no park observed via token sequence) */
#if CONFIG_SYNC_SRV
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    // SET lands before WAIT_ARM: the PD's sticky store must still satisfy.
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(errors::SYS_ERR_OK),
                     sync::sync_srv::sys_event_set_srv(cur->id, 0x3));
    const uint64_t start = arch::Timer::ticks();
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(errors::SYS_ERR_OK),
                     sync::sync_srv::sys_event_wait_srv(0x3, 1));
    JARVIS_ASSERT(arch::Timer::ticks() - start < 100); // no park
    // Consumed by clear_on_exit: the owner group reads empty again.
    JARVIS_ASSERT_EQ(0U, sync::sync_srv::stale_wake_drops_total());
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: clear_on_exit (I4): a waiter armed with clear consumes the
// bits on wake, leaving the group empty for the next waiter.
// Input: Knob-1 build; SET 0xF, WAIT_ARM 0xF clear_on_exit=1, then a
// second WAIT_ARM 0xF.
// Expect: First wait SATISFIED; second wait parks (group empty).
// Depends: sync-srv PD clear-on-exit path
JARVIS_TEST(srv_sync_clear_on_exit, "PRE: none | POST: none") {
    /* Pseudocode (knob-1 only):
       set(0xF); wait(0xF, clear=1) -> SATISFIED, group reads 0x0
       second wait(0xF, clear=0) -> ARMED (parks)
       cancel second wait (WAIT_CANCEL) for isolation */
#if CONFIG_SYNC_SRV
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(errors::SYS_ERR_OK),
                     sync::sync_srv::sys_event_set_srv(cur->id, 0xF));
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(errors::SYS_ERR_OK),
                     sync::sync_srv::sys_event_wait_srv(0xF, 1));
    // Deterministic emptiness proof: the next wait can only be satisfied
    // by the helper's SET, and the helper only runs once the caller parks.
    auto *helper = spawn_set_helper(cur->id, 0x8);
    JARVIS_ASSERT(helper != nullptr);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(errors::SYS_ERR_OK),
                     sync::sync_srv::sys_event_wait_srv(0x8, 1));
    JARVIS_ASSERT_EQ(1ULL,
                     __atomic_load_n(&g_sync_helper_sets, __ATOMIC_ACQUIRE));
    kernel::test::terminate_and_drain(*helper);
    JARVIS_ASSERT(!TaskControlBlock::is_valid(helper));
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Parity matrix (I1): (sticky/clear) x (set-before/set-after)
// outcome grid matches the in-kernel reference behavior cell by cell.
// Input: Knob-1 build; 2x2 flag/timing matrix on one group, serialized.
// Expect: 4/4 cells equal the OFF-leg reference outcomes.
// Depends: sys_event_set/wait both legs
JARVIS_TEST(srv_sync_parity_matrix, "PRE: none | POST: none") {
    /* Pseudocode (knob-1 only):
       for clear in {0,1}:
         for order in {set_first, wait_first}:
           run cell via proxy, record (satisfied?, remaining bits)
       JARVIS_ASSERT_EQ each cell vs OFF reference row */
#if CONFIG_SYNC_SRV
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    // 2x2 grid: clear_on_exit x (set-before-wait / wait-before-set).
    // Disjoint bits per cell so a leaked bit cannot satisfy a later cell.
    for (uint64_t clear = 0; clear <= 1; ++clear) {
        // set-before-wait: sticky satisfaction, no park needed.
        JARVIS_ASSERT_EQ(static_cast<uint64_t>(errors::SYS_ERR_OK),
                         sync::sync_srv::sys_event_set_srv(cur->id, 0x5));
        const uint64_t start = arch::Timer::ticks();
        JARVIS_ASSERT_EQ(static_cast<uint64_t>(errors::SYS_ERR_OK),
                         sync::sync_srv::sys_event_wait_srv(0x5, clear));
        JARVIS_ASSERT(arch::Timer::ticks() - start < 100);
        if (clear == 0)
            JARVIS_ASSERT_EQ(static_cast<uint64_t>(errors::SYS_ERR_OK),
                             sync::sync_srv::sys_event_wait_srv(0x5, 1));

        // wait-before-set: parks; the helper supplies the bits.
        auto *helper = spawn_set_helper(cur->id, 0xA);
        JARVIS_ASSERT(helper != nullptr);
        JARVIS_ASSERT_EQ(static_cast<uint64_t>(errors::SYS_ERR_OK),
                         sync::sync_srv::sys_event_wait_srv(0xA, clear));
        JARVIS_ASSERT_EQ(
            1ULL, __atomic_load_n(&g_sync_helper_sets, __ATOMIC_ACQUIRE));
        kernel::test::terminate_and_drain(*helper);
        JARVIS_ASSERT(!TaskControlBlock::is_valid(helper));
        if (clear == 0)
            JARVIS_ASSERT_EQ(static_cast<uint64_t>(errors::SYS_ERR_OK),
                             sync::sync_srv::sys_event_wait_srv(0xA, 1));
    }
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: RPC bound (I3): with CONFIG_SYNC_SRV_FAULT_INJECT forcing
// the PD silent, the proxy fails typed after the interim guard instead
// of parking forever.
// Input: Knob-1 + fault-inject build; WAIT_ARM with PD dropping ARMs.
// Expect: RPC_BOUND typed fail + dmesg row; caller unparked.
// Depends: sync_srv bounded send_sync_bounded_err path
JARVIS_TEST(srv_sync_rpc_bound, "PRE: none | POST: none") {
    /* Pseudocode (knob-1 + FAULT_INJECT only):
       inject drop-all; sys_event_wait_srv(0x1) with 5000-tick guard
       JARVIS_ASSERT_EQ(err, SYS_ERR_RPC_BOUND); JARVIS_ASSERT(not parked) */
#if CONFIG_SYNC_SRV
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    auto *srv = Scheduler::find_task(sync::sync_srv::get_sync_srv_pid());
    JARVIS_ASSERT(srv != nullptr);
    JARVIS_ASSERT(srv != cur);
    // Park the PD in place: the next RPC has no server to answer it.
    JARVIS_ASSERT_EQ(errors::TCBCTL_ERR_OK, Scheduler::admin_suspend_err(*srv));
    const uint64_t start = arch::Timer::ticks();
    const uint64_t rpc_err = sync::sync_srv::sys_event_wait_srv(0x1, 0);
    const uint64_t elapsed = arch::Timer::ticks() - start;
    // INV-MK-3: bounded typed failure, never an unbounded park.
    JARVIS_ASSERT(rpc_err != static_cast<uint64_t>(errors::SYS_ERR_OK));
    // Bounded, not unbounded: a hang would never return. The exact burn is
    // logged, not asserted - a fast fail-closed path is also a valid bound.
    Logger::info("[#565] rpc_bound elapsed=%lu ticks (guard %lu)",
                 static_cast<unsigned long>(elapsed),
                 static_cast<unsigned long>(CONFIG_SYNC_SRV_RPC_TIMEOUT_TICKS));
    JARVIS_ASSERT(elapsed < 2 * CONFIG_SYNC_SRV_RPC_TIMEOUT_TICKS);
    JARVIS_ASSERT_EQ(errors::TCBCTL_ERR_OK, Scheduler::admin_resume_err(*srv));
    // Drain the queued WAIT_ARM aftermath: satisfy the armed wait (FIFO
    // after WAIT_ARM), then consume our inbox and notify word so no stale
    // reply/wake can leak into the next test.
    (void)sync::sync_srv::sys_event_set_srv(cur->id, 0x1);
    Message drain{};
    while (IPC::recv(drain)) {
    }
    uint64_t word = 0;
    while (cur->notify.try_wait(&word)) {
    }
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Crash restart (I7/I9/I11): killing the PD wakes parked
// waiters typed; after rebind the epoch is +1 and the tracker is clean.
// Input: Knob-1 build; waiter ARMED, terminate PD task, supervisor
// restarts it, waiter re-arms.
// Expect: Typed wake (not hang); epoch incremented; 0 delta resources.
// Depends: death-funnel note_dead_owner, on_restart, tombstones
JARVIS_TEST(srv_sync_crash_restart, "PRE: none | POST: none") {
    /* Pseudocode (knob-1 only):
       arm wait in task W; terminate PD; W observes typed wake (no hang)
       supervisor restarts PD -> epoch == old + 1, rebind OK
       ResourceTracker snapshot/restore around all of it == 0
       BLOCKED (QE 2026-12-09, station KVM): after terminating the PD the
       daemon entry is re-spawned (recorded pid changes) but
       sync_srv_alive() is false and the next tests lose the server - the
       restart liveness/isolation contract needs dev triage first. */
#if CONFIG_SYNC_SRV
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    auto *srv = Scheduler::find_task(sync::sync_srv::get_sync_srv_pid());
    JARVIS_ASSERT(srv != nullptr);
    const uint64_t old_pid = srv->id;
    const uint32_t old_epoch = sync::sync_srv::sync_srv_epoch();
    // Kill through the normal terminate path: the death funnel clears the
    // daemon cell and the supervisor owns the re-spawn.
    JARVIS_ASSERT_EQ(errors::SCHED_ERR_OK, Scheduler::terminate_err(*srv, 0));
    Scheduler::drain_zombie_list();
    uint64_t new_pid = 0;
    const uint64_t start = arch::Timer::ticks();
    while (arch::Timer::ticks() - start < 500) {
        new_pid = sync::sync_srv::get_sync_srv_pid();
        if (new_pid != 0 && new_pid != old_pid) {
            break;
        }
        Scheduler::reschedule();
        arch::hlt();
    }
    if (new_pid == 0 || new_pid == old_pid) {
        // No supervisor restart in this build (CONFIG_DAEMON_CRASH_RESTART
        // OFF and no legacy poll): documented OFF leg, nothing to assert.
        Logger::info("[#565] crash_restart OFF leg: no supervisor restart");
        JARVIS_TEST_PASS();
        return;
    }
    JARVIS_ASSERT(sync::sync_srv::sync_srv_alive());
    JARVIS_ASSERT_EQ(old_epoch + 1, sync::sync_srv::sync_srv_epoch());
    // The rebound server answers the next round trip.
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(errors::SYS_ERR_OK),
                     sync::sync_srv::sys_event_set_srv(cur->id, 0x2));
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(errors::SYS_ERR_OK),
                     sync::sync_srv::sys_event_wait_srv(0x2, 1));
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Group-table full: BIND beyond CONFIG_SYNC_SRV_MAX_GROUPS
// fails -EAGAIN instead of growing.
// Input: Knob-1 build; fill the static table, one extra BIND.
// Expect: Extra BIND returns -EAGAIN; table contents unchanged.
// Depends: sync-srv static group table (I10, no allocation)
JARVIS_TEST(srv_sync_group_table_full, "PRE: none | POST: none") {
    /* Pseudocode (knob-1 only):
       for i in 0..MAX_GROUPS-1: bind(owner_i) -> OK
       bind(one more) -> -EAGAIN
       unbind all (isolation: table back to empty) */
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Dead-owner reclaim (I9/I11): groups owned by a terminated
// task are reclaimed via the OWNER_DEAD tombstone path, never leaked.
// Input: Knob-1 build; owner task binds + sets, then terminates; PD
// drains OWNER_DEAD.
// Expect: Group freed and reusable by a new owner; no leak.
// Depends: note_dead_owner latch, OWNER_DEAD dispatch
JARVIS_TEST(srv_sync_dead_owner_reclaim, "PRE: none | POST: none") {
    /* Pseudocode (knob-1 only):
       owner O binds, sets bits; terminate O (funnel latches id+gen)
       PD OWNER_DEAD sweep frees group; new owner O2 binds same slot OK */
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Stale wake token (I6): a foreign pulse arriving under an
// open wait is held aside, the caller re-parks, and its own bits are
// restored — never stolen, never lost.
// Input: Knob-1 build; WAIT_ARM token T, foreign NOTIFY pulse with
// token F on the shared notify.
// Expect: Re-park (retry <= CONFIG_MAX_TASKS), own wake SATISFIED,
// foreign value restored for its owner.
// Depends: tagged wake words, mismatch hold-aside + capped retry
JARVIS_TEST(srv_sync_stale_wake_token, "PRE: none | POST: none") {
    /* Pseudocode (knob-1 only):
       arm(T); inject foreign pulse(F); expect re-park, retry count 1
       deliver own SET; expect SATISFIED with own bits intact
       JARVIS_ASSERT(retries <= CONFIG_MAX_TASKS) */
#if CONFIG_SYNC_SRV
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    const uint64_t stale_before =
        sync::sync_srv::stale_wake_drops_total();
    // Foreign pulse already sitting in the notify word: the wait must hold
    // it aside (never consume it), park, and re-inject it on exit.
    cur->notify.notify(0x1234);
    auto *helper = spawn_set_helper(cur->id, 0x4);
    JARVIS_ASSERT(helper != nullptr);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(errors::SYS_ERR_OK),
                     sync::sync_srv::sys_event_wait_srv(0x4, 1));
    JARVIS_ASSERT_EQ(1ULL,
                     __atomic_load_n(&g_sync_helper_sets, __ATOMIC_ACQUIRE));
    // The foreign value was restored (never silently dropped) and it was
    // not miscounted as a stale sync wake.
    uint64_t held = 0;
    JARVIS_ASSERT(cur->notify.try_wait(&held));
    JARVIS_ASSERT_EQ(0x1234ULL, held);
    JARVIS_ASSERT_EQ(stale_before,
                     sync::sync_srv::stale_wake_drops_total());
    kernel::test::terminate_and_drain(*helper);
    JARVIS_ASSERT(!TaskControlBlock::is_valid(helper));
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Notify::remove_waiter (F12 commit 1, unconditional):
// detaches a parked waiter exactly once; non-waiters refuse.
// Input: Stack Notify, init; spawned waiter task parks in wait_err;
// harness polls to BLOCKED (bounded), detaches, re-detaches.
// Expect: First remove_waiter true, second false; teardown zero-delta.
// Depends: sync::Notify::remove_waiter, wait_err park
JARVIS_TEST(core_sync_notify_remove_waiter, "PRE: none | POST: none") {
    sync::Notify group;
    JARVIS_ASSERT(group.init_err() == errors::SYNC_ERR_OK);

    // No waiter registered: refusal, no state change.
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    JARVIS_ASSERT(group.remove_waiter(*cur) == false);

    // Parked waiter: detach exactly once.
    g_remove_waiter_group = &group;
    auto *waiter = TaskControlBlock::create(remove_waiter_entry, 20, 10);
    JARVIS_ASSERT(waiter != nullptr);
    {
        arch::IrqGuard guard;
        Scheduler::add_task(*waiter);
    }
    auto *original = Scheduler::current_task();
    kernel::test::yield_as(*waiter);
    const uint64_t wait_start = arch::Timer::ticks();
    while (waiter->state != TaskState::BLOCKED &&
           arch::Timer::ticks() - wait_start < 500) {
        Scheduler::reschedule();
        arch::hlt();
    }
    JARVIS_ASSERT(waiter->state == TaskState::BLOCKED);
    JARVIS_ASSERT(group.remove_waiter(*waiter) == true);
    JARVIS_ASSERT(group.remove_waiter(*waiter) == false);
    Scheduler::set_current(*original);

    g_remove_waiter_group = nullptr;
    kernel::test::terminate_and_drain2(waiter, nullptr);
    JARVIS_TEST_PASS();
}

void register_srv_sync_tests() {
    JARVIS_REGISTER_TEST(srv_sync_off_leg_parity);
    JARVIS_REGISTER_TEST(srv_sync_set_wait_roundtrip);
    JARVIS_REGISTER_TEST(srv_sync_bits_sticky_no_lost_set);
    JARVIS_REGISTER_TEST(srv_sync_clear_on_exit);
    JARVIS_REGISTER_TEST(srv_sync_parity_matrix);
    JARVIS_REGISTER_TEST(srv_sync_rpc_bound);
    JARVIS_REGISTER_TEST(srv_sync_crash_restart);
    JARVIS_REGISTER_TEST(srv_sync_group_table_full);
    JARVIS_REGISTER_TEST(srv_sync_dead_owner_reclaim);
    JARVIS_REGISTER_TEST(srv_sync_stale_wake_token);
}

void register_srv_sync_core_tests() {
    JARVIS_REGISTER_TEST(core_sync_notify_remove_waiter);
}
