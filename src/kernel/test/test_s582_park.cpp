/*
 * NexIOS RTOS — S582 lock-park latch tests (issue #608)
 */

#include <test.hpp>
#include <logger.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/task/scheduler_lock_guard.hpp>
#include <kernel/core/global_state.hpp>
#include <kernel/arch/timer.hpp>
#include <kernel/arch/io.hpp>
#include <kernel/arch/hal/irq_guard.hpp>
#include <scope_guard.hpp>

using namespace kernel;
namespace gs = kernel::gs;

namespace {

inline void s582_wait_next_tick(uint64_t &last) {
    // Advance to next distinct tick value. Timer ISR advances ticks even
    // with scheduler_lock held; spin with pause until it changes.
    uint64_t cur = arch::Timer::ticks();
    // If last is 0 (first call), just wait for any change.
    uint64_t target = cur;
    while (arch::Timer::ticks() == target) {
        arch::pause();
    }
    last = arch::Timer::ticks();
}

TaskControlBlock *s582_make_blocked_target() {
    auto *t = TaskControlBlock::create(
        []() {
            for (;;)
                arch::hlt();
        },
        20, 10);
    if (!t)
        return nullptr;
    // Fabricate a BLOCKED runner: make it findable via Scheduler::find_task
    // (id table) and ensure it is not on any ready queue. The latch exists
    // for runners the tick observed as BLOCKED; here the tick is replaced
    // by direct arm.
    {
        arch::IrqGuard g;
        Scheduler::add_task(*t);
    }
    t->state = TaskState::BLOCKED;
    Scheduler::dequeue_ready(*t);
    return t;
}

} // namespace

// Runmode: kernel
// Testidea: Tripwire must still fire — 8 lock-evidenced ticks with a
//        latched BLOCKED runner panics (fail-closed, SCHED+17).
// Input: Hold scheduler_lock_, fabricate SelfLock latch for a BLOCKED
//        target, drive 8 distinct ticks via lockpark_service_tick_pre.
// Expect: 8th covered tick panics "sched: scheduler_lock_ unreleased"
//        (expected panic, harness PASS). Covered ==8 at panic.
// Depends: gs::lockpark_* R4' predicate, last_cover_tick dedupe
JARVIS_TEST(s582_park_tripwire_still_fires, "PRE: none | POST: none") {
    Scheduler::lockpark_reset_for_test();
    auto *target = s582_make_blocked_target();
    JARVIS_ASSERT(target != nullptr);
    gs::lockpark_latch_arm(target->id, target->generation,
                           static_cast<uint8_t>(gs::LockParkClass::SelfLock));
    JARVIS_ASSERT(gs::lockpark_is_latched(target->id, target->generation));
    // Fabricate lock evidence via per-CPU depth slot after the target is
    // created and added (add_task asserts depth==0, so set depth only after).
    scheduler_lock_depth[arch::cpu_index()] = 1;

    uint64_t last = arch::Timer::ticks();
    for (int i = 0; i < 8; ++i) {
        s582_wait_next_tick(last);
        gs::lockpark_service_tick_pre();
        // On KVM/TCG the tick ISR also runs pre/post/miss; the harness
        // call here is the task-context re-entrancy that the plan counts
        // as the combined path. With E true, each distinct tick must
        // accrue.
    }
    // Must not reach here — the 8th should have panicked.
    JARVIS_ASSERT_FMT(false, "tripwire did not panic covered=%lu",
                      gs::lockpark_covered_ticks(arch::cpu_index()));
    // Unreachable, but keep cleanup for static analysis.
    scheduler_lock_depth[arch::cpu_index()] = 0;
    Scheduler::lockpark_reset_for_test();
    Scheduler::terminate(*target, 0);
    Scheduler::drain_zombie_list();
}

// Runmode: kernel
// Testidea: Free-lock non-delivery must NOT escalate — 16 ticks with the
//        lock free reset the clock, warn once, and retain the latch.
// Input: Arm ExternalDenial for a live BLOCKED target with lock free,
//        let the tick ISR drive distinct ticks.
// Expect: escalated==0, covered==0, free_nodeliver>=16, still latched;
//        after target READY, woke_cleared==1. 16 is the minimum — extra
//        ticks due to scheduling jitter are tolerated (still free, still
//        no escalation), so the bound is >=16, not exactly 16.
// Depends: R4' free-lock reset path, free_warned one-shot
JARVIS_TEST(s582_park_free_lock_nodeliver_no_escalation,
            "PRE: none | POST: none") {
    Scheduler::lockpark_reset_for_test();
    auto *target = s582_make_blocked_target();
    JARVIS_ASSERT(target != nullptr);
    gs::lockpark_latch_arm(target->id, target->generation,
                           static_cast<uint8_t>(gs::LockParkClass::ExternalDenial));
    JARVIS_ASSERT(gs::lockpark_is_latched(target->id, target->generation));

    // Let the tick ISR drive the free-lock services. Each distinct
    // tick with E==false resets covered and bumps free_nodeliver; the
    // latch is retained. Wait until at least 16 have been observed,
    // with a timeout to avoid hanging if the ISR never runs.
    uint64_t t0 = arch::Timer::ticks();
    while (gs::lockpark_free_nodeliver_count() < 16ULL) {
        if (arch::Timer::ticks() - t0 > 10000ULL) {
            break;
        }
        arch::pause();
    }

    uint64_t esc = gs::lockpark_escalated_count();
    uint64_t cov = gs::lockpark_covered_ticks(arch::cpu_index());
    uint64_t free = gs::lockpark_free_nodeliver_count();
    bool still = gs::lockpark_is_latched(target->id, target->generation);

    bool ok = (esc == 0ULL && cov == 0ULL && free >= 16ULL && still);
    if (!ok) {
        Logger::info("free-lock: esc=%lu cov=%lu free=%lu still=%d", esc, cov,
                     free, still ? 1 : 0);
    }

    // Wake the target — next service should clear as woke.
    target->state = TaskState::READY;
    Scheduler::set_task_ready(*target);
    // Drive one service to observe the woke clear. Use IRQs off so we do
    // not race the next tick's ISR before checking.
    {
        arch::IrqGuard g;
        gs::lockpark_service_tick_pre();
    }
    uint64_t woke = gs::lockpark_woke_cleared_count();

    Scheduler::lockpark_reset_for_test();
    Scheduler::terminate(*target, 0);
    Scheduler::drain_zombie_list();

    JARVIS_ASSERT_EQ(0ULL, esc);
    JARVIS_ASSERT_EQ(0ULL, cov);
    JARVIS_ASSERT(free >= 16ULL);
    JARVIS_ASSERT(still);
    JARVIS_ASSERT_EQ(1ULL, woke);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Cover unit is distinct ticks — miss+post on same tick
//        increments at most once (last_cover_tick dedupe).
// Input: Hold lock, arm SelfLock, drive one tick with miss then post.
// Expect: covered==1 after first distinct tick, still 1 after second
//        pair on same tick value, 2 after next distinct tick.
// Depends: last_cover_tick dedupe at R4'
JARVIS_TEST(s582_park_cover_unit_is_ticks, "PRE: none | POST: none") {
    Scheduler::lockpark_reset_for_test();
    struct DepthRAII {
        ~DepthRAII() { scheduler_lock_depth[arch::cpu_index()] = 0; }
    } depth_raii;
    auto *target = s582_make_blocked_target();
    if (!target) {
        JARVIS_ASSERT(target != nullptr);
        return;
    }
    gs::lockpark_latch_arm(target->id, target->generation,
                           static_cast<uint8_t>(gs::LockParkClass::SelfLock));
    // Set depth after target is created/added (add_task asserts depth==0).
    scheduler_lock_depth[arch::cpu_index()] = 1;

    // Use IRQs off for manual dedupe checks to avoid ISR race.
    uint64_t c0, c1, c2, c3;
    {
        arch::IrqGuard g;
        gs::lockpark_service_tick_miss();
        c0 = gs::lockpark_covered_ticks(arch::cpu_index());
        // Same tick value (still holding IRQs off, so now hasn't changed):
        // second miss+post must not increment (dedupe).
        gs::lockpark_service_tick_miss();
        gs::lockpark_service_tick_post();
        c1 = gs::lockpark_covered_ticks(arch::cpu_index());
        gs::lockpark_service_tick_miss();
        gs::lockpark_service_tick_post();
        c2 = gs::lockpark_covered_ticks(arch::cpu_index());
    }
    // Next distinct tick: let the ISR accrue exactly one more increment.
    // Keep depth 1 and latch armed, wait for one tick, then immediately
    // freeze ticks (IRQs off) and clear depth to prevent further ISR
    // increments from reaching the 8-panic threshold before we can reset.
    uint64_t last = arch::Timer::ticks();
    s582_wait_next_tick(last);
    {
        arch::IrqGuard g;
        scheduler_lock_depth[arch::cpu_index()] = 0;
        c3 = gs::lockpark_covered_ticks(arch::cpu_index());
        if (c3 == c2) {
            // ISR may not have run yet due to IRQs off timing; drive one.
            gs::lockpark_service_tick_pre();
            c3 = gs::lockpark_covered_ticks(arch::cpu_index());
        }
    }

    // Reset before asserts so failures do not leave depth==1 for the
    // next test (which would trip the ENSURE at scheduler_registry:700).
    Logger::info("cover c0=%lu c1=%lu c2=%lu c3=%lu", c0, c1, c2, c3);
    scheduler_lock_depth[arch::cpu_index()] = 0;
    Scheduler::lockpark_reset_for_test();
    Scheduler::terminate(*target, 0);
    Scheduler::drain_zombie_list();

    JARVIS_ASSERT(c0 == 1ULL);
    JARVIS_ASSERT(c1 == 1ULL);
    JARVIS_ASSERT_EQ(c1, c2);
    JARVIS_ASSERT_EQ(2ULL, c3);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #718 epoch-keyed apply-defer streak — a cleared arm starts a
//        fresh deferral episode, so a short deferral of the new arm never
//        inherits the cancelled episode's stale streak (no fail-closed
//        panic).
// Input: Fabricated valid arm on the current CPU under one IrqGuard;
//        defer at T, defer at T+5, cancel + republish at T+10 (lock held),
//        clear lock depth + republish (lock free, expect apply 1),
//        optional fresh defer at T+20 with lock depth 1.
// Expect: returns 2, 2, 2 (failclosed==0, no panic), 1 (rearm flat),
//        optional T+20 returns 2.
// Depends: gs::scheduler_validate_pending_switch_gen, epoch/episode reset
//          in clear_pending_switch_atoms (#718)
JARVIS_TEST(s582_apply_defer_streak_epoch_keyed, "PRE: none | POST: none") {
    TaskControlBlock *t = TaskControlBlock::create(
        []() {
            for (;;)
                arch::hlt();
        },
        20, 0);
    auto task_cleanup = ScopeGuard([&]() {
        if (t != nullptr) {
            Scheduler::terminate(*t, 0);
        }
        Scheduler::drain_zombie_list();
    });
    JARVIS_ASSERT(t != nullptr);

    const uint64_t cpu = arch::cpu_index() % CONFIG_MAX_CPUS;
    const uint64_t orig_ticks = arch::Timer::ticks();
    arch::IrqGuard irq;
    auto episode_cleanup = ScopeGuard([&]() {
        scheduler_lock_depth[cpu] = 0;
        Scheduler::cancel_pending_switch_cpu(cpu);
        arch::Timer::set_ticks_for_test(orig_ticks);
        Scheduler::scheduler_apply_gate_reset_for_test();
    });

    Scheduler::scheduler_apply_gate_reset_for_test();
    Scheduler::add_task(*t);
    t->state = TaskState::RUNNING;
    Scheduler::dequeue_ready(*t);

    JARVIS_ASSERT(t->kernel_stack != nullptr);
    JARVIS_ASSERT(t->kernel_stack_top >
                  reinterpret_cast<uint64_t>(t->kernel_stack));
    const uint64_t stack_base = reinterpret_cast<uint64_t>(t->kernel_stack);
    const uint64_t arm_rsp =
        stack_base + ((t->kernel_stack_top - stack_base) / 2);
    static uint64_t static_save_word = 0;
    auto publish_arm = [&]() -> uint64_t {
        Scheduler::SwSlots::save_rsp_to() = &static_save_word;
        Scheduler::SwSlots::load_rsp_from() = arm_rsp;
        Scheduler::SwSlots::next_task_id() = t->id;
        __atomic_fetch_add(&Scheduler::SwSlots::generation(), 1ULL,
                           __ATOMIC_RELEASE);
        return __atomic_load_n(&Scheduler::SwSlots::generation(),
                               __ATOMIC_ACQUIRE);
    };

    constexpr uint64_t kT0 = 100;
    arch::Timer::set_ticks_for_test(kT0);
    const uint64_t gen = publish_arm();
    scheduler_lock_depth[cpu] = 1;

    // 1. First deferral at T: fresh episode starts at T, returns 2.
    const uint64_t defer_before = gs::apply_gate_defer_count();
    JARVIS_ASSERT_EQ(2, gs::scheduler_validate_pending_switch_gen(gen));
    JARVIS_ASSERT_EQ(defer_before + 1, gs::apply_gate_defer_count());

    // 2. Same arm at T+5 (streak 5 < 8): defer, no fail-closed.
    arch::Timer::set_ticks_for_test(kT0 + 5);
    JARVIS_ASSERT_EQ(2, gs::scheduler_validate_pending_switch_gen(gen));
    JARVIS_ASSERT_EQ(0ULL, gs::apply_gate_failclosed_count());

    // 3. Cancel clears the episode; republish at T+10 starts fresh and
    //    defers (return 2) without the stale since=T fail-closed panic.
    Scheduler::cancel_pending_switch_cpu(cpu);
    arch::Timer::set_ticks_for_test(kT0 + 10);
    const uint64_t gen2 = publish_arm();
    JARVIS_ASSERT_EQ(1ULL, scheduler_lock_depth[cpu]);
    JARVIS_ASSERT_EQ(2, gs::scheduler_validate_pending_switch_gen(gen2));
    JARVIS_ASSERT_EQ(0ULL, gs::apply_gate_failclosed_count());

    // 4. Lock free: republished arm applies (1), rearm stays flat; a fresh
    //    defer at T+20 with lock depth 1 returns 2.
    scheduler_lock_depth[cpu] = 0;
    JARVIS_ASSERT(!Scheduler::scheduler_lock_held());
    const uint64_t gen3 = publish_arm();
    const uint64_t rearm_before = gs::apply_gate_rearm_count();
    JARVIS_ASSERT_EQ(1, gs::scheduler_validate_pending_switch_gen(gen3));
    JARVIS_ASSERT_EQ(rearm_before, gs::apply_gate_rearm_count());
    JARVIS_ASSERT_EQ(0ULL, gs::apply_gate_failclosed_count());

    arch::Timer::set_ticks_for_test(kT0 + 20);
    scheduler_lock_depth[cpu] = 1;
    JARVIS_ASSERT_EQ(2, gs::scheduler_validate_pending_switch_gen(gen3));
    scheduler_lock_depth[cpu] = 0;

    JARVIS_TEST_PASS();
}

void register_s582_park_tests() {
    Logger::info("Registering s582 park tests");
    JARVIS_REGISTER_TEST(s582_park_free_lock_nodeliver_no_escalation);
    JARVIS_REGISTER_TEST(s582_park_cover_unit_is_ticks);
    JARVIS_REGISTER_TEST(s582_apply_defer_streak_epoch_keyed);
}

void register_s582_park_tripwire_tests() {
    Logger::info("Registering s582 park tripwire (expected panic)");
    JARVIS_REGISTER_TEST(s582_park_tripwire_still_fires);
}
