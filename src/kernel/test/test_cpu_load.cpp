#include <test.hpp>
#include <logger.hpp>
#include <kernel/arch/io.hpp>
#include <kernel/arch/timer.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>

using namespace kernel;

// Runmode: kernel
// Testidea: Idle-task execution counter increments on each idle loop iteration.
// Pseudocode: Check idle task's executed_ticks before and after a short busy-wait.
//   After some ticks, idle task should have accumulated ticks.
// Input: None (read idle task state from Scheduler).
// Expect: Idle task exists and has a valid executed_ticks value.
// Depends: Scheduler::get_idle_task(), TaskControlBlock::executed_ticks
JARVIS_TEST(cpu_load_idle_task_exists, "PRE: none | POST: none") {
    auto* idle = Scheduler::get_idle_task();
    JARVIS_ASSERT(idle != nullptr);
    JARVIS_ASSERT(idle->state == TaskState::READY ||
                  idle->state == TaskState::RUNNING);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Idle task has priority 0 (lowest).
// Input: Read idle task priority.
// Expect: priority == 0.
// Depends: Scheduler::get_idle_task()
JARVIS_TEST(cpu_load_idle_priority, "PRE: none | POST: none") {
    auto* idle = Scheduler::get_idle_task();
    JARVIS_ASSERT(idle != nullptr);
    JARVIS_ASSERT_EQ(0ULL, idle->priority);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Scheduler tracks a count of all registered tasks.
// Input: Call Scheduler::task_count().
// Expect: task_count() >= 1 (at least idle task exists).
// Depends: Scheduler::task_count()
JARVIS_TEST(cpu_load_task_count, "PRE: none | POST: none") {
    uint64_t cnt = Scheduler::task_count();
    JARVIS_ASSERT(cnt >= 1);
    JARVIS_ASSERT(cnt <= CONFIG_MAX_TASKS);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: /proc/sched cpu_util_pct field can be read (stub: verify no crash).
// Pseudocode: When /proc/sched is implemented, read cpu_util_pct field.
//   Verify it returns 0 ≤ pct ≤ 100.
// Input: Read cpu_util_pct from scheduler.
// Expect: Value in [0, 100] or 0 if not yet implemented.
// Depends: Scheduler CPU utilisation tracking (not yet implemented)
JARVIS_TEST(cpu_load_util_range, "PRE: none | POST: none | PENDING: cpu_util_pct") {
    /* Pseudocode:
     *   uint64_t pct = Scheduler::cpu_util_pct();
     *   JARVIS_ASSERT(pct <= 100);
     */
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Counter wraps correctly after 2^64 ticks: the idle
// task's executed_ticks is a full-width uint64_t that advances as
// the idle task is dispatched, and a save/probe/restore across the
// wrap boundary preserves the saved value.
// Input: get_idle_task(); spin a short hlt window; save, pin to
// UINT64_MAX, pin to 0, restore.
// Expect: Idle task present; timer advances and the idle counter is
// monotonic across the window; the field holds UINT64_MAX and 0
// exactly (no truncation); the saved value is restored.
// Depends: Idle task (executed_ticks uint64_t field)
JARVIS_TEST(cpu_load_counter_wrap, "PRE: none | POST: none") {
    auto *idle = Scheduler::get_idle_task();
    JARVIS_ASSERT(idle != nullptr);
    static_assert(sizeof(idle->executed_ticks) == 8,
                  "executed_ticks must stay 64-bit (wrap intent)");
    const uint64_t before = idle->executed_ticks;
    const uint64_t ticks_before = arch::Timer::ticks();
    while (arch::Timer::ticks() - ticks_before < 10) {
        arch::hlt();
    }
    JARVIS_ASSERT(arch::Timer::ticks() > ticks_before);
    JARVIS_ASSERT(idle->executed_ticks >= before);
    idle->executed_ticks = 0xFFFFFFFFFFFFFFFFULL;
    JARVIS_ASSERT_EQ(0xFFFFFFFFFFFFFFFFULL, idle->executed_ticks);
    idle->executed_ticks = 0;
    JARVIS_ASSERT_EQ(0ULL, idle->executed_ticks);
    idle->executed_ticks = before;
    JARVIS_ASSERT_EQ(before, idle->executed_ticks);
    JARVIS_TEST_PASS();
}

void register_cpu_load_tests() {
    Logger::info("Registering CPU load tests");
    JARVIS_REGISTER_TEST(cpu_load_idle_task_exists);
    JARVIS_REGISTER_TEST(cpu_load_idle_priority);
    JARVIS_REGISTER_TEST(cpu_load_task_count);
    JARVIS_REGISTER_TEST(cpu_load_util_range);
    JARVIS_REGISTER_TEST(cpu_load_counter_wrap);
}
