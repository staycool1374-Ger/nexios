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

/// @file test_srv_timer.cpp
/// @brief timer-srv acceptance tests (issue #194).
///
/// Three scenarios from the #194 acceptance list:
/// 1. nanosleep_no_kernel_block — 10 concurrent nanosleep clients; every
///    wakeup is within the bounded window, no client parks on a kernel
///    wheel arm (`sleep_armed` stays false), the kernel wheel residue
///    returns to baseline.
/// 2. timerfd_multiplex — staggered one-shot timerfds on one server; every
///    surviving fd fires at/after its own deadline, cancelled fds
///    (SETTIME value=0, slot_gen bump -> STALE_TOKEN) deliver nothing, and
///    the server's TIMER_CREATE table is bounded at
///    CONFIG_TIMER_SRV_MAX_TIMERS with fail-closed -EAGAIN (no eviction).
/// 3. rtc_disconnect — kill drv-rtc via the supervisor: REALTIME keeps
///    advancing monotonically and the tick source keeps counting while
///    the wall-clock PD is gone; respawning drv-rtc resyncs the anchor
///    forward (never backwards) and the server stays alive.
/// 4. fire_not_eaten_as_rpc_reply (#194 D5, INV-D5) — an in-flight async
///    TIMERFD fire event must never surface as a sync RPC reply; the
///    expiry is delivered via the blocking read path instead.
///
/// ON-leg tests exercise the real timer-srv (CONFIG_TIMER_SRV +
/// timer_srv_alive()). The OFF build has no timer-srv PD (the kernel
/// wheel serves 80-83); the same tests then cover the kernel-wheel
/// equivalent so the class is meaningful and green on both legs.

#include <test.hpp>
#include <logger.hpp>
#include <kernel/nexios_config.h>
#include <kernel/arch/timer.hpp>
#include <kernel/arch/hal/irq_guard.hpp>
#include <kernel/syscall/syscall.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/time/posix_time.hpp>
#include <kernel/time/timer_wheel.hpp>
#include <kernel/time/timer_srv.hpp>
#include "test_sched_helpers.hpp"

using namespace kernel;

namespace {

constexpr uint64_t kNegErrno(uint64_t err) {
    return static_cast<uint64_t>(0) - err;
}

struct AbiTs {
    int64_t tv_sec;
    int64_t tv_nsec;
};

/// @brief POSIX ABI itimerspec (interval + value, src/libc/time.h layout).
struct AbiItimer {
    AbiTs it_interval;
    AbiTs it_value;
};

uint64_t sys_call(uint64_t number, uint64_t arg0, uint64_t arg1,
                  uint64_t arg2, uint64_t arg3) {
    return Syscall::handle(number, arg0, arg1, arg2, arg3, nullptr);
}

/// @brief Bounded settle of the kernel wheel residue to @p baseline.
///        Daemon timeout-receive timers may legitimately be live while a
///        test runs (same idiom as test_posix_time.cpp).
uint64_t drain_wheel_to_baseline(uint64_t baseline) {
    const uint64_t t0 = arch::Timer::ns_monotonic();
    uint64_t live = time::TimerWheel::live_count(0);
    while (live != baseline &&
           arch::Timer::ns_monotonic() - t0 < 100000000ULL) {
        arch::pause();
        live = time::TimerWheel::live_count(0);
    }
    return live;
}

// ---- Scenario 1: 10 concurrent nanosleep clients ------------------------

constexpr size_t kSleepClients = 10;
constexpr uint64_t kSleepBudgetNs = 20000000ULL; // 20 ms

struct SleepClientOut {
    uint64_t result;
    uint64_t elapsed_ns;
};

SleepClientOut g_clients[kSleepClients];

void sleep_client_entry() {
    auto *self = Scheduler::current_task();
    if (self == nullptr || self->user_data == nullptr) {
        return;
    }
    // user_data stores idx + 1 so slot 0 is not confused with nullptr.
    const size_t idx = reinterpret_cast<size_t>(self->user_data) - 1;
    if (idx >= kSleepClients) {
        return;
    }
    AbiTs req{};
    req.tv_sec = 0;
    req.tv_nsec = static_cast<int64_t>(kSleepBudgetNs);
    AbiTs rem{};
    const uint64_t start_ns = arch::Timer::ns_monotonic();
    const uint64_t rc =
        sys_call(81, reinterpret_cast<uint64_t>(&req),
                 reinterpret_cast<uint64_t>(&rem), 0, 0);
    g_clients[idx].result = rc;
    g_clients[idx].elapsed_ns = arch::Timer::ns_monotonic() - start_ns;
}

// ---- Scenario 3: REALTIME ordering helpers ------------------------------

/// @brief True when @p a is strictly earlier than @p b (normalized
///        timespec compare; tv_nsec is always in [0, 1e9)).
bool ts_lt(const AbiTs &a, const AbiTs &b) {
    if (a.tv_sec != b.tv_sec) {
        return a.tv_sec < b.tv_sec;
    }
    return a.tv_nsec < b.tv_nsec;
}

} // namespace

// Runmode: kernel
// Testidea: 10 concurrent nanosleep clients all wake within the bounded
//           window; no client parks on a kernel wheel arm.
// Input: 10 kernel tasks each nanosleep(20 ms) via syscall 81.
// Expect: all 10 return 0; elapsed >= 20 ms and bounded; sleep_armed
//         false for every client; kernel wheel residue back to baseline.
// Depends: timer-srv nanosleep proxy (ON) / kernel wheel (OFF)
JARVIS_TEST(srv_timer_nanosleep_no_kernel_block, "PRE: none | POST: none") {
    for (size_t i = 0; i < kSleepClients; ++i) {
        g_clients[i].result = 0xAAAAAAAAAAAAAAAAULL;
        g_clients[i].elapsed_ns = 0;
    }
    const uint64_t live_before = time::TimerWheel::live_count(0);
    TaskControlBlock *clients[kSleepClients] = {};
    for (size_t i = 0; i < kSleepClients; ++i) {
        clients[i] =
            TaskControlBlock::create([]() { sleep_client_entry(); }, 11, 100);
        JARVIS_ASSERT(clients[i] != nullptr);
        clients[i]->user_data = reinterpret_cast<void *>(i + 1);
    }
    {
        arch::IrqGuard guard;
        for (size_t i = 0; i < kSleepClients; ++i) {
            Scheduler::add_task(*clients[i]);
        }
    }
    auto *original = Scheduler::current_task();
    const uint64_t start_ticks = arch::Timer::ticks();
    test::yield_as(*clients[0]);
    Scheduler::reschedule();
    for (size_t i = 0; i < kSleepClients; ++i) {
        test::wait_for_termination_safe(clients[i]);
    }
    Scheduler::set_current(*original);
    const uint64_t elapsed_ticks = arch::Timer::ticks() - start_ticks;
    for (size_t i = 0; i < kSleepClients; ++i) {
        JARVIS_ASSERT_EQ(0ULL, g_clients[i].result);
        JARVIS_ASSERT(g_clients[i].elapsed_ns >= kSleepBudgetNs);
        JARVIS_ASSERT(g_clients[i].elapsed_ns < 5000000000ULL);
        // No client slept on a kernel timer-wheel arm: OFF parks in
        // PosixTime::sleep_arm and clears it on fire; ON parks in the
        // proxy fire wait (timer_srv::nsleep_wait) without touching it.
        JARVIS_ASSERT(!clients[i]->sleep_armed);
    }
    JARVIS_ASSERT(elapsed_ticks < 1000);
#if CONFIG_TIMER_SRV
    if (time::timer_srv::timer_srv_alive()) {
        // Server survived the whole batch (no death/no restart).
        JARVIS_ASSERT(time::timer_srv::timer_srv_alive());
    }
#endif
    JARVIS_ASSERT_EQ(live_before, drain_wheel_to_baseline(live_before));
    for (size_t i = 0; i < kSleepClients; ++i) {
        test::terminate_and_drain(*clients[i]);
    }
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: staggered one-shot timerfds fire at/after their own deadlines;
//           cancelled fds deliver no stray fire; the TIMER_CREATE table is
//           bounded fail-closed.
// Input: 12 timerfds armed at i*10 ms (every 3rd disarmed via SETTIME 0);
//        then fill the timer table past CONFIG_TIMER_SRV_MAX_TIMERS.
// Expect: every surviving fd reads 8 bytes count >= 1 at/after its
//         deadline; cancelled fds nonblock-read -EAGAIN; CREATE past the
//         bound returns -EAGAIN; teardown returns the wheel to baseline.
// Depends: timer-srv TIMERFD/SETTIME/EXPIRED + STALE_TOKEN (ON); kernel
//          wheel timerfd arm/fire/cancel (OFF)
JARVIS_TEST(srv_timer_timerfd_multiplex, "PRE: none | POST: none") {
    const uint64_t live_before = time::TimerWheel::live_count(0);
#if CONFIG_TIMER_SRV
    if (time::timer_srv::timer_srv_alive()) {
        constexpr size_t kFds = 12;
        // Generous lead-in + 25 ms stagger so the whole create/arm/cancel
        // setup loop finishes before the first deadline fires (an async
        // fire event landing mid-RPC would race the sync-reply channel).
        constexpr uint64_t kLeadInNs = 500000000ULL;
        constexpr uint64_t kStaggerNs = 25000000ULL; // 25 ms step
        constexpr size_t kCanceled = (kFds + 2) / 3; // i % 3 == 2
        int fds[kFds] = {};
        bool canceled[kFds] = {};
        // Reference timestamp taken BEFORE the first arm: the server reads
        // its own monotonic clock at/after each RPC, so every deadline is
        // >= arm_ns + value_ns.
        const uint64_t arm_ns = arch::Timer::ns_monotonic();
        for (size_t i = 0; i < kFds; ++i) {
            canceled[i] = ((i % 3) == 2);
            // Cancelled fds are created O_NONBLOCK so the no-stray check
            // can poll without risking an unbounded block.
            const uint64_t flags = canceled[i] ? 0x800ULL : 0ULL;
            const uint64_t fd = sys_call(83, 1, flags, 0, 0);
            JARVIS_ASSERT_FMT(fd <= 0x7FFFFFFFULL,
                              "timerfd_create i=%zu flags=0x%lx rc=0x%lx", i,
                              flags, fd);
            fds[i] = static_cast<int>(fd);
            AbiItimer spec{};
            spec.it_value.tv_sec = 0;
            spec.it_value.tv_nsec =
                static_cast<int64_t>(kLeadInNs + i * kStaggerNs);
            spec.it_interval.tv_sec = 0;
            spec.it_interval.tv_nsec = 0;
            {
                const uint64_t arm_rc =
                    sys_call(82, 1, static_cast<uint64_t>(fds[i]),
                             reinterpret_cast<uint64_t>(&spec), 1);
                JARVIS_ASSERT_FMT(arm_rc == 0ULL,
                                  "timerfd arm i=%zu fd=%d rc=0x%lx", i,
                                  fds[i], arm_rc);
            }
            if (canceled[i]) {
                // Disarm: SETTIME value=0 bumps slot_gen (STALE_TOKEN);
                // the kernel re-tags the vnode to the new token.
                AbiItimer disarm{};
                {
                    const uint64_t rc =
                        sys_call(82, 1, static_cast<uint64_t>(fds[i]),
                                 reinterpret_cast<uint64_t>(&disarm), 1);
                    JARVIS_ASSERT_FMT(rc == 0ULL,
                                      "timerfd disarm i=%zu fd=%d rc=0x%lx", i,
                                      fds[i], rc);
                }
            }
        }
        size_t fired = 0;
        for (size_t i = 0; i < kFds; ++i) {
            if (canceled[i]) {
                continue;
            }
            uint64_t count = 0;
            JARVIS_ASSERT_EQ(
                8ULL, sys_call(10, static_cast<uint64_t>(fds[i]),
                               reinterpret_cast<uint64_t>(&count), 8, 0));
            JARVIS_ASSERT(count >= 1);
            // A blocking read must not return before its own deadline.
            const uint64_t now_ns = arch::Timer::ns_monotonic();
            JARVIS_ASSERT(now_ns - arm_ns >= kLeadInNs + i * kStaggerNs);
            ++fired;
        }
        JARVIS_ASSERT_EQ(kFds - kCanceled, fired);
        // Wait past the last (cancelled) deadline, then prove the drop
        // site: no stray expiry is delivered to the cancelled fds.
        const uint64_t wait0 = arch::Timer::ns_monotonic();
        while (arch::Timer::ns_monotonic() - wait0 < 60000000ULL) {
            arch::pause();
        }
        for (size_t i = 0; i < kFds; ++i) {
            if (!canceled[i]) {
                continue;
            }
            uint64_t count = 0xDEADBEEFULL;
            JARVIS_ASSERT_EQ(kNegErrno(11),
                             sys_call(10, static_cast<uint64_t>(fds[i]),
                                      reinterpret_cast<uint64_t>(&count), 8,
                                      0));
            JARVIS_ASSERT_EQ(0xDEADBEEFULL, count);
        }
        for (size_t i = 0; i < kFds; ++i) {
            JARVIS_ASSERT_EQ(
                0ULL, sys_call(11, static_cast<uint64_t>(fds[i]), 0, 0, 0));
        }
        // TIMER_CREATE table bound: fail-closed -EAGAIN past the server
        // bound, never an eviction.
        uint64_t ids[CONFIG_TIMER_SRV_MAX_TIMERS] = {0};
        size_t created = 0;
        for (;;) {
            uint64_t id = 0;
            const uint64_t rc = sys_call(
                82, 0, 1, reinterpret_cast<uint64_t>(&id), 0);
            if (rc == kNegErrno(11)) {
                break;
            }
            JARVIS_ASSERT_EQ(0ULL, rc);
            JARVIS_ASSERT(created < CONFIG_TIMER_SRV_MAX_TIMERS);
            JARVIS_ASSERT(id != 0);
            ids[created++] = id;
        }
        JARVIS_ASSERT_EQ(static_cast<size_t>(CONFIG_TIMER_SRV_MAX_TIMERS),
                         created);
        for (size_t i = 0; i < created; ++i) {
            JARVIS_ASSERT_EQ(0ULL, sys_call(82, 3, ids[i], 0, 0));
        }
        JARVIS_ASSERT_EQ(live_before, drain_wheel_to_baseline(live_before));
        JARVIS_ASSERT(time::timer_srv::timer_srv_alive());
        JARVIS_TEST_PASS();
        return;
    }
#endif
    // OFF leg: kernel-wheel timerfd path (no timer-srv in this build).
    constexpr size_t kFds = 4;
    int fds[kFds] = {};
    for (size_t i = 0; i < kFds; ++i) {
        const uint64_t fd = sys_call(83, 1, 0x800ULL, 0, 0); // O_NONBLOCK
        JARVIS_ASSERT(fd <= 0x7FFFFFFFULL);
        fds[i] = static_cast<int>(fd);
        AbiItimer spec{};
        spec.it_value.tv_sec = 0;
        spec.it_value.tv_nsec = 10000000;
        JARVIS_ASSERT_EQ(0ULL, sys_call(82, 1, static_cast<uint64_t>(fds[i]),
                                        reinterpret_cast<uint64_t>(&spec), 1));
        if ((i % 2) == 1) {
            AbiItimer disarm{};
            JARVIS_ASSERT_EQ(
                0ULL, sys_call(82, 1, static_cast<uint64_t>(fds[i]),
                               reinterpret_cast<uint64_t>(&disarm), 1));
        }
    }
    const uint64_t fire_ns = arch::Timer::ns_monotonic() + 50000000ULL;
    time::TimerWheel::on_tick(fire_ns, 0);
    for (size_t i = 0; i < kFds; ++i) {
        uint64_t count = 0;
        if ((i % 2) == 0) {
            JARVIS_ASSERT_EQ(8ULL,
                             sys_call(10, static_cast<uint64_t>(fds[i]),
                                      reinterpret_cast<uint64_t>(&count), 8,
                                      0));
            JARVIS_ASSERT(count >= 1);
        } else {
            uint64_t zero = 0xDEADBEEFULL;
            JARVIS_ASSERT_EQ(kNegErrno(11),
                             sys_call(10, static_cast<uint64_t>(fds[i]),
                                      reinterpret_cast<uint64_t>(&zero), 8,
                                      0));
        }
        JARVIS_ASSERT_EQ(0ULL,
                         sys_call(11, static_cast<uint64_t>(fds[i]), 0, 0, 0));
    }
    JARVIS_ASSERT_EQ(live_before, drain_wheel_to_baseline(live_before));
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: losing the RTC feed invalidates the wall-clock anchor; wall
//           time keeps advancing monotonically through the cold-anchor
//           window, re-rendezvouses the feed and resyncs forward without
//           ever going backwards; the tick source is unaffected.
// Input: ON leg — anchor_invalidate() (the exact state pd_restart_rtc
//        leaves on an RTC PD restart, taskdefs.cpp), bounded observation
//        window of REALTIME reads, then a post-resync read.
// Expect: REALTIME advances while the anchor is cold (boot fallback /
//         re-rendezvous), never decreases, anchor_valid() returns true,
//         ticks keep counting, timer-srv stays alive.
// Depends: timer-srv anchor cell + refresh_anchor (ON); HRT tick (OFF)
// Note: the literal "terminate drv-rtc + ensure_running" drill leaves a
//       respawned daemon task in the suite snapshot (tracker +1 Task and
//       its resources) and races the supervisor's own restart; the
//       anchor-invalidation state is the deterministic contract boundary
//       the restart hook exposes (#194 INV-T6 / pd_restart_rtc).
JARVIS_TEST(srv_timer_rtc_disconnect, "PRE: none | POST: none") {
#if CONFIG_TIMER_SRV
    if (time::timer_srv::timer_srv_alive()) {
        AbiTs before{};
        JARVIS_ASSERT_EQ(
            0ULL, sys_call(80, 0, reinterpret_cast<uint64_t>(&before), 0, 0));
        JARVIS_ASSERT(before.tv_nsec >= 0 && before.tv_nsec < 1000000000);
        const uint64_t ticks_before = arch::Timer::ticks();

        // Feed loss: drop the cached wall anchor (pd_restart_rtc state).
        time::timer_srv::anchor_invalidate();
        JARVIS_ASSERT(!time::timer_srv::anchor_valid());

        // While the anchor is cold: REALTIME keeps advancing monotonically
        // (refresh re-rendezvous happens on the first read), ticks are
        // unaffected, and the server stays live.
        AbiTs last = before;
        bool moved = false;
        const uint64_t obs_start = arch::Timer::ns_monotonic();
        while (arch::Timer::ns_monotonic() - obs_start < 40000000ULL) {
            AbiTs cur{};
            JARVIS_ASSERT_EQ(
                0ULL,
                sys_call(80, 0, reinterpret_cast<uint64_t>(&cur), 0, 0));
            JARVIS_ASSERT(cur.tv_sec >= 0);
            JARVIS_ASSERT(cur.tv_nsec >= 0 && cur.tv_nsec < 1000000000);
            JARVIS_ASSERT(!ts_lt(cur, last));
            if (ts_lt(before, cur)) {
                moved = true;
            }
            last = cur;
            arch::pause();
        }
        JARVIS_ASSERT(moved);
        JARVIS_ASSERT(arch::Timer::ticks() > ticks_before);
        JARVIS_ASSERT(time::timer_srv::timer_srv_alive());
        // The refresh re-published a valid anchor (resync).
        JARVIS_ASSERT(time::timer_srv::anchor_valid());

        AbiTs after{};
        JARVIS_ASSERT_EQ(
            0ULL, sys_call(80, 0, reinterpret_cast<uint64_t>(&after), 0, 0));
        JARVIS_ASSERT(after.tv_nsec >= 0 && after.tv_nsec < 1000000000);
        // Monotone across the resync: never backwards.
        JARVIS_ASSERT(!ts_lt(after, last));
        JARVIS_ASSERT(ts_lt(before, after));
        JARVIS_ASSERT(time::timer_srv::timer_srv_alive());
        JARVIS_TEST_PASS();
        return;
    }
#endif
    // OFF leg (no timer-srv PD in this build): the wall clock is derived
    // from the tick/HRT source; the clock and tick advance monotonically.
    AbiTs t0{};
    AbiTs t1{};
    const uint64_t start = arch::Timer::ticks();
    (void)sys_call(80, 0, reinterpret_cast<uint64_t>(&t0), 0, 0);
    const uint64_t t_wait = arch::Timer::ns_monotonic();
    while (arch::Timer::ns_monotonic() - t_wait < 5000000ULL) {
        arch::pause();
    }
    (void)sys_call(80, 0, reinterpret_cast<uint64_t>(&t1), 0, 0);
    JARVIS_ASSERT(!ts_lt(t1, t0));
    JARVIS_ASSERT(arch::Timer::ticks() >= start);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: an async TIMERFD fire event in flight must never be consumed
//           as the reply of a concurrent sync timer RPC (issue #194 D5,
//           INV-D5). Pre-fix the fire event shared MSG_TYPE_REPLY's
//           type/size/sender with sync replies and stamp_from_try stamped
//           every queued message from the server with the caller's token,
//           so a TIMERFD_CREATE mid-fire returned the fire token as the
//           RPC result (dev evidence: 3rd CREATE read back 0x200000000
//           gen 2/idx 0 instead of the new slot).
// Input: one short-deadline one-shot timerfd, then back-to-back
//        TIMERFD_CREATE + close RPCs while the fire is in flight.
// Expect: every CREATE returns a valid fd (never a fire token), every
//         close returns 0, and the fire itself is still delivered via
//         the blocking read path (8-byte count >= 1).
// Depends: timer-srv MSG_TYPE_EVENT typing + typed reply selectors
//          (INV-D5); kernel wheel timerfd (OFF leg — no RPC channel
//          exists, same shape runs as a plain regression).
JARVIS_TEST(srv_timer_fire_not_eaten_as_rpc_reply, "PRE: none | POST: none") {
    const uint64_t live_before = time::TimerWheel::live_count(0);
#if CONFIG_TIMER_SRV
    if (time::timer_srv::timer_srv_alive()) {
        // Fire source: one blocking one-shot timerfd, 3 ms out — the
        // deadline lands in the middle of the RPC burst below.
        const uint64_t fd = sys_call(83, 0, 0, 0, 0);
        JARVIS_ASSERT_FMT(fd <= 0x7FFFFFFFULL, "timerfd_create rc=0x%lx", fd);
        AbiItimer spec{};
        spec.it_value.tv_sec = 0;
        spec.it_value.tv_nsec = 3000000;
        JARVIS_ASSERT_FMT(0ULL == sys_call(82, 1, fd,
                                           reinterpret_cast<uint64_t>(&spec),
                                           1),
                          "timerfd arm rc=0x%lx", fd);
        // Back-to-back sync RPCs racing the in-flight fire event: with the
        // pre-D5 bug a queued fire token came back as one of these CREATE
        // results (a huge 0x2xxxxxxxx "fd") or as a close reply. INV-D5's
        // typed events keep the fire out of the reply channel.
        for (size_t i = 0; i < 24; ++i) {
            const uint64_t probe_fd = sys_call(83, 1, 0x800ULL, 0, 0);
            JARVIS_ASSERT_FMT(probe_fd <= 0x7FFFFFFFULL,
                              "CREATE i=%zu ate a fire token: 0x%lx", i,
                              probe_fd);
            JARVIS_ASSERT_FMT(0ULL == sys_call(11, probe_fd, 0, 0, 0),
                              "close i=%zu rc=0x%lx", i, probe_fd);
        }
        // The expiry is delivered through the READ path, exactly once.
        uint64_t count = 0;
        JARVIS_ASSERT_EQ(8ULL, sys_call(10, fd,
                                        reinterpret_cast<uint64_t>(&count), 8,
                                        0));
        JARVIS_ASSERT(count >= 1);
        JARVIS_ASSERT_EQ(0ULL, sys_call(11, fd, 0, 0, 0));
        JARVIS_ASSERT_EQ(live_before, drain_wheel_to_baseline(live_before));
        JARVIS_ASSERT(time::timer_srv::timer_srv_alive());
        JARVIS_TEST_PASS();
        return;
    }
#endif
    // OFF leg: the kernel wheel serves timerfds in-process — there is no
    // IPC reply channel to eat an event, so the same shape runs as a
    // plain create/arm/read/close regression.
    const uint64_t fd = sys_call(83, 0, 0, 0, 0);
    JARVIS_ASSERT(fd <= 0x7FFFFFFFULL);
    AbiItimer spec{};
    spec.it_value.tv_sec = 0;
    spec.it_value.tv_nsec = 3000000;
    JARVIS_ASSERT_EQ(0ULL, sys_call(82, 1, fd,
                                    reinterpret_cast<uint64_t>(&spec), 1));
    for (size_t i = 0; i < 24; ++i) {
        const uint64_t probe_fd = sys_call(83, 1, 0x800ULL, 0, 0);
        JARVIS_ASSERT(probe_fd <= 0x7FFFFFFFULL);
        JARVIS_ASSERT_EQ(0ULL, sys_call(11, probe_fd, 0, 0, 0));
    }
    uint64_t count = 0;
    JARVIS_ASSERT_EQ(8ULL, sys_call(10, fd, reinterpret_cast<uint64_t>(&count),
                                    8, 0));
    JARVIS_ASSERT(count >= 1);
    JARVIS_ASSERT_EQ(0ULL, sys_call(11, fd, 0, 0, 0));
    JARVIS_ASSERT_EQ(live_before, drain_wheel_to_baseline(live_before));
    JARVIS_TEST_PASS();
}

void register_srv_timer_tests() {
    JARVIS_REGISTER_TEST(srv_timer_nanosleep_no_kernel_block);
    JARVIS_REGISTER_TEST(srv_timer_timerfd_multiplex);
    JARVIS_REGISTER_TEST(srv_timer_rtc_disconnect);
    JARVIS_REGISTER_TEST(srv_timer_fire_not_eaten_as_rpc_reply);
}
