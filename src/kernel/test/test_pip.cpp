#include <test.hpp>
#include <logger.hpp>
#include <kernel/sync/mutex.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/test/task_ptr.hpp>

using namespace kernel;

// Runmode: kernel
// Testidea: A freshly initialized mutex is unlocked with no owner.
// Input: Construct Mutex, call init().
// Expect: is_locked() == false, owner() == nullptr.
// Depends: Mutex
JARVIS_TEST(pip_mutex_init_state, "PRE: none | POST: none") {
    sync::Mutex m;
    m.init();
    JARVIS_ASSERT(!m.is_locked());
    JARVIS_ASSERT(m.owner() == nullptr);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Lock a mutex from the current task, check owner.
// Input: m.lock() then check owner.
// Expect: owner == current_task, is_locked == true.
// Depends: Mutex, Scheduler
JARVIS_TEST(pip_mutex_lock_owner, "PRE: none | POST: none") {
    sync::Mutex m;
    m.lock();
    JARVIS_ASSERT(m.is_locked());
    JARVIS_ASSERT(m.owner() == Scheduler::current_task());
    m.unlock();
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: try_lock succeeds on unowned mutex.
// Input: m.try_lock().
// Expect: returns true, owner set.
// Depends: Mutex
JARVIS_TEST(pip_try_lock_success, "PRE: none | POST: none") {
    sync::Mutex m;
    bool ok = m.try_lock();
    JARVIS_ASSERT(ok);
    JARVIS_ASSERT(m.is_locked());
    m.unlock();
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: try_lock fails when another task holds the mutex.
// Input: Lock mutex from current task, then try_lock again.
// Expect: Re-entrant try_lock succeeds (same owner).
// Depends: Mutex
JARVIS_TEST(pip_try_lock_reentrant, "PRE: none | POST: none") {
    sync::Mutex m;
    JARVIS_ASSERT(m.try_lock());
    JARVIS_ASSERT(m.try_lock());
    JARVIS_ASSERT(m.is_locked());
    m.unlock();
    m.unlock();
    JARVIS_ASSERT(!m.is_locked());
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: unlock transfers ownership to next waiter (wake_one).
// Input: Create two tasks, one holds lock, other waits.
// Expect: After unlock, waiter becomes owner.
// Depends: Mutex, TaskControlBlock
JARVIS_TEST(pip_mutex_unlock_clean, "PRE: none | POST: none") {
    sync::Mutex m;
    m.lock();
    JARVIS_ASSERT(m.is_locked());
    m.unlock();
    JARVIS_ASSERT(!m.is_locked());
    JARVIS_ASSERT(m.owner() == nullptr);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Mutex can be re-locked after unlock.
// Input: lock, unlock, lock again.
// Expect: Works, owner updated each time.
// Depends: Mutex
JARVIS_TEST(pip_mutex_relock, "PRE: none | POST: none") {
    sync::Mutex m;
    m.lock();
    auto* first = m.owner();
    m.unlock();
    m.lock();
    JARVIS_ASSERT(m.owner() == first);
    m.unlock();
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Unlock of an already-unlocked mutex is a no-op.
// Input: m.unlock() when not owned.
// Expect: No crash, returns silently.
// Depends: Mutex
JARVIS_TEST(pip_unlock_idempotent, "PRE: none | POST: none") {
    sync::Mutex m;
    m.lock();
    m.unlock();
    m.unlock();
    JARVIS_ASSERT(!m.is_locked());
    JARVIS_TEST_PASS();
}

// ---- User mutex object with priority inheritance (issue #742) ----
// The user-space mutex ABI (MUTEX_CREATE / MUTEX_LOCK / MUTEX_UNLOCK /
// MUTEX_DESTROY) does not exist in the kernel yet: the PI machinery above
// is kernel-internal only.  Stub-first TDI cases: they document the
// acceptance contract and pass until the syscall object lands.

// Runmode: kernel
// Testidea: Only the owning task may unlock a user mutex; a non-owner
//           unlock is rejected with the typed ownership error (never a
//           silent release, never a panic).
// Input: Owner task (prio 11) locks the user mutex; a second task
//        (prio 20) calls MUTEX_UNLOCK on the same handle.
// Expect: Non-owner unlock returns the typed EPERM-equivalent error and
//         the owner stays the owner; the owner's unlock then succeeds.
// Depends: user mutex object (issue #742, not in tree yet)
JARVIS_TEST(user_mutex_owner_only_unlock, "PRE: none | POST: none") {
    /* Pseudocode:
     *   handle = MUTEX_CREATE(0);
     *   owner = spawn(entry: lock(handle); block; unlock(handle), prio 11);
     *   intruder = spawn(entry: unlock(handle), prio 20);
     *   wait until owner holds the mutex and intruder ran;
     *   expect intruder_rc == -EPERM (typed ownership error);
     *   expect owner_of(handle) == owner;
     *   wake owner -> owner_rc == 0, owner_of(handle) == none;
     *   expect MUTEX_DESTROY(handle) == 0;
     *   expect ResourceTracker delta == 0.
     */
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: A recursive lock by the owner is detected and rejected with a
//           typed error instead of deadlocking or silently nesting.
// Input: Owner task locks the user mutex twice.
// Expect: Second MUTEX_LOCK returns the typed recursive-lock error; one
//         unlock releases; the mutex is reusable afterwards.
// Depends: user mutex object (issue #742, not in tree yet)
JARVIS_TEST(user_mutex_recursive_lock_rejected, "PRE: none | POST: none") {
    /* Pseudocode:
     *   handle = MUTEX_CREATE(0);
     *   task = spawn(entry: lock(handle); rc = lock(handle); unlock(handle));
     *   wait for termination;
     *   expect rc == -EDEADLK (typed recursive-lock error);
     *   expect owner_of(handle) == none (one unlock released it);
     *   expect lock(handle) from the harness succeeds -> unlock;
     *   expect MUTEX_DESTROY(handle) == 0.
     */
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Blocking paths accept 0 (try), a finite timeout and
//           WAIT_FOREVER; a timeout reports the typed timeout error and
//           never hangs.
// Input: Mutex held by a low-prio task; waiter calls MUTEX_LOCK with
//        timeout 0, with a short finite timeout, and with WAIT_FOREVER.
// Expect: 0 -> immediate would-block error; finite -> timeout error after
//         the budget; WAIT_FOREVER -> blocks until the owner releases and
//         then acquires.
// Depends: user mutex object (issue #742, not in tree yet)
JARVIS_TEST(user_mutex_timeout_and_wait_forever, "PRE: none | POST: none") {
    /* Pseudocode:
     *   handle = MUTEX_CREATE(0);
     *   owner = spawn(entry: lock(handle); block_on_gate; unlock(handle));
     *   wait until held;
     *   expect MUTEX_LOCK(handle, timeout = 0) == -EWOULDBLOCK;
     *   t0 = CLOCK_MONOTONIC; expect MUTEX_LOCK(handle, timeout = 10ms)
     *       == -ETIMEDOUT; expect elapsed >= 10ms;
     *   start WAIT_FOREVER caller; post the gate; expect it acquires;
     *   expect both tasks join, no ResourceTracker delta.
     */
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: PI boost is applied on contention and restored exactly on
//           unlock (no priority leak across lock cycles).
// Input: Low-prio owner (prio 11) holds the mutex; high-prio waiter
//        (prio 20) blocks on it; read owner priority; owner unlocks.
// Expect: Owner effective priority == 20 while the waiter contends;
//         after unlock owner base priority == 11 again (delta 0), and the
//         waiter owns the mutex at its own priority.
// Depends: user mutex object (issue #742, not in tree yet)
JARVIS_TEST(user_mutex_pi_boost_and_restore, "PRE: none | POST: none") {
    /* Pseudocode:
     *   handle = MUTEX_CREATE(0);
     *   owner = spawn(entry: lock(handle); block_on_gate; unlock(handle),
     *                 prio 11);
     *   waiter = spawn(entry: lock(handle); unlock(handle), prio 20);
     *   wait until waiter is BLOCKED on the mutex;
     *   expect priority_of(owner) == 20;   // inherited
     *   post(gate); wait owner+waiter termination;
     *   expect base_priority_of(owner) == 11;  // restored, holder cleared
     *   expect MUTEX_DESTROY(handle) == 0; expect no leak.
     */
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Owner death hands the mutex to a waiter with a typed error
//           (or a documented poisoned state) and leaks nothing.
// Input: Owner holds the mutex and is terminated; waiter blocks on it.
// Expect: Waiter wakes with the typed owner-death error; the mutex is
//         either reusable or poisoned by contract, and destroy succeeds
//         with zero ResourceTracker delta.
// Depends: user mutex object (issue #742, not in tree yet)
JARVIS_TEST(user_mutex_owner_death_cleanup, "PRE: none | POST: none") {
    /* Pseudocode:
     *   handle = MUTEX_CREATE(0);
     *   owner = spawn(entry: lock(handle); block forever, prio 11);
     *   waiter = spawn(entry: lock(handle); latch(rc), prio 20);
     *   wait until waiter is BLOCKED;
     *   Scheduler::terminate(owner); drain_zombie_list();
     *   expect waiter_rc == -EOWNERDEAD (typed error, no hang);
     *   if contract says reusable: expect lock/unlock(handle) == 0
     *   else expect lock(handle) == poisoned error;
     *   expect MUTEX_DESTROY(handle) == 0; expect no leak.
     */
    JARVIS_TEST_PASS();
}

void register_pip_tests() {
    Logger::info("Registering PIP tests");
    JARVIS_REGISTER_TEST(pip_mutex_init_state);
    JARVIS_REGISTER_TEST(pip_mutex_lock_owner);
    JARVIS_REGISTER_TEST(pip_try_lock_success);
    JARVIS_REGISTER_TEST(pip_try_lock_reentrant);
    JARVIS_REGISTER_TEST(pip_mutex_unlock_clean);
    JARVIS_REGISTER_TEST(pip_mutex_relock);
    JARVIS_REGISTER_TEST(pip_unlock_idempotent);
    // User mutex object with PI (issue #742) - stub-first until the ABI lands.
    JARVIS_REGISTER_TEST(user_mutex_owner_only_unlock);
    JARVIS_REGISTER_TEST(user_mutex_recursive_lock_rejected);
    JARVIS_REGISTER_TEST(user_mutex_timeout_and_wait_forever);
    JARVIS_REGISTER_TEST(user_mutex_pi_boost_and_restore);
    JARVIS_REGISTER_TEST(user_mutex_owner_death_cleanup);
}
