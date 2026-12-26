/// @file test_leak_gate.cpp
/// @brief #775 self-checks for the fail-closed zero-delta ResourceTracker
///        gate: full-field comparator, check()/restore() contract, and the
///        harness verdict predicate.  All state is local or restored before
///        exit; no test asserts its own S-line.

#include <test.hpp>
#include <logger.hpp>
#include <kernel/test/resource_tracker.hpp>

using namespace kernel;

// Runmode: kernel
// Testidea: counters_differ() compares every ResourceCounters field in both
//           directions.  Inject a +/- delta into each field of a local pair
//           and confirm detection; identical pairs return false.
// Input: Two local ResourceCounters values.
// Expect: identical -> false; any single-field delta -> true.
// Depends: kernel::test::counters_differ
JARVIS_TEST(leak_gate_counters_differ_all_fields, "PRE: none | POST: none") {
    test::ResourceCounters a{};
    test::ResourceCounters b{};
    JARVIS_ASSERT(!test::counters_differ(a, b));

    auto probe = [&](size_t &field) {
        field += 1;
        JARVIS_ASSERT(test::counters_differ(a, b));
        b = a;
    };

    for (size_t i = 0; i < MemPool::POOL_COUNT; ++i)
        probe(b.mempool_used[i]);
    probe(b.pmm_pages_used);
    probe(b.tasks);
    probe(b.bufpool_entries);
    probe(b.msg_queues);
    probe(b.notifies);
    probe(b.event_groups);
    probe(b.drivers);
    probe(b.pipe_buffers);
    probe(b.vnodes);
    probe(b.open_fds);
    probe(b.cap_objects);
    probe(b.cap_slots);
    probe(b.death_watches);
    probe(b.pager_registrations);
    probe(b.pager_faults);
    probe(b.pager_mappings);
    probe(b.posix_timers);
    probe(b.posix_timerfds);
    // Negative delta (b below a) is also caught by the != comparator.
    a.tasks = 1;
    b.tasks = 0;
    JARVIS_ASSERT(test::counters_differ(a, b));
    JARVIS_ASSERT(!test::counters_differ(a, a));
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: ResourceTracker::check() returns false on a visible delta with
//           log_detail=false (silent self-check), and restore() re-establishes
//           a clean baseline.
// Input: Captured live baseline, one injected counter delta.
// Expect: check false while perturbed, true after restore, zero visible delta.
// Depends: kernel::test::ResourceTracker
JARVIS_TEST(leak_gate_check_returns_false_and_restores,
            "PRE: none | POST: none") {
    auto &rt = test::ResourceTracker::instance();
    test::ResourceCounters base{};
    rt.capture(base);
    test::ResourceCounters cur = base;
    cur.tasks += 1;
    rt.restore(cur);
    JARVIS_ASSERT(test::counters_differ(base, cur));
    JARVIS_ASSERT(!rt.check(base, "unit", false));
    rt.restore(base);
    test::ResourceCounters after{};
    rt.capture(after);
    JARVIS_ASSERT(!test::counters_differ(base, after));
    JARVIS_ASSERT(rt.check(base, "unit", false));
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: test_verdict_passed() is fail-closed: only all three inputs true
//           yield a passing verdict.
// Input: All 8 truth-table combinations.
// Expect: true iff registry_clean && rsrc_clean && restore_ok.
// Depends: kernel::test::test_verdict_passed
JARVIS_TEST(leak_gate_verdict_predicate, "PRE: none | POST: none") {
    for (int r = 0; r < 2; ++r)
        for (int s = 0; s < 2; ++s)
            for (int o = 0; o < 2; ++o)
                JARVIS_ASSERT_EQ(
                    (r && s && o) ? 1ULL : 0ULL,
                    test::test_verdict_passed(r != 0, s != 0, o != 0)
                        ? 1ULL
                        : 0ULL);
    JARVIS_TEST_PASS();
}

void register_leak_gate_tests() {
    Logger::info("Registering leak gate self-check tests");
    JARVIS_REGISTER_TEST(leak_gate_counters_differ_all_fields);
    JARVIS_REGISTER_TEST(leak_gate_check_returns_false_and_restores);
    JARVIS_REGISTER_TEST(leak_gate_verdict_predicate);
}
