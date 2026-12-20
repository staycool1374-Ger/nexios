#include <test.hpp>
#include <logger.hpp>
#include <kernel/sync/spinlock.hpp>
#include <kernel/sync/spinlock_guard.hpp>
#include <kernel/sync/mutex.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>

using namespace kernel;

// Runmode: kernel
// Testidea: Acquire two independent SpinLocks in consistent nested order.
// Input: lock A then lock B via SpinLockGuard, then unwind.
// Expect: Both locks report held while guarded (owns_lock +
// is_locked_for_debug agree), both report free after unwind; a fresh
// guard re-acquires cleanly (no leaked lock word).
// Depends: SpinLock, SpinLockGuard
JARVIS_TEST(lock_order_consistent_nesting, "PRE: none | POST: none") {
    sync::SpinLock a;
    sync::SpinLock b;
    JARVIS_ASSERT(!a.is_locked_for_debug());
    JARVIS_ASSERT(!b.is_locked_for_debug());
    {
        SpinLockGuard<sync::SpinLock> g1(a);
        JARVIS_ASSERT(g1.owns_lock());
        JARVIS_ASSERT(a.is_locked_for_debug());
        JARVIS_ASSERT(!b.is_locked_for_debug());
        {
            SpinLockGuard<sync::SpinLock> g2(b);
            JARVIS_ASSERT(g2.owns_lock());
            JARVIS_ASSERT(a.is_locked_for_debug());
            JARVIS_ASSERT(b.is_locked_for_debug());
            JARVIS_ASSERT(!a.try_lock());
            JARVIS_ASSERT(!b.try_lock());
        }
        JARVIS_ASSERT(a.is_locked_for_debug());
        JARVIS_ASSERT(!b.is_locked_for_debug());
    }
    JARVIS_ASSERT(!a.is_locked_for_debug());
    JARVIS_ASSERT(!b.is_locked_for_debug());
    JARVIS_ASSERT(a.try_lock());
    JARVIS_ASSERT(b.try_lock());
    a.unlock();
    b.unlock();
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Acquire two independent Mutex objects in consistent order.
// Input: lock M1 then M2.
// Expect: Both locks acquired, no deadlock on independent objects.
// Depends: Mutex
JARVIS_TEST(lock_order_mutex_nesting, "PRE: none | POST: none") {
    sync::Mutex m1;
    sync::Mutex m2;
    m1.lock();
    m2.lock();
    JARVIS_ASSERT(m1.is_locked());
    JARVIS_ASSERT(m2.is_locked());
    m2.unlock();
    m1.unlock();
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Release locks in reverse order from acquisition.
// Input: lock A, lock B, unlock A, unlock B (out of order).
// Expect: Each unlock clears exactly its own word (no cross-talk);
// both free at the end; try_lock refuses each held lock.
// Depends: SpinLock
JARVIS_TEST(lock_order_reverse_unlock, "PRE: none | POST: none") {
    sync::SpinLock a;
    sync::SpinLock b;
    a.lock();
    JARVIS_ASSERT(a.is_locked_for_debug());
    JARVIS_ASSERT(!b.is_locked_for_debug());
    b.lock();
    JARVIS_ASSERT(a.is_locked_for_debug());
    JARVIS_ASSERT(b.is_locked_for_debug());
    JARVIS_ASSERT(!a.try_lock());
    a.unlock();
    JARVIS_ASSERT(!a.is_locked_for_debug());
    JARVIS_ASSERT(b.is_locked_for_debug());
    b.unlock();
    JARVIS_ASSERT(!a.is_locked_for_debug());
    JARVIS_ASSERT(!b.is_locked_for_debug());
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Three-way nested lock acquisition.
// Input: lock A, B, C in order; unlock C, B, A.
// Expect: All three report held concurrently (holder published);
// all three report free after unwind in order.
// Depends: SpinLock
JARVIS_TEST(lock_order_three_way, "PRE: none | POST: none") {
    sync::SpinLock a;
    sync::SpinLock b;
    sync::SpinLock c;
    a.lock();
    b.lock();
    c.lock();
    JARVIS_ASSERT(a.is_locked_for_debug());
    JARVIS_ASSERT(b.is_locked_for_debug());
    JARVIS_ASSERT(c.is_locked_for_debug());
    JARVIS_ASSERT(a.holder() != nullptr);
    JARVIS_ASSERT(b.holder() != nullptr);
    JARVIS_ASSERT(c.holder() != nullptr);
    JARVIS_ASSERT(!a.try_lock());
    JARVIS_ASSERT(!b.try_lock());
    JARVIS_ASSERT(!c.try_lock());
    c.unlock();
    JARVIS_ASSERT(a.is_locked_for_debug());
    JARVIS_ASSERT(b.is_locked_for_debug());
    JARVIS_ASSERT(!c.is_locked_for_debug());
    b.unlock();
    JARVIS_ASSERT(a.is_locked_for_debug());
    JARVIS_ASSERT(!b.is_locked_for_debug());
    a.unlock();
    JARVIS_ASSERT(!a.is_locked_for_debug());
    JARVIS_ASSERT(!b.is_locked_for_debug());
    JARVIS_ASSERT(!c.is_locked_for_debug());
    JARVIS_TEST_PASS();
}

void register_lock_order_tests() {
    Logger::info("Registering lock order tests");
    JARVIS_REGISTER_TEST(lock_order_consistent_nesting);
    JARVIS_REGISTER_TEST(lock_order_mutex_nesting);
    JARVIS_REGISTER_TEST(lock_order_reverse_unlock);
    JARVIS_REGISTER_TEST(lock_order_three_way);
}
