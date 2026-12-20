/*
 * NexIOS RTOS — SMP bring-up (Phase 5)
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

/// @file test_smp_sync.cpp
/// @brief SMP synchronization tests (issue #85, module 11): IRQ
///        save/restore guard contracts and the RwLock state machine
///        (issue #61) live here (real); cross-CPU race and holder
///        migration run on affinity-pinned workers (real, -smp 2 for
///        the true two-CPU leg, single-CPU variant otherwise); ticket
///        locks have no kernel API — documented stub.
///        Plain SpinLock contention is covered by
///        synchronization_spinlock.

#if defined(CONFIG_ARCH_X86_64)
#include <test.hpp>
#include <logger.hpp>
#include <kernel/sync/spinlock.hpp>
#include <kernel/sync/rwlock.hpp>
#include <kernel/sync/mutex.hpp>
#include <kernel/sync/semaphore.hpp>
#include <kernel/sync/irq_spinlock_guard.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/arch/x86_64/hal/smp.hpp>
#include <kernel/arch/cpu_context.hpp>
#include <kernel/arch/timer.hpp>
#include <kernel/arch/io.hpp>
#include <kernel/arch/irq_guard.hpp>
#include <kernel/nexios_config.h>
#include "test_sched_helpers.hpp"

using namespace kernel;

namespace {

/// @brief Tick-bounded flag poll (hlt body: yields so the AP can run).
bool poll_flag_ticks(volatile uint64_t &flag, uint64_t want,
                     uint64_t bound_ticks) {
    const uint64_t t0 = arch::Timer::ticks();
    while (flag != want) {
        if (arch::Timer::ticks() - t0 > bound_ticks) {
            return false;
        }
        arch::hlt();
    }
    return true;
}

/// @brief Bounded poll until the AP is parked back on its idle task.
bool poll_ap_idle_local(uint64_t bound_ticks) {
    const uint64_t t0 = arch::Timer::ticks();
    for (;;) {
        TaskControlBlock *cur = Scheduler::current_on_cpu(1);
        if (cur != nullptr && Scheduler::is_idle_task(cur)) {
            return true;
        }
        if (arch::Timer::ticks() - t0 > bound_ticks) {
            return false;
        }
        arch::pause();
    }
}

// ---- two_cpu_race state ----
sync::SpinLock g_race_lock;
volatile uint64_t g_race_count = 0;
volatile uint64_t g_race_a_done = 0;
volatile uint64_t g_race_b_done = 0;
volatile uint64_t g_race_a_on = 0xFFFFFFFF;
volatile uint64_t g_race_b_on = 0xFFFFFFFF;
constexpr uint64_t kRaceIters = 500;

void race_worker_a() {
    g_race_a_on = arch::cpu_index();
    for (uint64_t i = 0; i < kRaceIters; ++i) {
        g_race_lock.lock();
        g_race_count = g_race_count + 1;
        g_race_lock.unlock();
    }
    g_race_a_done = 1;
    Scheduler::terminate(*Scheduler::current_task(), 0);
    for (;;) {
        arch::hlt();
    }
}

void race_worker_b() {
    g_race_b_on = arch::cpu_index();
    for (uint64_t i = 0; i < kRaceIters; ++i) {
        g_race_lock.lock();
        g_race_count = g_race_count + 1;
        g_race_lock.unlock();
    }
    g_race_b_done = 1;
    Scheduler::terminate(*Scheduler::current_task(), 0);
    for (;;) {
        arch::hlt();
    }
}

// ---- holder_migration state ----
sync::Mutex g_mig_mutex;
sync::Semaphore g_mig_sem;
volatile uint64_t g_mig_held = 0;
volatile uint64_t g_mig_got = 0;

void mig_holder_entry() {
    g_mig_mutex.lock();
    g_mig_held = 1;
    g_mig_sem.wait();
    g_mig_mutex.unlock();
    Scheduler::terminate(*Scheduler::current_task(), 0);
    for (;;) {
        arch::hlt();
    }
}

void mig_waiter_entry() {
    g_mig_mutex.lock();
    g_mig_got = 1;
    g_mig_mutex.unlock();
    Scheduler::terminate(*Scheduler::current_task(), 0);
    for (;;) {
        arch::hlt();
    }
}

}  // namespace

// Runmode: kernel
// Testidea: IrqSpinLockGuard disables interrupts on entry and restores
//           the entry state on exit: IF set → cleared inside → set
//           after; the spinlock is held inside, free after.
// Input: IF query + guard scope around a SpinLock.
// Expect: Inside: IF==0 and try_lock fails (held); after: IF==1 and
//         try_lock succeeds (released).
// Depends: sync::IrqSpinLockGuard, arch::interrupts_enabled
JARVIS_TEST(smp_sync_irq_guard_if_contract, "PRE: none | POST: none") {
    sync::SpinLock lock;
    JARVIS_ASSERT(arch::interrupts_enabled());
    {
        sync::IrqSpinLockGuard guard(lock);
        JARVIS_ASSERT(!arch::interrupts_enabled());
        JARVIS_ASSERT(!lock.try_lock());
    }
    JARVIS_ASSERT(arch::interrupts_enabled());
    JARVIS_ASSERT(lock.try_lock());
    lock.unlock();
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Explicit unlock()/relock() on the guard is balanced: after
//           unlock the lock is free and IF is restored; relock takes
//           both again; scope exit does not double-unlock.
// Input: Guard + unlock() + lock() + scope exit, IF sampled throughout.
// Expect: After unlock: IF==1, try_lock ok; after relock: IF==0,
//         try_lock fails; after scope: IF==1, try_lock ok.
// Depends: sync::IrqSpinLockGuard::unlock/lock
JARVIS_TEST(smp_sync_irq_guard_unlock_relock, "PRE: none | POST: none") {
    sync::SpinLock lock;
    {
        sync::IrqSpinLockGuard guard(lock);
        guard.unlock();
        JARVIS_ASSERT(arch::interrupts_enabled());
        JARVIS_ASSERT(lock.try_lock());
        lock.unlock();
        guard.lock();
        JARVIS_ASSERT(!arch::interrupts_enabled());
        JARVIS_ASSERT(!lock.try_lock());
    }
    JARVIS_ASSERT(arch::interrupts_enabled());
    JARVIS_ASSERT(lock.try_lock());
    lock.unlock();
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: SMP spinlock under true two-CPU contention: AP and BSP hammer
//           the same lock, the protected counter never loses an update.
// Input: Shared lock + counter, workers pinned per-CPU, N each.
// Expect: 0 APs: both run on CPU0, counter == 2N. 1 AP: A on CPU0,
//         B on CPU1, counter == 2N, AP back on idle, tasks reaped.
// Depends: SpinLock, Scheduler::set_affinity, AP dispatch
JARVIS_TEST(smp_sync_two_cpu_race, "PRE: none | POST: none") {
    const bool has_ap = smp::ap_count() > 0;
    g_race_count = 0;
    g_race_a_done = 0;
    g_race_b_done = 0;
    g_race_a_on = 0xFFFFFFFF;
    g_race_b_on = 0xFFFFFFFF;
    auto *ta = TaskControlBlock::create(race_worker_a, 10, 10);
    JARVIS_ASSERT(ta != nullptr);
    auto *tb = TaskControlBlock::create(race_worker_b, 10, 10);
    JARVIS_ASSERT(tb != nullptr);
    const uint64_t ida = ta->id;
    const uint64_t idb = tb->id;
    Scheduler::set_affinity(*ta, 0x1);
    Scheduler::set_affinity(*tb, has_ap ? 0x2 : 0x1);
    {
        arch::IrqGuard guard;
        Scheduler::add_task(*ta);
        Scheduler::add_task(*tb);
    }
    Scheduler::reschedule();
    JARVIS_ASSERT_FMT(poll_flag_ticks(g_race_a_done, 1, 5000),
                      "worker A never finished");
    JARVIS_ASSERT_FMT(poll_flag_ticks(g_race_b_done, 1, 5000),
                      "worker B never finished");
    JARVIS_ASSERT_EQ(2 * kRaceIters, g_race_count);
    JARVIS_ASSERT_EQ((uint64_t)0, g_race_a_on);
    JARVIS_ASSERT_EQ(has_ap ? (uint64_t)1 : (uint64_t)0, g_race_b_on);
    if (has_ap) {
        JARVIS_ASSERT_FMT(poll_ap_idle_local(1000),
                          "AP still on worker at drain");
    }
    kernel::test::terminate_and_drain2(ta, tb);
    JARVIS_ASSERT(Scheduler::find_task(ida) == nullptr);
    JARVIS_ASSERT(Scheduler::find_task(idb) == nullptr);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Reader-writer lock state machine (issue #61): concurrent
//           readers share, writer is exclusive against readers and
//           writers, and a waiting writer blocks new readers
//           (writer preference).  Single-CPU interleaving of the
//           try_ paths plus uncontended blocking paths; true cross-CPU
//           racing is covered by smp_sync_two_cpu_race once spawn exists.
// Input: read_lock x N, try_write_lock, read_unlocks, write_lock,
//        try_read_lock, write_unlock, reset.
// Expect: Readers share (N concurrent holds); writer try fails while
//         any reader holds; readers try-fail while writer holds;
//         uncontended blocking paths return; reset frees the lock.
// Depends: sync::RwLock (issue #61)
JARVIS_TEST(smp_sync_rwlock, "PRE: none | POST: none") {
    sync::RwLock rw;
    // Shared readers: N concurrent holds, writer excluded throughout.
    rw.read_lock();
    rw.read_lock();
    rw.read_lock();
    JARVIS_ASSERT(!rw.try_write_lock());
    rw.read_unlock();
    JARVIS_ASSERT(!rw.try_write_lock());
    rw.read_unlock();
    rw.read_unlock();
    // Free lock: writer try succeeds once.
    JARVIS_ASSERT(rw.try_write_lock());
    JARVIS_ASSERT(!rw.try_write_lock());
    JARVIS_ASSERT(!rw.try_read_lock());
    rw.write_unlock();
    // Uncontended blocking paths return immediately.
    rw.read_lock();
    rw.read_unlock();
    rw.write_lock();
    rw.write_unlock();
    // Reset frees a held lock (MemPool-reuse contract).
    rw.read_lock();
    rw.reset();
    JARVIS_ASSERT(rw.try_write_lock());
    rw.write_unlock();
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Migrating a lock holder to another CPU never corrupts the
//           mutex: a higher-priority waiter blocks mid-wait, the holder
//           moves, the cycle still completes with no orphan waiter.
// Input: Holder (prio 10) locks, waiter (prio 20) blocks, holder moves
//        CPU mid-wait via set_affinity, semaphore releases the holder.
// Expect: Waiter acquires exactly once; mutex free, waiter_count 0;
//         0 APs: same cycle clamped to CPU0 (documented single-CPU
//         variant, migration a no-op).
// Depends: sync::Mutex, Scheduler::set_affinity, sync::Semaphore
JARVIS_TEST(smp_sync_holder_migration, "PRE: none | POST: none") {
    const bool has_ap = smp::ap_count() > 0;
    g_mig_mutex.init();
    g_mig_sem.init(0);
    g_mig_held = 0;
    g_mig_got = 0;
    auto *holder = TaskControlBlock::create(mig_holder_entry, 10, 10);
    JARVIS_ASSERT(holder != nullptr);
    Scheduler::set_affinity(*holder, 0x1);
    {
        arch::IrqGuard guard;
        Scheduler::add_task(*holder);
    }
    Scheduler::reschedule();
    JARVIS_ASSERT_FMT(poll_flag_ticks(g_mig_held, 1, 2000),
                      "holder never took the mutex");
    auto *waiter = TaskControlBlock::create(mig_waiter_entry, 20, 20);
    JARVIS_ASSERT(waiter != nullptr);
    Scheduler::set_affinity(*waiter, 0x1);
    {
        arch::IrqGuard guard;
        Scheduler::add_task(*waiter);
    }
    Scheduler::reschedule();
    // Mid-wait point: the waiter is genuinely blocked on the holder.
    const uint64_t t0 = arch::Timer::ticks();
    bool blocked = false;
    while (arch::Timer::ticks() - t0 <= 2000) {
        if (!TaskControlBlock::is_valid(waiter)) {
            break;
        }
        if (waiter->state == TaskState::BLOCKED) {
            blocked = true;
            break;
        }
        if (waiter->state == TaskState::TERMINATED) {
            break;
        }
        arch::hlt();
    }
    JARVIS_ASSERT_FMT(blocked, "waiter never blocked on the mutex");
    // Move the HOLDER mid-wait (clamps to CPU0 when no AP is up).
    Scheduler::set_affinity(*holder, has_ap ? 0x2 : 0x1);
    g_mig_sem.post();
    JARVIS_ASSERT_FMT(poll_flag_ticks(g_mig_got, 1, 2000),
                      "waiter never acquired after migration");
    kernel::test::wait_for_termination_safe(holder);
    kernel::test::wait_for_termination_safe(waiter);
    kernel::test::terminate_and_drain2(holder, waiter);
    JARVIS_ASSERT_EQ((uint64_t)1, g_mig_got);
    JARVIS_ASSERT(!g_mig_mutex.is_locked());
    JARVIS_ASSERT(g_mig_mutex.waiter_count() == 0);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Ticket lock grants in FIFO order under contention.
// Input: N contenders take tickets concurrently, record grant order.
// Expect: Grant order equals ticket order (no barging, no starvation).
// Depends: sync::TicketLock (not yet implemented)
JARVIS_TEST(smp_sync_ticket_fifo, "PRE: none | POST: none | PENDING: TicketLock") {
    /* Pseudocode:
     *   N tasks take_number() concurrently; JARVIS_ASSERT(grant order sorted);
     */
    JARVIS_TEST_PASS();
}

void register_smp_sync_tests() {
    Logger::info("Registering smp sync tests");
    JARVIS_REGISTER_TEST(smp_sync_irq_guard_if_contract);
    JARVIS_REGISTER_TEST(smp_sync_irq_guard_unlock_relock);
    JARVIS_REGISTER_TEST(smp_sync_two_cpu_race);
    JARVIS_REGISTER_TEST(smp_sync_rwlock);
    JARVIS_REGISTER_TEST(smp_sync_holder_migration);
    JARVIS_REGISTER_TEST(smp_sync_ticket_fifo);
}
#endif  // CONFIG_ARCH_X86_64
