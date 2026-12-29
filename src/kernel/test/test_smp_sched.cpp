/*
 * NexIOS RTOS — SMP Phase C1 AP scheduling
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

/// @file test_smp_sched.cpp
/// @brief AP task execution tests (issue #25, Phase C1).
///        An AP-pinned kernel task must dispatch on the AP (proven by the
///        CPU index it observes), self-terminate through the genuine exit
///        path, and leave the AP parked on its idle — while BSP tasks run
///        unaffected.  A semaphore rendezvous exercises the cross-CPU
///        mailbox+IPI wake path end to end.  All tests pass trivially with
///        0 APs up (default single-CPU variant); the AP paths run under
///        the smp2 variant.  Teardown order is rigid: poll done, poll AP
///        back on idle, THEN drain (freeing a task the AP still runs on
///        trips the corruption detector).

#if defined(CONFIG_ARCH_X86_64)
#include <test.hpp>
#include <logger.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/task/sporadic_server.hpp>
#include <kernel/arch/x86_64/hal/smp.hpp>
#include <kernel/arch/cpu_context.hpp>
#include <kernel/arch/timer.hpp>
#include <kernel/arch/io.hpp>
#include <kernel/arch/irq_guard.hpp>
#include <kernel/arch/x86_64/hal/percpu.hpp>
#include <kernel/core/global_state.hpp>
#include <kernel/sync/semaphore.hpp>
#include <kernel/memory/mempool.hpp>
#include <kernel/memory/pmm.hpp>
#include <kernel/memory/vmm.hpp>
#include <kernel/test/test_isolate.hpp>
#include <scope_guard.hpp>
#include "test_sched_helpers.hpp"

using namespace kernel;

namespace {

// Shared rendezvous (file-static: no allocator involvement).
struct ApRendezvous {
    volatile uint64_t done = 0;
    volatile uint64_t ran_on = 0xFFFFFFFF;
    volatile uint64_t task_id = 0;
};

ApRendezvous g_ap_run{};
ApRendezvous g_ap_ipi{};
ApRendezvous g_bsp_run{};
kernel::sync::Semaphore g_ap_sem;

/// @brief True when @p reason names exactly @p expected (byte equality;
///        JARVIS_ASSERT_EQ would compare pointers).
bool expect_reason(const char *reason, const char *expected) {
    if (reason == nullptr || expected == nullptr)
        return reason == expected;
    size_t index = 0;
    while (expected[index] != '\0') {
        if (reason[index] != expected[index])
            return false;
        ++index;
    }
    return reason[index] == '\0';
}

/// @brief TSC-bounded poll (fail fast with a clear message instead of
///        hanging the suite when the AP never rendezvous).
bool poll_until(volatile uint64_t &flag, uint64_t value, uint64_t ms) {
    uint64_t freq = arch::Timer::tsc_freq_hz();
    uint64_t start = arch::rdtsc();
    uint64_t budget = (freq / 1000000ULL) * (ms * 1000ULL);
    while (flag != value) {
        if (freq != 0 && arch::rdtsc() - start > budget)
            return false;
        asm volatile("pause");
    }
    return true;
}

/// @brief RAII AP-quiesce window (issue #197): parks AP dispatch/drain
///        across a synchronous queue-surgery window. JARVIS_ASSERT is
///        record+return, so the destructor always runs (no wedged AP).
///        No sleeps/polls may span the window (the AP cannot rendezvous
///        while parked).
struct SmpQuiesceGuard {
    SmpQuiesceGuard() noexcept { Scheduler::quiesce_enter(); }
    ~SmpQuiesceGuard() noexcept { Scheduler::quiesce_exit(); }
    SmpQuiesceGuard(const SmpQuiesceGuard &) = delete;
    SmpQuiesceGuard &operator=(const SmpQuiesceGuard &) = delete;
};

/// @brief RAII AP-slot drive (issue #197): saves cpu_ctx(cpu).current and
///        installs a fixture, restoring on scope exit. JARVIS_ASSERT is
///        record+return — without this, an early return leaves the fake
///        slot behind: restore spares the orphan (AP-current), the next
///        snapshot pins its block as baseline, and the pin-skip feedback
///        loop makes it permanent.
struct SmpSlotGuard {
    uint64_t cpu;
    TaskControlBlock *saved;
    SmpSlotGuard(uint64_t c, TaskControlBlock *fixture) noexcept
        : cpu(c),
          saved(__atomic_load_n(&kernel::cpu_ctx(c).current,
                                __ATOMIC_ACQUIRE)) {
        // #706: the slot is read cross-CPU; §11.6 all-or-nothing per index.
        __atomic_store_n(&kernel::cpu_ctx(c).current, fixture,
                         __ATOMIC_RELEASE);
    }
    ~SmpSlotGuard() noexcept {
        __atomic_store_n(&kernel::cpu_ctx(cpu).current, saved,
                         __ATOMIC_RELEASE);
    }
    SmpSlotGuard(const SmpSlotGuard &) = delete;
    SmpSlotGuard &operator=(const SmpSlotGuard &) = delete;
};

/// @brief True when the AP is parked back on an idle task.
bool ap_parked_on_idle(uint64_t ms) {
    uint64_t freq = arch::Timer::tsc_freq_hz();
    uint64_t start = arch::rdtsc();
    uint64_t budget = (freq / 1000000ULL) * (ms * 1000ULL);
    for (;;) {
        TaskControlBlock *cur = Scheduler::current_on_cpu(1);
        if (cur && Scheduler::is_idle_task(cur))
            return true;
        if (freq != 0 && arch::rdtsc() - start > budget)
            return false;
        asm volatile("pause");
    }
}

// ---- #704 test 8 (RE-PARKED 2026-12-15 after the #705/#706 capture) ----
// Re-landed 2026-12-15 and run 6x on qe-station (x86_64 debug KVM -smp 2):
// 1x kernel-stack canary panic (#705), 2x assertion failures, 3x TIMEOUT
// after `[SMP-RESTORE] quarantined ...`.  The self-terminate refusal
// ("sched: terminate id=13 refused (remote-current)") recurs on every run
// that reaches boundary 1 (#706).  Logs archived on the station host at
// /home/arnold/qe-704-cap.  Re-enable once the kernel-side defects are
// fixed; the acceptance tally is #704's 15x KVM gate.
#if 1
/// @brief Bounded poll until the AP's published current is @p t (#704
///        test 8 step 1: the task must actually run on CPU1 before the
///        boundary, else the quarantine shape is never exercised).
bool poll_ap_runs(TaskControlBlock *t, uint64_t ms) {
    uint64_t freq = arch::Timer::tsc_freq_hz();
    uint64_t start = arch::rdtsc();
    uint64_t budget = (freq / 1000000ULL) * (ms * 1000ULL);
    while (Scheduler::current_on_cpu(1) != t) {
        if (freq != 0 && arch::rdtsc() - start > budget)
            return false;
        asm volatile("pause");
    }
    return true;
}

// ---- #704 test 8 state: abandoned AP task body (plan §TEST 8) ----
// P-C: pause-spin only, no yield/block/scheduler call. The canary is
// written EXACTLY once and only ever read afterwards (a rewriting
// canary would overwrite any rewind before the assertion reads it).
constexpr uint64_t kRestoreCanaryWords = 4;
// Deep enough that neither the task's own frame nor its ISR frames (a
// tick pushes ~200-300 B) can reach it, shallow enough that a stack
// rewind from the snapshot base would certainly overwrite it.
constexpr uint64_t kRestoreCanaryOffset = 1024; // below kernel_stack_top
constexpr size_t kTcbPoolIndex = 8;            // TCB pool (task.cpp)

volatile uint64_t g_restore_stop = 0;
volatile uint64_t g_restore_started = 0;
volatile uint64_t g_restore_canary_bad = 0;
uint64_t g_restore_canary_seed = 0;

void smp_restore_abandoned_entry() {
    auto *self = Scheduler::current_task();
    auto *canary = reinterpret_cast<volatile uint64_t *>(
        self->kernel_stack_top - kRestoreCanaryOffset);
    const uint64_t seed = g_restore_canary_seed;
    for (uint64_t i = 0; i < kRestoreCanaryWords; ++i) {
        canary[i] = seed + i; // once, before the loop
    }
    g_restore_started = 1;
    while (g_restore_stop == 0) {
        for (uint64_t i = 0; i < kRestoreCanaryWords; ++i) {
            if (canary[i] != seed + i) { // verify-only: never writes
                g_restore_canary_bad = 1;
            }
        }
        arch::pause();
    }
    // Block properly (INV-2: dequeue before reschedule) so the AP can move
    // on to idle and the harness joins us from the BSP.  A self-terminate
    // here is refused while the published AP current is stale, and a
    // refused terminate drops into an hlt loop that never dies.
    {
        arch::IrqGuard guard;
        self->state = TaskState::BLOCKED;
        Scheduler::dequeue_ready(*self);
    }
    Scheduler::reschedule();
    for (;;) {
        arch::hlt();
    }
}
#endif // 0 (#704 test 8 parked)

void ap_worker_entry() {
    g_ap_run.ran_on = arch::cpu_index();
    g_ap_run.done = 1;
    Scheduler::terminate(*Scheduler::current_task(), 0);
    for (;;) {
        arch::hlt();
    }
}

void ap_ipi_worker_entry() {
    g_ap_ipi.ran_on = arch::cpu_index();
    g_ap_sem.wait();
    g_ap_ipi.done = 1;
    Scheduler::terminate(*Scheduler::current_task(), 0);
    for (;;) {
        arch::hlt();
    }
}

void bsp_worker_entry() {
    g_bsp_run.ran_on = arch::cpu_index();
    g_bsp_run.done = 1;
    Scheduler::terminate(*Scheduler::current_task(), 0);
    for (;;) {
        arch::hlt();
    }
}

void placement_probe_entry() {
    for (;;) {
        arch::hlt();
    }
}

// Issue #23: semaphore-gated entry for partitioned-admission tests —
// admitted tasks block on first dispatch (never self-terminate mid-setup,
// never burn the CPU), keeping LUB scans and queue placement stable.
void smp_gate_entry() {
    auto *self = Scheduler::current_task();
    auto *gate = reinterpret_cast<sync::Semaphore *>(self->user_data);
    gate->wait();
}

} // namespace

// Runmode: kernel
// Testidea: A task pinned to CPU1 dispatches on the AP (not the BSP):
//           it records the CPU it observes, flags completion, and exits
//           through the genuine terminate path.  The AP must be parked
//           back on idle before the zombie is drained (else the corruption
//           detector trips on a freed current).
// Input: create + set_affinity(0x2) + add_task; poll done (2 s), poll
//        AP-on-idle (2 s), drain, verify removal.
// Expect: 0 APs: trivial pass. 1 AP: done==1, ran_on==1, AP on idle,
//         task gone after drain.
// Depends: affinity targeting, AP tick dispatch, switch_away on AP,
//         per-CPU current observation
JARVIS_TEST(smp_sched_ap_runs_pinned, "PRE: iocd | POST: none") {
    if (smp::ap_count() == 0) {
        // JARVIS_TEST_PASS() records only (no return) — return explicitly
        // or the body runs clamped to CPU0 below and fails ran_on == 1.
        JARVIS_TEST_PASS();
        return;
    }
    g_ap_run.done = 0;
    g_ap_run.ran_on = 0xFFFFFFFF;
    auto *t = TaskControlBlock::create(ap_worker_entry, 10, 10);
    JARVIS_ASSERT(t != nullptr);
    g_ap_run.task_id = t->id;
    Scheduler::set_affinity(*t, 0x2);
    Scheduler::add_task(*t);
    JARVIS_ASSERT(poll_until(g_ap_run.done, 1, 2000));
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(1), g_ap_run.ran_on);
    JARVIS_ASSERT(ap_parked_on_idle(2000));
    Scheduler::drain_zombie_list();
    JARVIS_ASSERT(Scheduler::find_task(g_ap_run.task_id) == nullptr);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: A BSP sem_post() to a waiter pinned on the AP travels the
//           cross-CPU mailbox+IPI path: the AP drains in its IPI handler,
//           dispatches on its next tick, and the waiter runs to completion.
// Input: create + set_affinity(0x2) + add_task (blocks in wait on AP);
//        poll BLOCKED, sem_post, poll done, poll AP-on-idle, drain.
// Expect: 0 APs: trivial pass. 1 AP: waiter ran_on==1, done==1, AP on
//         idle afterwards, task gone after drain.
// Depends: mailbox_publish/drain, SCHED IPI, semaphore wait/post
JARVIS_TEST(smp_sched_ipi_wake, "PRE: iocd | POST: none") {
    if (smp::ap_count() == 0) {
        // (see ap_runs_pinned: JARVIS_TEST_PASS() records only — return.)
        JARVIS_TEST_PASS();
        return;
    }
    g_ap_sem.init(0);
    g_ap_ipi.done = 0;
    g_ap_ipi.ran_on = 0xFFFFFFFF;
    auto *t = TaskControlBlock::create(ap_ipi_worker_entry, 10, 10);
    JARVIS_ASSERT(t != nullptr);
    g_ap_ipi.task_id = t->id;
    Scheduler::set_affinity(*t, 0x2);
    Scheduler::add_task(*t);
    // Wait until the worker blocks in sem_wait (bounded; then it can only
    // be woken through the mailbox+IPI path under test).
    {
        uint64_t freq = arch::Timer::tsc_freq_hz();
        uint64_t start = arch::rdtsc();
        uint64_t budget = (freq / 1000000ULL) * 2000000ULL;
        while (t->state != TaskState::BLOCKED) {
            if (t->state == TaskState::TERMINATED)
                break;
            if (freq != 0 && arch::rdtsc() - start > budget)
                break;
            asm volatile("pause");
        }
        JARVIS_ASSERT(t->state == TaskState::BLOCKED);
    }
    g_ap_sem.post();
    JARVIS_ASSERT(poll_until(g_ap_ipi.done, 1, 2000));
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(1), g_ap_ipi.ran_on);
    JARVIS_ASSERT(ap_parked_on_idle(2000));
    Scheduler::drain_zombie_list();
    JARVIS_ASSERT(Scheduler::find_task(g_ap_ipi.task_id) == nullptr);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: BSP-side scheduling is unaffected by AP bring-up: a CPU0
//           task dispatches on the BSP and completes while the AP idles
//           (or works) beside it.  Runs on every variant (no AP needed).
// Input: create (default affinity) + add_task; poll done; drain.
// Expect: done==1, ran_on==0, task gone after drain.
// Depends: default affinity, BSP dispatch path intact under C1
JARVIS_TEST(smp_sched_bsp_unaffected, "PRE: iocd | POST: none") {
    g_bsp_run.done = 0;
    g_bsp_run.ran_on = 0xFFFFFFFF;
    auto *t = TaskControlBlock::create(bsp_worker_entry, 10, 10);
    JARVIS_ASSERT(t != nullptr);
    uint64_t id = t->id;
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(0x1), t->cpu_affinity);
    Scheduler::add_task(*t);
    JARVIS_ASSERT(poll_until(g_bsp_run.done, 1, 2000));
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(0), g_bsp_run.ran_on);
    Scheduler::drain_zombie_list();
    JARVIS_ASSERT(Scheduler::find_task(id) == nullptr);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Changing a queued BLOCKED task's mask moves it between CPU
//           queues deterministically. The setup→assert→teardown window is
//           fully frozen (IrqGuard for the BSP tick/balancer, SmpQuiesceGuard
//           for the AP tick, issue #197): an AP tick's next_task() otherwise
//           dequeue-drops the BLOCKED probe mid-window, desyncing teardown.
// Input: register + BLOCKED + set_affinity(0x2) + enqueue (lands [1]);
//        set_affinity(0x3) (lowest bit 0 → moves to [0]).
// Expect: 0 APs: clamp path (stays [0]). 1 AP: [1] then [0], never both.
// Depends: Scheduler::set_affinity re-queue path, is_queued_on
JARVIS_TEST(smp_sched_cross_move, "PRE: iocd | POST: none") {
    auto *t = TaskControlBlock::create([]() {}, 10,
                                       TaskControlBlock::NO_PERIOD);
    JARVIS_ASSERT(t != nullptr);
    arch::IrqGuard frozen_world;
    SmpQuiesceGuard parked_ap;
    t->state = TaskState::BLOCKED;
    Scheduler::register_task(*t);
    Scheduler::set_affinity(*t, 0x2);
    Scheduler::enqueue_ready(*t);
    if (smp::ap_count() == 0) {
        JARVIS_ASSERT_EQ(static_cast<uint64_t>(0x1), t->cpu_affinity);
        JARVIS_ASSERT(Scheduler::is_queued_on(*t, 0));
    } else {
        JARVIS_ASSERT_EQ(static_cast<uint64_t>(0x2), t->cpu_affinity);
        JARVIS_ASSERT(Scheduler::is_queued_on(*t, 1));
        JARVIS_ASSERT(!Scheduler::is_queued_on(*t, 0));
        Scheduler::set_affinity(*t, 0x3);
        JARVIS_ASSERT_EQ(static_cast<uint64_t>(0x3), t->cpu_affinity);
        JARVIS_ASSERT(Scheduler::is_queued_on(*t, 0));
        JARVIS_ASSERT(!Scheduler::is_queued_on(*t, 1));
    }
    Scheduler::remove_task(*t);
    t->cleanup();
    MemPool::free(t);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Queue placement routes deterministically per mask: tasks
//           pinned 0x1 land on [0] exclusively, tasks pinned 0x2 land
//           on [1] exclusively (clamped to [0] with 0 APs).  Setup,
//           assert and teardown run PER TASK, never batched, inside one
//           frozen window (IrqGuard + SmpQuiesceGuard, issue #197):
//           next_task() dequeue-drops queued-but-BLOCKED occupants on
//           every tick, so any live tick scavenges probes before they
//           are asserted. Masks are asserted too (cpu_affinity is
//           tick-stable, unlike queue membership).
// Input: 4x (create + BLOCKED + register + pin [0x1,0x1,0x2,0x2] +
//        enqueue + assert + remove + cleanup + free), one task live.
// Expect: Per task: affinity == pinned-or-clamped mask;
//         is_queued_on(expected) && !is_queued_on(other).
// Depends: Scheduler::set_affinity clamp + re-queue path, is_queued_on
JARVIS_TEST(smp_sched_queue_placement_fanout, "PRE: iocd | POST: none") {
    constexpr uint64_t kMasks[4] = {0x1, 0x1, 0x2, 0x2};
    bool has_ap = smp::ap_count() > 0;
    arch::IrqGuard frozen_world;
    SmpQuiesceGuard parked_ap;
    for (uint64_t i = 0; i < 4; ++i) {
        TaskControlBlock *probe = TaskControlBlock::create(
            placement_probe_entry, 10, TaskControlBlock::NO_PERIOD);
        JARVIS_ASSERT(probe != nullptr);
        probe->state = TaskState::BLOCKED;
        Scheduler::register_task(*probe);
        Scheduler::set_affinity(*probe, kMasks[i]);
        uint64_t want = 0;
        uint64_t want_mask = 0x1;
        if (has_ap && kMasks[i] == 0x2) {
            want = 1;
            want_mask = 0x2;
        }
        JARVIS_ASSERT_EQ(want_mask, probe->cpu_affinity);
        Scheduler::enqueue_ready(*probe);
        JARVIS_ASSERT(Scheduler::is_queued_on(*probe, want));
        JARVIS_ASSERT(!Scheduler::is_queued_on(*probe, 1 - want));
        Scheduler::remove_task(*probe);
        probe->cleanup();
        MemPool::free(probe);
    }
    JARVIS_TEST_PASS();
}

// Issue #23: partitioned-admission test helpers — gated entries keep
// admitted tasks alive across setup windows (never self-terminate on a
// tick the way empty lambdas do); placement asserts run under one
// IrqGuard (cookbook Rule 2).
static TaskControlBlock *smp_make_task(uint64_t wcet, uint64_t period,
                                       sync::Semaphore *gate) {
    auto *t = TaskControlBlock::create(smp_gate_entry, 11, period);
    if (t == nullptr)
        return nullptr;
    t->wcet_ticks = wcet;
    t->user_data = gate;
    return t;
}

static void smp_destroy_denied(TaskControlBlock *t) {
    if (t == nullptr)
        return;
    JARVIS_ASSERT(Scheduler::find_task(t->id) == nullptr);
    TaskControlBlock::destroy(t);
}

// Runmode: kernel
// Testidea: per-CPU bound denies an overloaded destination partition.
// Input: A(60%) pinned to CPU1 (CPU0 when no AP), then B(60%) same target.
// Expect: A admitted; B → SCHED_ERR_ADMISSION_DENIED with tables and
// ResourceTracker unchanged (destroy_denied asserts absence).
// Depends: admission_check_cpu_locked via add_task_err (issue #23)
JARVIS_TEST(smp_sched_percpu_add_denies_overloaded_cpu,
            "PRE: none | POST: none") {
    bool has_ap = smp::ap_count() > 0;
    uint64_t cpu1 = has_ap ? 0x2 : 0x1;
    sync::Semaphore gate;
    gate.init(0, 1);
    // NOTE: B is positioned BEFORE A is added — the void set_affinity
    // wrapper runs the same destination probe, so positioning onto an
    // already-full CPU is (correctly) refused with the old mask kept.
    auto *b = smp_make_task(60, 100, &gate);
    JARVIS_ASSERT(b != nullptr);
    Scheduler::set_affinity(*b, cpu1);
    auto *a = smp_make_task(60, 100, &gate);
    JARVIS_ASSERT(a != nullptr);
    Scheduler::set_affinity(*a, cpu1);
    {
        arch::IrqGuard irq;
        JARVIS_ASSERT(Scheduler::add_task_err(*a) == errors::SCHED_ERR_OK);
        JARVIS_ASSERT(Scheduler::add_task_err(*b) ==
                      errors::SCHED_ERR_ADMISSION_DENIED);
    }
    smp_destroy_denied(b);
    gate.post();
    kernel::test::terminate_and_drain(*a);
    Scheduler::drain_zombie_list();
    // #792 family self-exit race: once the gate opens, A's entry returns
    // and the trampoline self-terminates it WITHOUT the zombie list, so
    // the drain above cannot reclaim a task that already exited — reap
    // explicitly (is_valid skips blocks the drain already freed).
    if (TaskControlBlock::is_valid(a) &&
        a->state == TaskState::TERMINATED) {
        delete a;
    }
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: affinity move into a saturated partition is denied and the
// source placement is fully retained (fail-closed migration gate).
// Input: M(implicit 100%) on CPU0 + F(60%) on CPU1; move M→CPU1.
// Expect (AP): DENIED, mask still 0x1, queued on 0 not 1. No AP:
// clamp no-op OK (masks collapse to CPU0 by design).
// Depends: Scheduler::set_affinity_err (issue #23)
JARVIS_TEST(smp_sched_set_affinity_denied_keeps_source,
            "PRE: none | POST: none") {
    bool has_ap = smp::ap_count() > 0;
    sync::Semaphore gate;
    gate.init(0, 1);
    auto *m = smp_make_task(0, 100, &gate);
    JARVIS_ASSERT(m != nullptr);
    auto *f = smp_make_task(60, 100, &gate);
    JARVIS_ASSERT(f != nullptr);
    if (has_ap)
        Scheduler::set_affinity(*f, 0x2);
    {
        arch::IrqGuard irq;
        JARVIS_ASSERT(Scheduler::add_task_err(*m) == errors::SCHED_ERR_OK);
        errors::SchedulerError fr = Scheduler::add_task_err(*f);
        if (has_ap) {
            JARVIS_ASSERT(fr == errors::SCHED_ERR_OK);
        } else {
            // No AP: F collapses onto CPU0 (M implicit 100% + 60 > 82),
            // so the fill itself is denied here — the move leg below is
            // smp2-only (single-CPU clamp moves are covered in
            // sched_affinity_err_cpu0_ok).
            JARVIS_ASSERT(fr == errors::SCHED_ERR_ADMISSION_DENIED);
            smp_destroy_denied(f);
            f = nullptr;
        }
        if (has_ap) {
            errors::SchedulerError r =
                Scheduler::set_affinity_err(*m, 0x2);
            JARVIS_ASSERT(r == errors::SCHED_ERR_ADMISSION_DENIED);
            JARVIS_ASSERT_EQ(static_cast<uint64_t>(0x1), m->cpu_affinity);
            JARVIS_ASSERT_EQ(static_cast<uint64_t>(0),
                             Scheduler::queue_target(*m));
            JARVIS_ASSERT(Scheduler::is_queued_on(*m, 0));
            JARVIS_ASSERT(!Scheduler::is_queued_on(*m, 1));
        } else {
            JARVIS_ASSERT(Scheduler::set_affinity_err(*m, 0x1) ==
                          errors::SCHED_ERR_OK);
        }
    }
    gate.post();
    kernel::test::terminate_and_drain(*m);
    if (f != nullptr)
        kernel::test::terminate_and_drain(*f);
    Scheduler::drain_zombie_list();
    // #792 family self-exit race (station KVM, #793 evidence): once the
    // gate opens, the entries return and the trampoline self-terminates
    // M/F WITHOUT the zombie list, so the drain above cannot reclaim a
    // task that already exited — reap explicitly (is_valid skips blocks
    // the drain already freed), same as the percpu_add test above.
    if (TaskControlBlock::is_valid(m) &&
        m->state == TaskState::TERMINATED) {
        delete m;
    }
    if (f != nullptr && TaskControlBlock::is_valid(f) &&
        f->state == TaskState::TERMINATED) {
        delete f;
    }
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: exempt moves are always allowed, even into a saturated CPU.
// Input: saturate CPU1 (60%), add aperiodic task on CPU0, move it to CPU1.
// Expect: move returns OK, mask + queue follow the target on both
// variants (single-CPU collapses to a no-op OK).
// Depends: set_affinity_err exemption path (issue #23)
JARVIS_TEST(smp_sched_exempt_move_always_allowed,
            "PRE: none | POST: none") {
    bool has_ap = smp::ap_count() > 0;
    sync::Semaphore gate;
    gate.init(0, 1);
    auto *fill = smp_make_task(60, 100, &gate);
    JARVIS_ASSERT(fill != nullptr);
    if (has_ap)
        Scheduler::set_affinity(*fill, 0x2);
    auto *ap = smp_make_task(0, 0, &gate);
    JARVIS_ASSERT(ap != nullptr);
    {
        arch::IrqGuard irq;
        JARVIS_ASSERT(Scheduler::add_task_err(*fill) ==
                      errors::SCHED_ERR_OK);
        JARVIS_ASSERT(Scheduler::add_task_err(*ap) == errors::SCHED_ERR_OK);
        JARVIS_ASSERT(Scheduler::set_affinity_err(
                          *ap, has_ap ? 0x2 : 0x1) == errors::SCHED_ERR_OK);
        if (has_ap) {
            JARVIS_ASSERT_EQ(static_cast<uint64_t>(0x2), ap->cpu_affinity);
            JARVIS_ASSERT(Scheduler::is_queued_on(*ap, 1));
        }
    }
    gate.post();
    gate.post();
    kernel::test::terminate_and_drain(*fill);
    kernel::test::terminate_and_drain(*ap);
    Scheduler::drain_zombie_list();
    // #792 family self-exit race (station KVM, #793 evidence — sometimes
    // this test instead of the set_affinity one): reap explicitly after
    // the drain, same as the percpu_add test above.
    if (TaskControlBlock::is_valid(fill) &&
        fill->state == TaskState::TERMINATED) {
        delete fill;
    }
    if (TaskControlBlock::is_valid(ap) &&
        ap->state == TaskState::TERMINATED) {
        delete ap;
    }
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: balancer_tick moves only non-RT tasks (RT never selected —
// the structural migration-safety property) and honors the destination
// probe for whatever it moves.
// Input: 1 periodic RT task + 4 aperiodic mask-0x3 tasks on CPU0.
// Expect (AP): migration_count[0] >= 1, RT still targets CPU0, every
// moved task targets CPU1. No AP: early return, counts unchanged.
// Depends: balancer_tick candidate filter + probe (issues #61/#23)
JARVIS_TEST(smp_sched_balancer_moves_nonrt_keeps_rt,
            "PRE: none | POST: none") {
    bool has_ap = smp::ap_count() > 0;
    sync::Semaphore gate;
    gate.init(0, 1);
    auto *rt = smp_make_task(0, 10, &gate);
    JARVIS_ASSERT(rt != nullptr);
    TaskControlBlock *workers[4] = {};
    // #709: JARVIS_ASSERT is record+return, so a failed assertion anywhere
    // below would skip the teardown and leak rt + 4 workers.  `added` counts
    // the tasks that reached the scheduler; a created-but-unadded TCB owns no
    // scheduler state and is destroyed directly.  The guard is the ONLY
    // teardown path (the success path falls through to it as well).
    uint64_t added = 0;
    auto teardown = ScopeGuard([&]() {
        gate.post();
        if (added >= 1)
            kernel::test::terminate_and_drain(*rt);
        else
            smp_destroy_denied(rt);
        for (uint64_t i = 0; i < 4; ++i) {
            if (added >= i + 2)
                kernel::test::terminate_and_drain(*workers[i]);
            else
                smp_destroy_denied(workers[i]);
        }
        Scheduler::drain_zombie_list();
        // #792 family self-exit race (see the percpu_add test): reap
        // explicitly after the drain — is_valid skips drain-freed
        // blocks; smp_destroy_denied cases are covered by their own
        // destroy path.
        if (added >= 1 && TaskControlBlock::is_valid(rt) &&
            rt->state == TaskState::TERMINATED) {
            delete rt;
        }
        for (uint64_t i = 0; i < 4; ++i) {
            if (added >= i + 2 && TaskControlBlock::is_valid(workers[i]) &&
                workers[i]->state == TaskState::TERMINATED) {
                delete workers[i];
            }
        }
    });
    for (uint64_t i = 0; i < 4; ++i) {
        workers[i] = smp_make_task(0, 0, &gate);
        JARVIS_ASSERT(workers[i] != nullptr);
        if (has_ap)
            Scheduler::set_affinity(*workers[i], 0x3);
    }
    {
        arch::IrqGuard irq;
        Scheduler::add_task(*rt);
        ++added;
        for (uint64_t i = 0; i < 4; ++i) {
            Scheduler::add_task(*workers[i]);
            ++added;
        }
        Scheduler::reset_migration_counts();
        Scheduler::balancer_tick();
        if (!has_ap) {
            JARVIS_ASSERT_EQ(static_cast<uint64_t>(0),
                             Scheduler::migration_count(0));
        } else {
            JARVIS_ASSERT(Scheduler::migration_count(0) >= 1);
            JARVIS_ASSERT_EQ(static_cast<uint64_t>(0),
                             Scheduler::queue_target(*rt));
            uint64_t moved = 0;
            for (uint64_t i = 0; i < 4; ++i) {
                if (Scheduler::queue_target(*workers[i]) == 1)
                    ++moved;
            }
            JARVIS_ASSERT(moved >= 1);
        }
    }
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: partitioned admission diverges from the legacy global sum:
// system-wide 130% still admits when no single partition is overfull.
// Input: A(60%) CPU0 + B(60%) CPU1, then C(wcet 10) CPU0 (70<=82).
// Expect: all three admitted (single-CPU: B targets CPU0 and is denied
// instead — 120>82 — while A and C still admit; the partition key, not
// the global sum, decides in both cases).
// Depends: admission_check_cpu_locked partition key (issue #23)
JARVIS_TEST(smp_sched_percpu_partition_divergence,
            "PRE: none | POST: none") {
    bool has_ap = smp::ap_count() > 0;
    sync::Semaphore gate;
    gate.init(0, 1);
    auto *a = smp_make_task(60, 100, &gate);
    JARVIS_ASSERT(a != nullptr);
    auto *b = smp_make_task(60, 100, &gate);
    JARVIS_ASSERT(b != nullptr);
    auto *c = smp_make_task(10, 100, &gate);
    JARVIS_ASSERT(c != nullptr);
    if (has_ap) {
        Scheduler::set_affinity(*b, 0x2);
    }
    {
        arch::IrqGuard irq;
        JARVIS_ASSERT(Scheduler::add_task_err(*a) == errors::SCHED_ERR_OK);
        errors::SchedulerError rb = Scheduler::add_task_err(*b);
        if (has_ap) {
            JARVIS_ASSERT(rb == errors::SCHED_ERR_OK);
        } else {
            JARVIS_ASSERT(rb == errors::SCHED_ERR_ADMISSION_DENIED);
            smp_destroy_denied(b);
            b = nullptr;
        }
        JARVIS_ASSERT(Scheduler::add_task_err(*c) == errors::SCHED_ERR_OK);
    }
    gate.post();
    kernel::test::terminate_and_drain(*a);
    if (b != nullptr)
        kernel::test::terminate_and_drain(*b);
    kernel::test::terminate_and_drain(*c);
    Scheduler::drain_zombie_list();
    // #792 family self-exit race (see the percpu_add test above): reap
    // explicitly after the drain — is_valid skips drain-freed blocks.
    if (TaskControlBlock::is_valid(a) &&
        a->state == TaskState::TERMINATED) {
        delete a;
    }
    if (b != nullptr && TaskControlBlock::is_valid(b) &&
        b->state == TaskState::TERMINATED) {
        delete b;
    }
    if (TaskControlBlock::is_valid(c) &&
        c->state == TaskState::TERMINATED) {
        delete c;
    }
    JARVIS_TEST_PASS();
}

/// @brief Never-returning entry for AP-current observation (issue #197).
/// Spins until terminated externally; the test, not the entry, owns the
/// lifecycle (contrast smp_gate_entry, which self-completes on post).
void smp_forever_entry() {
    for (;;) {
        arch::pause();
    }
}

// Runmode: kernel
// Testidea: The zombie drain never frees a task that is current on the
// AP (never free a live stack, scheduler.hpp:846).
// Input: Forever-task pinned to CPU1, observed AP-current; force
// TERMINATED + release_zombie; drain + cleanup_step_try.
// Expect: zombie_count pinned, magic intact, still AP-current; after the
// AP leaves (affinity CPU0 + tick), a re-drain frees it. Single-CPU:
// drain frees immediately (spare never triggers).
// Depends: drain_zombie_list/cleanup_step_try spare, is_current_on_any_cpu
JARVIS_TEST(smp_drain_spares_ap_current, "PRE: none | POST: none") {
    // Deterministic core: drive cpu_ctx(1).current directly (the exact
    // predicate input of is_current_on_any_cpu) instead of racing the AP
    // tick — a live-AP observation would flake on tick timing. The
    // fixture is never enqueued, but the LIVE AP still reads/writes its
    // own cpu_ctx slot on every tick, so the fake-current window runs
    // fully frozen (IrqGuard + SmpQuiesceGuard, issue #197); otherwise a
    // tick overwrites the slot mid-window and corrupts both the
    // experiment and the AP's real current task.
    auto *runner = TaskControlBlock::create(smp_forever_entry, 11, 0);
    JARVIS_ASSERT(runner != nullptr);
    // Boundary join (#718 run-5): a previous test's teardown can leave a
    // just-terminated task published as an AP's current for a few
    // instructions. Freezing first would spare it forever and fail the
    // solitude assert below, so let the AP leave it (bounded, yielding)
    // before the frozen window starts.
    for (uint64_t c = 1; c < CONFIG_MAX_CPUS; ++c) {
        TaskControlBlock *cur = Scheduler::current_on_cpu(c);
        if (cur != nullptr && TaskControlBlock::is_valid(cur) &&
            cur->state == TaskState::TERMINATED)
            (void)kernel::test::wait_cpu_leaves_current(cur);
    }
    arch::IrqGuard frozen_world;
    SmpQuiesceGuard parked_ap;
    // Establish zombie-list solitude first: a stale zombie from an earlier
    // test would be drained instead of the runner, breaking the count
    // asserts below (each test's own boundary check owns attributing its
    // leak; this test only needs a known starting state).
    Scheduler::drain_zombie_list();
    // A drain may legitimately leave a zombie that cannot be reaped now:
    // published as current on a CPU (#197: never free a live stack), a
    // pinned baseline TCB, or a wait-collect retained corpse. The frozen
    // window cannot resolve any of them, so the survivors form the
    // baseline; the runner spare/reap deltas below stay exact.
    TaskControlBlock *leftover_tcb[CONFIG_MAX_TASKS] = {};
    const uint64_t leftover =
        Scheduler::snapshot_zombies(leftover_tcb, CONFIG_MAX_TASKS);
    // Force the zombie state directly (bypasses terminate_err: this test
    // targets the DRAIN gate, not the terminate gate).
    runner->state = TaskState::TERMINATED;
    Scheduler::release_zombie(*runner);
    const uint64_t zombies_before = Scheduler::zombie_count();
    JARVIS_ASSERT_EQ(leftover + 1, zombies_before);
    // Simulate AP-current: the drain must spare (never free a live stack).
    // Slot restores via RAII even on early return (see SmpSlotGuard).
    {
        SmpSlotGuard ap_is_runner(1, runner);
        Scheduler::drain_zombie_list();
        JARVIS_ASSERT_EQ(zombies_before, Scheduler::zombie_count());
        JARVIS_ASSERT(runner->magic == TaskControlBlock::TCB_MAGIC);
        JARVIS_ASSERT(Scheduler::is_current_on_any_cpu(runner));
        Scheduler::cleanup_step_try();
        JARVIS_ASSERT_EQ(zombies_before, Scheduler::zombie_count());
        JARVIS_ASSERT(runner->magic == TaskControlBlock::TCB_MAGIC);
    }
    // AP leaves (slot restored by the guard): the re-drain must free
    // exactly the runner, leaving only the baseline spares.
    Scheduler::drain_zombie_list();
    JARVIS_ASSERT_EQ(leftover, Scheduler::zombie_count());
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: terminate_err refuses an AP-current target with
// SCHED_ERR_REMOTE_CURRENT and zero mutation.
// Input: Forever-task pinned to CPU1, observed AP-current;
// terminate_err from the BSP.
// Expect: REMOTE_CURRENT, state/queues/zombie list unmutated, block
// live; self-terminate path still returns SCHED_ERR_OK. Single-CPU:
// terminate_err returns SCHED_ERR_OK.
// Depends: Scheduler::terminate_err refusal predicate
JARVIS_TEST(smp_terminate_remote_current_refused, "PRE: none | POST: none") {
    // Same frozen window as the drain test: driving the live AP slot
    // while the AP ticks corrupts both sides (issue #197).
    auto *runner = TaskControlBlock::create(smp_forever_entry, 11, 0);
    JARVIS_ASSERT(runner != nullptr);
    arch::IrqGuard frozen_world;
    SmpQuiesceGuard parked_ap;
    // Register before the terminate calls: since #668 terminate_err refuses a
    // foreign (unregistered) TCB reference in its locked phase, so the
    // post-guard leg below would never reach SCHED_ERR_OK.
    Scheduler::add_task(*runner);
    uint64_t zombies_before = Scheduler::zombie_count();
    {
        SmpSlotGuard ap_is_runner(1, runner);
        // Refusal with zero mutation: still live, no zombie queued.
        zombies_before = Scheduler::zombie_count();
        const errors::SchedulerError refused =
            Scheduler::terminate_err(*runner, 0);
        JARVIS_ASSERT_EQ(errors::SCHED_ERR_REMOTE_CURRENT, refused);
        JARVIS_ASSERT(runner->state != TaskState::TERMINATED);
        JARVIS_ASSERT(runner->magic == TaskControlBlock::TCB_MAGIC);
        JARVIS_ASSERT_EQ(zombies_before, Scheduler::zombie_count());
        JARVIS_ASSERT(Scheduler::is_current_on_any_cpu(runner));
    }
    // AP leaves (slot restored by the guard): the same call must now
    // succeed and the drain must free.
    JARVIS_ASSERT_EQ(errors::SCHED_ERR_OK,
                     Scheduler::terminate_err(*runner, 0));
    JARVIS_ASSERT(runner->state == TaskState::TERMINATED);
    Scheduler::drain_zombie_list();
    JARVIS_ASSERT_EQ(zombies_before, Scheduler::zombie_count());
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Quiesce windows nest (issue #197): an outer test/harness
//           window brackets paths like set_affinity_err that quiesce
//           internally — the AP must stay parked until the OUTERMOST
//           exit (a bool flag unparks mid-window and reopens the
//           cross_move race).
// Input: enter, enter, exit, exit with depth asserts between.
// Expect: depth 2 → 1 (still parked) → 0. No asserts inside a live
//         window (an early return would wedge the AP parked).
// Depends: Scheduler::quiesce_enter/exit depth counter
JARVIS_TEST(smp_quiesce_nesting_composes, "PRE: none | POST: none") {
    uint64_t d_pre = Scheduler::quiesce_depth();
    Scheduler::quiesce_enter();
    Scheduler::quiesce_enter();
    uint64_t d_two = Scheduler::quiesce_depth();
    Scheduler::quiesce_exit();
    uint64_t d_one = Scheduler::quiesce_depth();
    Scheduler::quiesce_exit();
    uint64_t d_zero = Scheduler::quiesce_depth();
    // All asserts AFTER the window is fully closed: an early return
    // inside would wedge the AP parked.
    JARVIS_ASSERT_EQ(0ULL, d_pre);
    JARVIS_ASSERT_EQ(2ULL, d_two);
    JARVIS_ASSERT_EQ(1ULL, d_one);
    JARVIS_ASSERT_EQ(0ULL, d_zero);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #704 acceptance - a foreign live task (created by the test,
//           running on the AP, abandoned) survives snapshot_restore: the
//           boundary quarantines it (pinned, off the free list, context
//           and stack intact, re-admitted to the registry) instead of
//           rewinding it, and the NEXT boundary rolls the exemption back
//           once the task is dead.
// Input: x86_64 -smp 2; create + affinity CPU1 + add_task, poll AP-current;
//        drive snapshot_restore() from the body (boundary 1), assert,
//        join, boundary 2, assert roll-back.
// Expect: 0 APs: trivial pass. 1 AP: registry identity, RUNNING, pinned and
//         not reclaimed, rsp in own stack, canary words intact, AP IRQ tsc
//         advances; after boundary 2: reclaimed, not pinned, id gone.
// Depends: #704 quarantine layers, snapshot_restore body entry,
//          MemPool pinned/reclaimed queries, per-CPU current
JARVIS_TEST(smp_restore_remote_current_survives, "PRE: none | POST: none") {
    // RE-PARKED 2026-12-15 - see the capture block above the #if 0 helpers.
    JARVIS_TEST_PASS();
#if 1
    // P-A: without a second CPU there is no foreign task to quarantine.
    if (smp::ap_count() == 0) {
        JARVIS_TEST_PASS();
        return;
    }
    g_restore_stop = 0;
    g_restore_started = 0;
    g_restore_canary_bad = 0;
    g_restore_canary_seed = 0x704CA4A100ULL;

    auto *t = TaskControlBlock::create(smp_restore_abandoned_entry, 11, 0);
    JARVIS_ASSERT(t != nullptr);
    Scheduler::set_affinity(*t, 0x2);
    {
        arch::IrqGuard guard;
        Scheduler::add_task(*t);
    }
    const uint64_t t_id = t->id;
    // P-B / step 1: the AP actually dispatches it before the boundary.
    JARVIS_ASSERT(poll_ap_runs(t, 2000));
    // The AP-current publish precedes the entry body; wait for the body
    // itself (canary written, loop entered) before taking the boundary.
    JARVIS_ASSERT(poll_until(g_restore_started, 1, 2000));
    // Join is unconditional: JARVIS_ASSERT is record+return, and an early
    // return with a live AP task would leak it into every later test.
    struct RestoreJoinGuard {
        TaskControlBlock *task;
        bool armed = true;
        void join() {
            g_restore_stop = 1;
            (void)ap_parked_on_idle(2000);
            (void)Scheduler::terminate_err(*task, 0);
        }
        ~RestoreJoinGuard() {
            if (armed)
                join();
        }
    } join_guard{t};

    const uint64_t stack_base = reinterpret_cast<uint64_t>(t->kernel_stack);
    const uint64_t stack_top = t->kernel_stack_top;
    const uint64_t stack_phys = t->stack_phys_;
    const size_t free_before = MemPool::pool_free_count(kTcbPoolIndex);
    const bool vfs_touched = kernel::gs::get_vfs_touched();

    // Boundary 1: must quarantine the AP task, never rewind it.
    (void)kernel::test::snapshot_restore(
        "smp_restore_remote_current_survives#1");

    // (i) registry identity (re-admission; the id-table hit is the proof
    // that restore_percpu accepted the AP's current).
    JARVIS_ASSERT(Scheduler::find_task(t_id) == t);
    // (ii) live TCB with the stable RUNNING label (P-B).
    JARVIS_ASSERT(t->magic == TaskControlBlock::TCB_MAGIC);
    JARVIS_ASSERT(t->state == TaskState::RUNNING);
    // (iii) quarantined: pinned and not reclaimed, and the harness's own
    // quarantine membership query agrees.
    JARVIS_ASSERT(MemPool::is_block_pinned(t));
    JARVIS_ASSERT(!MemPool::is_block_reclaimed(t));
    JARVIS_ASSERT(kernel::test::snapshot_foreign_admissible(t));
    JARVIS_ASSERT(kernel::test::snapshot_foreign_quarantined_count() >= 1);
    // (iv) no stack rewind / no context rewrite.
    JARVIS_ASSERT(t->context.rsp >= stack_base);
    JARVIS_ASSERT(t->context.rsp < stack_top);
    const uint64_t canary_va = arch::HHDM_OFFSET + stack_phys +
                               (stack_top - stack_base) -
                               kRestoreCanaryOffset;
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    const auto *canary = reinterpret_cast<const uint64_t *>(canary_va);
    for (uint64_t i = 0; i < kRestoreCanaryWords; ++i) {
        JARVIS_ASSERT_EQ(g_restore_canary_seed + i, canary[i]);
    }
    JARVIS_ASSERT_EQ(0ULL, g_restore_canary_bad);
    // (v) AP liveness: its IRQ-entry stamp advances (no #678 wedge).
    const uint64_t irq_tsc_before = arch::per_cpu[1].irq_entry_tsc;
    const uint64_t tsc_start = arch::rdtsc();
    // Bounded 250 ms budget: 1 ms is below one TCG tick under load (the
    // stamp advances only on an AP interrupt entry).
    while (arch::rdtsc() - tsc_start < arch::Timer::tsc_freq_hz() / 4) {
        arch::pause();
    }
    JARVIS_ASSERT(arch::per_cpu[1].irq_entry_tsc > irq_tsc_before);
    // (vi) declared leak: the churn-independent half is (iii); the free
    // count delta is exactly -1 only when no daemon reload ran.
    const size_t free_after = MemPool::pool_free_count(kTcbPoolIndex);
    if (!vfs_touched) {
        // #710: the quarantine retains the block the live task ALREADY owned
        // (kept out of the free list), so the boundary must leave the free
        // count exactly as it was - it neither rewinds the block nor consumes
        // a second one.  The earlier `free_before - 1` expectation assumed a
        // new consumption and was wrong.
        JARVIS_ASSERT_EQ(free_before, free_after);
    } else {
        Logger::info("[#704] pool delta: before=%u after=%u (daemon reload)",
                     static_cast<unsigned>(free_before),
                     static_cast<unsigned>(free_after));
    }

    // Join: stop the body, wait until the AP is off it (the body blocks),
    // then terminate from the BSP (a self-terminate is refused while the
    // published AP current is stale, #704 finding) and leave the zombie
    // for boundary 2's unpin + drain.
    g_restore_stop = 1;
    JARVIS_ASSERT(ap_parked_on_idle(2000));
    JARVIS_ASSERT_EQ(errors::SCHED_ERR_OK, Scheduler::terminate_err(*t, 0));
    join_guard.armed = false;

    // Boundary 2: unpin_stale_exemptions() + drain_zombie_list() cycle.
    (void)kernel::test::snapshot_restore(
        "smp_restore_remote_current_survives#2");
    JARVIS_ASSERT(MemPool::is_block_reclaimed(t));
    JARVIS_ASSERT(Scheduler::find_task(t_id) == nullptr);
    JARVIS_ASSERT(!MemPool::is_block_pinned(t));
    JARVIS_ASSERT(!kernel::test::snapshot_foreign_admissible(t));
    JARVIS_TEST_PASS();
#endif // 0 (#704 test 8 parked)
}

/// @brief Bounded poll until @p t's scheduling label is @p want (#706).
bool poll_task_state(TaskControlBlock *t, TaskState want, uint64_t ms) {
    uint64_t freq = arch::Timer::tsc_freq_hz();
    uint64_t start = arch::rdtsc();
    uint64_t budget = (freq / 1000000ULL) * (ms * 1000ULL);
    while (t->state != want) {
        if (freq != 0 && arch::rdtsc() - start > budget)
            return false;
        asm volatile("pause");
    }
    return true;
}

// Runmode: kernel
// Testidea: #706 INV-1b/INV-1a - a foreign AP task that BLOCKED just before
//           a boundary keeps its live label across quarantine admission
//           (never laundered to RUNNING), and the AP repairs its own
//           published current on the first post-quiesce tick.
// Input: x86_64 -smp 2; CPU1-pinned task enters the parked body; the BSP
//        opens an outer quiesce window (AP dispatch parked, so the block's
//        arm cannot be applied), tells the body to stop (it blocks),
//        takes a snapshot boundary, then closes the window.
// Expect: after the boundary the task is still BLOCKED, registered and
//         quarantined; after quiesce_exit the AP leaves it for idle; the
//         BSP terminate then succeeds; the next boundary reclaims it.
// Depends: #704 quarantine, #706 AP-current repair, admit_foreign_task
JARVIS_TEST(smp_quarantine_admit_preserves_blocked_state,
            "PRE: none | POST: none") {
    if (smp::ap_count() == 0) {
        JARVIS_TEST_PASS();
        return;
    }
    g_restore_stop = 0;
    g_restore_started = 0;
    g_restore_canary_bad = 0;
    g_restore_canary_seed = 0x706B10C000ULL;

    auto *t = TaskControlBlock::create(smp_restore_abandoned_entry, 11, 0);
    JARVIS_ASSERT(t != nullptr);
    Scheduler::set_affinity(*t, 0x2);
    {
        arch::IrqGuard guard;
        Scheduler::add_task(*t);
    }
    const uint64_t t_id = t->id;
    JARVIS_ASSERT(poll_ap_runs(t, 2000));
    JARVIS_ASSERT(poll_until(g_restore_started, 1, 2000));
    // Join is unconditional: an early return must never leave a live AP task.
    struct BlockedJoinGuard {
        TaskControlBlock *task;
        bool armed = true;
        ~BlockedJoinGuard() {
            if (!armed)
                return;
            g_restore_stop = 1;
            (void)ap_parked_on_idle(2000);
            (void)Scheduler::terminate_err(*task, 0);
        }
    } join_guard{t};

    {
        SmpQuiesceGuard quiesce;
        g_restore_stop = 1; // body leaves the loop and blocks (INV-2 order)
        JARVIS_ASSERT(poll_task_state(t, TaskState::BLOCKED, 2000));
        JARVIS_ASSERT(!t->in_ready_queue_);
        kernel::test::snapshot_restore(
            "smp_quarantine_admit_preserves_blocked_state#1");
        // INV-1b: the live label survives admission - never RUNNING.
        JARVIS_ASSERT(t->state == TaskState::BLOCKED);
        JARVIS_ASSERT(Scheduler::find_task(t_id) == t);
        JARVIS_ASSERT(MemPool::is_block_pinned(t));
        JARVIS_ASSERT(kernel::test::snapshot_foreign_admissible(t));
    } // quiesce_exit -> kick -> AP reconciles and dispatches away
    // INV-1a: the AP left the blocked task for an idle without any BSP
    // write to its current cache.
    JARVIS_ASSERT(ap_parked_on_idle(2000));
    JARVIS_ASSERT_EQ(errors::SCHED_ERR_OK, Scheduler::terminate_err(*t, 0));
    join_guard.armed = false;
    kernel::test::snapshot_restore(
        "smp_quarantine_admit_preserves_blocked_state#2");
    JARVIS_ASSERT(MemPool::is_block_reclaimed(t));
    JARVIS_ASSERT(Scheduler::find_task(t_id) == nullptr);
    JARVIS_ASSERT(!MemPool::is_block_pinned(t));
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #705 sweep - a user entry naming a frame taken over after the
//        snapshot is cleared, a live user entry is left untouched.
// Input: two fresh PMM pages mapped at free user VAs in a scratch
//        (cloned) root; mark only the first frame as taken over; run the
//        sweep hook.
// Expect: exactly one entry cleared; the marked VA resolves to no frame;
//         the unmarked VA still resolves to its frame; no resource delta.
// Depends: #705 skip bitmap + sweep, PMM, VMM.
JARVIS_TEST(smp_705_sweep_clears_taken_over_user_entry,
            "PRE: none | POST: none") {
    // Scratch address space: the sweep clears entries, so running it on the
    // live root would mutate real mappings and the page-table pages the
    // test allocates there could never be reclaimed (PMM leak, seen on
    // KVM).  free_user_pages() reclaims the whole USER-owned subtree.
    const uint64_t root = VMM::clone_kernel_pml4();
    JARVIS_ASSERT(root != 0);
    auto teardown = ScopeGuard([&]() {
        VMM::free_user_pages(root);
        PMM::free_page(root);
    });
    // Find two adjacent free user-half pages (2 MiB-granular scan).
    uint64_t probe_va = 0x0000600000000000ULL;
    while (probe_va < 0x0000700000000000ULL &&
           (VMM::virt_to_phys_in_pml4(probe_va, root) != 0 ||
            VMM::virt_to_phys_in_pml4(probe_va + arch::PAGE_SIZE, root) != 0)) {
        probe_va += arch::PAGE_SIZE * 512;
    }
    JARVIS_ASSERT(probe_va < 0x0000700000000000ULL);
    const uint64_t va_taken = probe_va;
    const uint64_t va_live = probe_va + arch::PAGE_SIZE;
    const uint64_t phys_taken = PMM::alloc_user_page();
    const uint64_t phys_live = PMM::alloc_user_page();
    JARVIS_ASSERT(phys_taken != 0);
    JARVIS_ASSERT(phys_live != 0);
    VMM::map_page_in_pml4(va_taken, phys_taken, true, true, root);
    VMM::map_page_in_pml4(va_live, phys_live, true, true, root);
    JARVIS_ASSERT_EQ(phys_taken, VMM::virt_to_phys_in_pml4(va_taken, root));
    JARVIS_ASSERT_EQ(phys_live, VMM::virt_to_phys_in_pml4(va_live, root));
    kernel::test::snapshot_mark_taken_over_for_test(phys_taken /
                                                    arch::PAGE_SIZE);
    const uint64_t cleared =
        kernel::test::snapshot_sweep_user_entries_for_test(root);
    JARVIS_ASSERT_EQ(1ULL, cleared);
    JARVIS_ASSERT_EQ(0ULL, VMM::virt_to_phys_in_pml4(va_taken, root));
    JARVIS_ASSERT_EQ(phys_live, VMM::virt_to_phys_in_pml4(va_live, root));
    VMM::unmap_page_in_pml4(va_live, root);
    PMM::free_page(phys_taken);
    PMM::free_page(phys_live);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #720 admission-reason hook - the test-visible reason is the
//           gate's own first rejecting row/gate, in gate order, read-only.
// Input: one stand-alone kernel TCB in RUNNING state (Row Q); mutate one
//        field at a time (user flag, page table, kstack slot, attached
//        object, buffer handle, reply wait), pin it as Row P, and drive
//        the G12 capacity seam with explicit counts.
// Expect: exact reason strings per gate, Row S before the G rows, G2
//         before G8 on a doubly-invalid shape, every scheduler/pool
//         counter and TCB field byte-identical across the hook calls,
//         0 resource delta.
// Depends: snapshot_foreign_admissible(reason), _for_capacity_test,
//          classify_foreign_row/foreign_gate_reason parity
JARVIS_TEST(smp_restore_foreign_rejected, "PRE: none | POST: none") {
    SimpleTaskPtr task(TaskControlBlock::create([]() {}, 10,
                                                TaskControlBlock::NO_PERIOD));
    JARVIS_ASSERT(task != nullptr);
    TaskControlBlock *t = task.get();
    // A fresh TCB is Row S (READY, unpinned); G-row shapes are Row Q.
    t->state = TaskState::RUNNING;
    const uint64_t tasks_before = Scheduler::task_count();
    const uint64_t quarantined_before =
        kernel::test::snapshot_foreign_quarantined_count();
    const uint64_t table_before = t->get_page_table();
    const int32_t buffer_before = t->buf_list_head;
    const uint64_t slot_va_before = t->kstack_slot_va_;
    const uint64_t slot_size_before = t->kstack_slot_size_;
    const char *reason = nullptr;

    bool admitted = kernel::test::snapshot_foreign_admissible(*t, &reason);
    JARVIS_ASSERT(admitted);
    JARVIS_ASSERT(reason == nullptr);

    // Row order: a non-RUNNING unpinned task is Row S, before any G gate.
    t->state = TaskState::READY;
    admitted = kernel::test::snapshot_foreign_admissible(*t, &reason);
    t->state = TaskState::RUNNING;
    JARVIS_ASSERT(!admitted);
    JARVIS_ASSERT(expect_reason(reason, "row S not executing"));

    // Row P: pinned while outside the RUNNING class.
    t->state = TaskState::READY;
    MemPool::pin_block(t);
    admitted = kernel::test::snapshot_foreign_admissible(*t, &reason);
    MemPool::unpin_block(t);
    t->state = TaskState::RUNNING;
    JARVIS_ASSERT(!admitted);
    JARVIS_ASSERT(expect_reason(reason, "quarantined task left the RUNNING "
                                        "class"));

    // G2: user task.
    t->is_user_ = true;
    admitted = kernel::test::snapshot_foreign_admissible(*t, &reason);
    t->is_user_ = false;
    JARVIS_ASSERT(!admitted);
    JARVIS_ASSERT(expect_reason(reason, "G2 user task"));

    // G5: no page table, then a page-aligned phys address outside every
    // PMM-managed window (a random low page can be PMM-owned and would
    // validate as a 1-frame private root on x86).
    constexpr uint64_t UNMANAGED_PHYS = 0xFFFFFFFF000ULL;
    t->clear_page_table();
    admitted = kernel::test::snapshot_foreign_admissible(*t, &reason);
    t->install_page_table(table_before);
    JARVIS_ASSERT(!admitted);
    JARVIS_ASSERT(expect_reason(reason, "G5 no page table"));
    t->swap_page_table(UNMANAGED_PHYS);
    admitted = kernel::test::snapshot_foreign_admissible(*t, &reason);
    t->swap_page_table(table_before);
    JARVIS_ASSERT(!admitted);
    JARVIS_ASSERT(expect_reason(reason, "G5 private tables"));

    // G6: a kstack slot outside the window.
    t->kstack_slot_va_ =
        CONFIG_KSTACK_WINDOW_BASE + CONFIG_KSTACK_WINDOW_SIZE;
    t->kstack_slot_size_ = 0;
    admitted = kernel::test::snapshot_foreign_admissible(*t, &reason);
    t->kstack_slot_va_ = slot_va_before;
    t->kstack_slot_size_ = slot_size_before;
    JARVIS_ASSERT(!admitted);
    JARVIS_ASSERT(expect_reason(reason, "G6 kstack slot"));

    // G7: a pool-backed object attached to the TCB's intrusive list.
    kernel::task::SporadicServer server;
    const bool attached = t->attach_object(&server);
    admitted = kernel::test::snapshot_foreign_admissible(*t, &reason);
    t->detach_object(&server);
    JARVIS_ASSERT(attached);
    JARVIS_ASSERT(!admitted);
    JARVIS_ASSERT(expect_reason(reason, "G7 pool-backed object attached"));

    // G8: a held buffer handle.
    t->buf_list_head = 0;
    admitted = kernel::test::snapshot_foreign_admissible(*t, &reason);
    t->buf_list_head = buffer_before;
    JARVIS_ASSERT(!admitted);
    JARVIS_ASSERT(expect_reason(reason, "G8 buffer handle held"));

    // G10: an outstanding reply wait.
    t->reply_wait = true;
    admitted = kernel::test::snapshot_foreign_admissible(*t, &reason);
    t->reply_wait = false;
    JARVIS_ASSERT(!admitted);
    JARVIS_ASSERT(expect_reason(reason, "G10 reply-wait outstanding"));

    // Order proof: G2 wins over a later gate on a doubly-invalid shape.
    t->is_user_ = true;
    t->buf_list_head = 0;
    admitted = kernel::test::snapshot_foreign_admissible(*t, &reason);
    t->is_user_ = false;
    t->buf_list_head = buffer_before;
    JARVIS_ASSERT(!admitted);
    JARVIS_ASSERT(expect_reason(reason, "G2 user task"));

    // G12 capacity seam: live counts admit, saturation and wrap reject.
    admitted = kernel::test::snapshot_foreign_admissible_for_capacity_test(
        *t, &reason, 0, 0);
    JARVIS_ASSERT(admitted);
    admitted = kernel::test::snapshot_foreign_admissible_for_capacity_test(
        *t, &reason, CONFIG_MAX_TASKS, 0);
    JARVIS_ASSERT(!admitted);
    JARVIS_ASSERT(expect_reason(reason, "G12 task capacity"));
    admitted = kernel::test::snapshot_foreign_admissible_for_capacity_test(
        *t, &reason, 0, CONFIG_MAX_TASKS);
    JARVIS_ASSERT(!admitted);
    admitted = kernel::test::snapshot_foreign_admissible_for_capacity_test(
        *t, &reason, UINT64_MAX, 0);
    JARVIS_ASSERT(!admitted);

    // Residue: the hooks mutate nothing (counters, pool flags, TCB bytes).
    JARVIS_ASSERT_EQ(tasks_before, Scheduler::task_count());
    JARVIS_ASSERT_EQ(quarantined_before,
                     kernel::test::snapshot_foreign_quarantined_count());
    JARVIS_ASSERT_EQ(table_before, t->get_page_table());
    JARVIS_ASSERT_EQ(buffer_before, t->buf_list_head);
    JARVIS_ASSERT_EQ(slot_va_before, t->kstack_slot_va_);
    JARVIS_ASSERT_EQ(slot_size_before, t->kstack_slot_size_);
    JARVIS_ASSERT(!t->is_user_);
    JARVIS_ASSERT(t->task_obj_head_ == nullptr);
    JARVIS_ASSERT(!t->reply_wait);
    JARVIS_ASSERT(t->state == TaskState::RUNNING);
    JARVIS_ASSERT(!MemPool::is_block_pinned(t));
    JARVIS_ASSERT(!MemPool::is_block_reclaimed(t));
    JARVIS_TEST_PASS();
}

void register_smp_sched_tests() {
    Logger::info("Registering smp sched tests");
    JARVIS_REGISTER_TEST(smp_sched_ap_runs_pinned);
    JARVIS_REGISTER_TEST(smp_sched_ipi_wake);
    JARVIS_REGISTER_TEST(smp_sched_bsp_unaffected);
    JARVIS_REGISTER_TEST(smp_sched_cross_move);
    JARVIS_REGISTER_TEST(smp_sched_queue_placement_fanout);
    JARVIS_REGISTER_TEST(smp_sched_percpu_add_denies_overloaded_cpu);
    JARVIS_REGISTER_TEST(smp_sched_set_affinity_denied_keeps_source);
    JARVIS_REGISTER_TEST(smp_sched_exempt_move_always_allowed);
    JARVIS_REGISTER_TEST(smp_sched_balancer_moves_nonrt_keeps_rt);
    JARVIS_REGISTER_TEST(smp_sched_percpu_partition_divergence);
    JARVIS_REGISTER_TEST(smp_drain_spares_ap_current);
    JARVIS_REGISTER_TEST(smp_terminate_remote_current_refused);
    JARVIS_REGISTER_TEST(smp_quiesce_nesting_composes);
    JARVIS_REGISTER_TEST(smp_restore_remote_current_survives);
    JARVIS_REGISTER_TEST(smp_quarantine_admit_preserves_blocked_state);
    JARVIS_REGISTER_TEST(smp_705_sweep_clears_taken_over_user_entry);
    JARVIS_REGISTER_TEST(smp_restore_foreign_rejected);
}
#endif // CONFIG_ARCH_X86_64
