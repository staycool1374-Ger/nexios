#include <test.hpp>
#include <logger.hpp>
#include <kernel/task/task.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/memory/pmm.hpp>

using namespace kernel;

// Runmode: kernel
// Testidea: Verify remaining_ticks equals period_ticks at task creation.
// Input: Create tasks with various period values.
// Expect: remaining_ticks == period_ticks for each.
// Depends: TaskControlBlock::create
JARVIS_TEST(budget_initial_remaining, "PRE: none | POST: none") {
    auto* t = TaskControlBlock::create([]() {}, 5, 10);
    JARVIS_ASSERT(t != nullptr);
    JARVIS_ASSERT_EQ(10ULL, t->period_ticks);
    JARVIS_ASSERT_EQ(10ULL, t->remaining_ticks);
    t->cleanup();
    delete t;
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Verify executed_ticks starts at 0 for a new task.
// Input: Create a task and check executed_ticks.
// Expect: executed_ticks == 0.
// Depends: TaskControlBlock::create
JARVIS_TEST(budget_executed_ticks_initial, "PRE: none | POST: none") {
    auto* t = TaskControlBlock::create([]() {}, 5, 10);
    JARVIS_ASSERT(t != nullptr);
    JARVIS_ASSERT_EQ(0ULL, t->executed_ticks);
    t->cleanup();
    delete t;
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Create a task with period 0 — edge case.
// Input: period_ticks = 0.
// Expect: Task created, remaining_ticks == 0, does not crash.
// Depends: TaskControlBlock::create
JARVIS_TEST(budget_zero_period, "PRE: none | POST: none") {
    auto* t = TaskControlBlock::create([]() {}, 5, 0);
    JARVIS_ASSERT(t != nullptr);
    JARVIS_ASSERT_EQ(0ULL, t->remaining_ticks);
    JARVIS_ASSERT_EQ(0ULL, t->period_ticks);
    t->cleanup();
    delete t;
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Create a task with large period value.
// Input: period_ticks = UINT64_MAX - 1.
// Expect: Task created, remaining_ticks matches.
// Depends: TaskControlBlock::create
JARVIS_TEST(budget_large_period, "PRE: none | POST: none") {
    auto* t = TaskControlBlock::create([]() {}, 5, UINT64_MAX - 1);
    JARVIS_ASSERT(t != nullptr);
    JARVIS_ASSERT_EQ(UINT64_MAX - 1, t->remaining_ticks);
    t->cleanup();
    delete t;
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Multiple tasks with different periods.
// Input: Create three tasks with periods 5, 10, 20.
// Expect: Each task has correct remaining_ticks.
// Depends: TaskControlBlock::create
JARVIS_TEST(budget_varying_periods, "PRE: none | POST: none") {
    auto* a = TaskControlBlock::create([]() {}, 5, 5);
    auto* b = TaskControlBlock::create([]() {}, 5, 10);
    auto* c = TaskControlBlock::create([]() {}, 5, 20);
    JARVIS_ASSERT(a != nullptr && b != nullptr && c != nullptr);
    JARVIS_ASSERT_EQ(5ULL, a->remaining_ticks);
    JARVIS_ASSERT_EQ(10ULL, b->remaining_ticks);
    JARVIS_ASSERT_EQ(20ULL, c->remaining_ticks);
    a->cleanup(); delete a;
    b->cleanup(); delete b;
    c->cleanup(); delete c;
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Different priority tasks have period independent of priority.
// Input: Create tasks with same period but different priorities.
// Expect: remaining_ticks depends only on period_ticks.
// Depends: TaskControlBlock::create
JARVIS_TEST(budget_priority_independent, "PRE: none | POST: none") {
    auto* low = TaskControlBlock::create([]() {}, 1, 10);
    auto* high = TaskControlBlock::create([]() {}, 127, 10);
    JARVIS_ASSERT(low != nullptr && high != nullptr);
    JARVIS_ASSERT_EQ(10ULL, low->remaining_ticks);
    JARVIS_ASSERT_EQ(10ULL, high->remaining_ticks);
    low->cleanup(); delete low;
    high->cleanup(); delete high;
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Issue #649 (INV-PMM-1): window_capacity_pages matches the
// frozen window geometry (end - base), is positive, and is a strict
// sub-span of the bitmap total on x86 (off-x86 the window is the whole
// usable span by design).
// Input: read window_base_page/window_end_page/window_capacity_pages.
// Expect: capacity == end - base, capacity > 0.
// Depends: PMM::window_capacity_pages (pure geometry, no alloc)
JARVIS_TEST(pmm_window_capacity_pages_matches_geometry,
            "PRE: none | POST: none") {
    const uint64_t base = PMM::window_base_page();
    const uint64_t end = PMM::window_end_page();
    const uint64_t cap = PMM::window_capacity_pages();
    JARVIS_ASSERT(end >= base);
    JARVIS_ASSERT_EQ(end - base, cap);
    JARVIS_ASSERT(cap > 0);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Issue #649: the boot memory budget is window-scoped, not
// span-scoped — remaining budget fits inside the window capacity and is
// non-zero after boot handover.
// Input: read remaining_memory_budget + window_capacity_pages.
// Expect: 0 < remaining <= capacity.
// Depends: Scheduler::init_memory_budget(window_pages) call site
JARVIS_TEST(admission_budget_window_scoped, "PRE: none | POST: none") {
#if CONFIG_MEMORY_BUDGET
    const uint64_t cap = PMM::window_capacity_pages();
    const uint64_t remaining = Scheduler::remaining_memory_budget();
    JARVIS_ASSERT(cap > 0);
    JARVIS_ASSERT(remaining > 0);
    JARVIS_ASSERT(remaining <= cap);
#else
    JARVIS_TEST_PASS();
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Issue #649: the window capacity anchors reservation —
// reserving capacity+1 fails, reserving the observed available succeeds,
// releasing restores it (CAS round-trip, no leak).
// Input: remaining = remaining_memory_budget; reserve(cap+1) /
// reserve(avail) / release(avail).
// Expect: over-reserve false; exact reserve true with remaining dropping
// by avail; release restores the start value.
// Depends: Scheduler::reserve/release_memory_pages (lock-free CAS)
JARVIS_TEST(admission_budget_capacity_anchor_roundtrip,
            "PRE: none | POST: none") {
#if CONFIG_MEMORY_BUDGET
    const uint64_t cap = PMM::window_capacity_pages();
    const uint64_t start = Scheduler::remaining_memory_budget();
    JARVIS_ASSERT(cap > 0);
    JARVIS_ASSERT(!Scheduler::reserve_memory_pages(cap + 1));
    JARVIS_ASSERT_EQ(start, Scheduler::remaining_memory_budget());
    if (start > 0) {
        JARVIS_ASSERT(Scheduler::reserve_memory_pages(start));
        JARVIS_ASSERT_EQ(0ULL, Scheduler::remaining_memory_budget());
        Scheduler::release_memory_pages(start);
        JARVIS_ASSERT_EQ(start, Scheduler::remaining_memory_budget());
    }
#endif
    JARVIS_TEST_PASS();
}

void register_budget_tests() {
    Logger::info("Registering budget tests");
    JARVIS_REGISTER_TEST(budget_initial_remaining);
    JARVIS_REGISTER_TEST(budget_executed_ticks_initial);
    JARVIS_REGISTER_TEST(budget_zero_period);
    JARVIS_REGISTER_TEST(budget_large_period);
    JARVIS_REGISTER_TEST(budget_varying_periods);
    JARVIS_REGISTER_TEST(budget_priority_independent);
    JARVIS_REGISTER_TEST(pmm_window_capacity_pages_matches_geometry);
    JARVIS_REGISTER_TEST(admission_budget_window_scoped);
    JARVIS_REGISTER_TEST(admission_budget_capacity_anchor_roundtrip);
}
