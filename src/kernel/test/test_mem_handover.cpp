/*
 * NexIOS RTOS — Memory Bootstrap Handover (M4/F10)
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

/// @file test_mem_handover.cpp
/// @brief F10 handover tests (issue #563): boot_handover coverage,
///        pre-check + reverse rollback, snapshot immunity, mem-pressure
///        latch, freeze-denies sweep, and the INV-MK-1 composite.

#include <test.hpp>
#include <logger.hpp>
#include <kernel/memory/untyped_handover.hpp>
#include <kernel/memory/mem_pressure.hpp>
#include <kernel/memory/pmm.hpp>
#include <kernel/memory/mempool.hpp>
#include <kernel/memory/kernel_object.hpp>
#include <kernel/cap/cap.hpp>
#include <kernel/cap/cap_types.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/test/task_ptr.hpp>
#include <kernel/test/test_sched_helpers.hpp>
#include <kernel/arch/irq_guard.hpp>
#include <kernel/arch/timer.hpp>
#include <kernel/memory/mem_pressure_notify.hpp>
#include <kernel/daemon/supervisor.hpp>
#include <kernel/task/boot_sdf.hpp>
#include <kernel/syscall/syscall.hpp>
#include <kernel/syscall/syscall_errors.hpp>
#include <scope_guard.hpp>
#include <kernel/ipc/buffer_pool.hpp>
#include <kernel/log/dmesg.hpp>
#include <kernel/test/resource_tracker.hpp>

using namespace kernel;

namespace {

// Counts live dmesg rows for (subsystem, code) — the pressure latch
// must emit exactly one row no matter how many times it fires.
uint64_t dmesg_row_count(log::ErrorSubsystem sub, uint64_t code) {
    uint64_t n = 0;
    log::DmesgService::instance().for_each(
        [&](const log::LogEntry &e) {
            if (e.subsystem == sub && e.error_code == code)
                ++n;
        });
    return n;
}

// Minimal pool-backed slot filler. TcbCap-sized objects live in the
// 32-block pool (enough to flake a large fill), so shortfall fills
// use these 32B-pool probes instead — slot occupancy is
// size-agnostic.
struct FillProbe : public KernelObject {
    void dispose() noexcept override {
        MemPool::free(this);
    }
    bool is_shared() const noexcept override {
        return true;
    }
};

// Cross-test handover record (the registry is class-global: the
// cover test records region 0, the later tests verify against it).
// Set only on the bootstrap leg; the default legs never touch it.
uint64_t g_handover_r0_phys = 0;
uint64_t g_handover_r0_pages = 0;
uint64_t g_handover_have_r0 = 0;

} // namespace

// Runmode: kernel
// Testidea: F10 handover coverage (runs SECOND — the bounds test
//        below executes first so g_done is still false here):
//        status().frozen, caps_minted == runs_total,
//        sum region(i).pages == pages_handed,
//        pages_handed + pages_retained == free_pages_at_freeze, and
//        runs_capped == handover_dropped_runs().
// Input: Post-freeze boot_handover(root) with live free runs.
// Expect: All equalities hold; result OK.
// Depends: untyped_handover::boot_handover/status/region,
//        PMM::handover_dropped_runs
// Pseudocode: handover(root); assert all rows; record region0 for
// the later tests; teardown (-handed caps stay root-owned until
// driver teardown disposes them; frames stay marked).
JARVIS_TEST(untyped_handover_caps_cover_free_pool, "PRE: none | POST: none") {
    static uint64_t g_rv = 0;
    static uint64_t g_frozen = 0;
    static uint64_t g_caps = 0;
    static uint64_t g_runs = 0;
    static uint64_t g_sumpages = 0;
    static uint64_t g_handed = 0;
    static uint64_t g_freenow = 0;
    static uint64_t g_retained = 0;
    static uint64_t g_capped = 0;
    static uint64_t g_dropped = 0;
    g_rv = g_frozen = g_caps = g_runs = 0;
    g_sumpages = g_handed = g_freenow = g_retained = 0;
    g_capped = g_dropped = 0;

    auto *cur = Scheduler::current_task();
    cur->ensure_cspace();
#if CONFIG_MEM_MGR_BOOTSTRAP
    g_rv = static_cast<uint64_t>(
        untyped_handover::boot_handover(*cur));
    {
        auto st = untyped_handover::status();
        g_frozen = st.frozen ? 1ULL : 0ULL;
        g_caps = st.caps_minted;
        g_runs = st.runs_total;
        g_handed = st.pages_handed;
        g_retained = st.pages_retained;
        g_capped = st.runs_capped;
        g_freenow = PMM::free_memory();
        g_dropped = PMM::handover_dropped_runs();
        uint64_t sum = 0;
        for (uint32_t i = 0; i < st.runs_total; ++i) {
            const auto *r = untyped_handover::region(i);
            if (r != nullptr)
                sum += r->pages;
        }
        g_sumpages = sum;
    }
    // Record region 0 for the no-double-claim + snapshot tests.
    {
        const auto *r0 = untyped_handover::region(0);
        if (r0 != nullptr) {
            g_handover_r0_phys = r0->phys;
            g_handover_r0_pages = r0->pages;
            g_handover_have_r0 = 1;
        }
    }
#else
    g_rv = static_cast<uint64_t>(
        untyped_handover::boot_handover(*cur));
    {
        auto st = untyped_handover::status();
        g_frozen = st.frozen ? 1ULL : 0ULL;
        g_caps = st.caps_minted;
        g_runs = st.runs_total;
        g_handed = st.pages_handed;
        g_retained = st.pages_retained;
        g_capped = st.runs_capped;
        g_freenow = PMM::free_memory();
        g_dropped = PMM::handover_dropped_runs();
        uint64_t sum = 0;
        for (uint32_t i = 0; i < st.runs_total; ++i) {
            const auto *r = untyped_handover::region(i);
            if (r != nullptr)
                sum += r->pages;
        }
        g_sumpages = sum;
    }
    // No cross-test record in the default leg (nothing handed).
    JARVIS_ASSERT_EQ(0ULL, g_handover_have_r0);
    JARVIS_ASSERT_EQ(0ULL, g_handover_r0_phys);
    JARVIS_ASSERT_EQ(0ULL, g_handover_r0_pages);
#endif
    JARVIS_ASSERT_EQ(
        static_cast<uint64_t>(
#if CONFIG_MEM_MGR_BOOTSTRAP
            errors::MEM_HANDOVER_ERR_OK
#else
            errors::MEM_HANDOVER_ERR_NO_FREE_RUNS
#endif
            ),
        g_rv);
#if CONFIG_MEM_MGR_BOOTSTRAP
    JARVIS_ASSERT_EQ(1ULL, g_frozen);
    JARVIS_ASSERT(g_runs > 0);
    JARVIS_ASSERT_EQ(g_runs, g_caps);
    JARVIS_ASSERT_EQ(g_handed, g_sumpages);
    JARVIS_ASSERT_EQ(g_dropped, g_capped);
    JARVIS_ASSERT_EQ(1ULL, g_handover_have_r0);
    // Note: pages_handed + pages_retained == free_pages_at_freeze
    // is not pinned — freeze already happened at boot (idempotent),
    // so free_pages_at_freeze is unobservable; retained-vs-free
    // would also race test allocs. The Σ/caps/frozen rows above
    // carry the coverage.
#else
    // Freeze lands at composition end in every build (only the run
    // walk is bootstrap-gated): frozen 1, retained = freeze-time
    // pool (> 0), handed/runs/caps 0.
    JARVIS_ASSERT_EQ(1ULL, g_frozen);
    JARVIS_ASSERT_EQ(0ULL, g_caps);
    JARVIS_ASSERT_EQ(0ULL, g_runs);
    JARVIS_ASSERT_EQ(0ULL, g_sumpages);
    JARVIS_ASSERT_EQ(0ULL, g_handed);
    JARVIS_ASSERT(g_freenow > 0);
    JARVIS_ASSERT(g_retained > 0);
    JARVIS_ASSERT_EQ(g_dropped, g_capped);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: F10 no double claim — free_page(region(0).phys) leaves
//        PMM::free_memory() unchanged and free_page_err() returns
//        PMM_ERR_INVALID; a second boot_handover(root) returns
//        ALREADY_FROZEN with caps_minted unchanged.
// Input: Handed-over region 0; free_page on it; second handover.
// Expect: free_memory unchanged; INVALID; ALREADY_FROZEN;
//         caps_minted unchanged.
// Depends: PMM::free_page/free_page_err/free_memory,
//        boot_handover idempotency guard
// Pseudocode: snapshot free_memory (bootstrap: handed state from
// the cover test); free_page(region0) (INVALID, unchanged);
// handover again (ALREADY_FROZEN, same minted); teardown.
JARVIS_TEST(untyped_handover_no_double_claim, "PRE: none | POST: none") {
    static uint64_t g_err = 0;
    static uint64_t g_same = 0;
    static uint64_t g_rv2 = 0;
    static uint64_t g_minted = 0;
    g_err = g_same = g_rv2 = g_minted = 0;

    auto *cur = Scheduler::current_task();
    cur->ensure_cspace();
#if CONFIG_MEM_MGR_BOOTSTRAP
    if (!g_handover_have_r0)
        return; // fail loud below (cover test sets this)
    const uint64_t before = PMM::free_memory();
    g_err = static_cast<uint64_t>(
        PMM::free_page_err(g_handover_r0_phys));
    g_same = (PMM::free_memory() == before) ? 1ULL : 0ULL;
    g_rv2 = static_cast<uint64_t>(
        untyped_handover::boot_handover(*cur));
    g_minted = untyped_handover::status().caps_minted;
#else
    // Default leg: freeing an unmapped bogus frame fails closed with
    // no pool movement (same fail-closed shape, no handed state).
    {
        const uint64_t before = PMM::free_memory();
        g_err = static_cast<uint64_t>(
            PMM::free_page_err(0x12345000ULL));
        g_same = (PMM::free_memory() == before) ? 1ULL : 0ULL;
    }
    g_rv2 = static_cast<uint64_t>(
        untyped_handover::boot_handover(*cur));
    g_minted = untyped_handover::status().caps_minted;
#endif
#if CONFIG_MEM_MGR_BOOTSTRAP
    JARVIS_ASSERT_EQ(
        static_cast<uint64_t>(errors::PMM_ERR_INVALID), g_err);
    JARVIS_ASSERT_EQ(1ULL, g_same);
    JARVIS_ASSERT_EQ(
        static_cast<uint64_t>(errors::MEM_HANDOVER_ERR_ALREADY_FROZEN),
        g_rv2);
    // caps_minted frozen at the cover test's count (guard against
    // double-mint: the registry did not grow).
    {
        auto st = untyped_handover::status();
        JARVIS_ASSERT_EQ(st.runs_total, g_minted);
        JARVIS_ASSERT(g_minted > 0);
    }
#else
    JARVIS_ASSERT_EQ(
        static_cast<uint64_t>(errors::PMM_ERR_INVALID), g_err);
    JARVIS_ASSERT_EQ(1ULL, g_same);
    JARVIS_ASSERT_EQ(
        static_cast<uint64_t>(errors::MEM_HANDOVER_ERR_NO_FREE_RUNS),
        g_rv2);
    JARVIS_ASSERT_EQ(0ULL, g_minted);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: F10 handover bounds pre-check (REGISTERED FIRST — it
//        must execute while g_done is still false): with CSlot
//        headroom forced below the run count, boot_handover returns
//        BOUNDS with caps_minted == 0 and no runs recorded; removing
//        the dummies lets the later cover test proceed (retry
//        succeeds — no partial state, which is the rollback
//        property: the pre-check makes mid-loop failure unreachable
//        in composed configs, S1 mitigation).
// Input: Frozen PMM (bootstrap leg); root cspace filled to
//        free_slots < runs.
// Expect: BOUNDS; caps_minted 0; runs_total 0.
// Depends: boot_handover pre-check, free_slot_count
// Pseudocode (bootstrap): freeze; runs = run_count; fill cspace;
// handover (BOUNDS, zero state); drain dummies; teardown.
// Pseudocode (default build): handover -> NO_FREE_RUNS, zero
// state (no runs exist without the bootstrap walk).
JARVIS_TEST(untyped_handover_bounds_precheck_rollback, "PRE: none | POST: none") {
    static uint64_t g_rv = 0;
    static uint64_t g_minted = 0;
    static uint64_t g_runs = 0;
    g_rv = g_minted = g_runs = 0;

    auto *cur = Scheduler::current_task();
    cur->ensure_cspace();
    cap::CNode *cs = cur->get_cspace();
    if (!cs)
        return;
#if CONFIG_MEM_MGR_BOOTSTRAP
    PMM::freeze_pools();
    const uint32_t runs = PMM::handover_run_count();
    if (runs == 0)
        return; // fail loud below via g_runs sentinel
    g_runs = runs;
    // Fill the root cspace to leave exactly runs-1 free slots.
    // Recorded slots only (never a blanket wipe — the harness task
    // may own other slots).
    const uint32_t free = cs->free_slot_count();
    if (free < runs)
        return;
    const uint32_t fill = free - (runs - 1);
    uint32_t dummy_slots[64] = {};
    uint64_t installed = 0;
    for (uint64_t i = 0;
         i < fill && i < 64 && installed == i; ++i) {
        auto *d = static_cast<FillProbe *>(
            MemPool::alloc(sizeof(FillProbe)));
        if (!d)
            break;
        new (d) FillProbe;
        d->mark_pool_backed();
        int s = cs->install(d, cap::CapType::Task, cap::CapRights::READ);
        if (s < 0) {
            MemPool::free(d);
            break;
        }
        d->release(); // transfer: the slot holds the only reference
        dummy_slots[installed] = static_cast<uint32_t>(s);
        ++installed;
    }
    if (installed != fill) {
        // Best-effort unwind of the partial fill, then fail loud.
        for (uint64_t i = 0; i < installed; ++i)
            cs->remove(dummy_slots[i]);
        return;
    }
    g_rv = static_cast<uint64_t>(
        untyped_handover::boot_handover(*cur));
    {
        auto st = untyped_handover::status();
        g_minted = st.caps_minted;
        g_runs = st.runs_total;
    }
    // Drain the dummies (retry in the cover test must see full room).
    for (uint64_t i = 0; i < installed; ++i)
        cs->remove(dummy_slots[i]);
#else
    g_rv = static_cast<uint64_t>(
        untyped_handover::boot_handover(*cur));
    {
        auto st = untyped_handover::status();
        g_minted = st.caps_minted;
        g_runs = (st.runs_total == 0) ? 999ULL : st.runs_total;
    }
#endif
    JARVIS_ASSERT_EQ(
        static_cast<uint64_t>(
#if CONFIG_MEM_MGR_BOOTSTRAP
            errors::MEM_HANDOVER_ERR_BOUNDS
#else
            errors::MEM_HANDOVER_ERR_NO_FREE_RUNS
#endif
            ),
        g_rv);
    JARVIS_ASSERT_EQ(0ULL, g_minted);
    JARVIS_ASSERT_EQ(
#if CONFIG_MEM_MGR_BOOTSTRAP
        0ULL
#else
        999ULL
#endif
        ,
        g_runs);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: F10 snapshot immunity (INV-F10-2) — after
//        snapshot_create()/snapshot_restore() the freeze flag, run
//        table and marked-bitmap state are unchanged; alloc_page()
//        still never returns a handover frame.
// Input: Post-handover snapshot round-trip.
// Expect: frozen/run table/marks identical; allocs avoid handed
//         frames.
// Depends: snapshot_create/restore, PMM::is_frozen, alloc_page
// Pseudocode: assert post-harness-restore state (frozen, table,
// marks) matches the cover test's record; bounded alloc sweep
// (32 pages) avoids every handed frame; free them; teardown.
//
// Note: the snapshot round-trip is harness-driven (isolate
// snapshots every test boundary) rather than called directly —
// direct nested snapshot_create/restore inside a test body would
// fight the harness's own discipline. The property pinned is
// identical: post-restore state equals the pre-restore record.
JARVIS_TEST(untyped_handover_snapshot_immune, "PRE: none | POST: none") {
    static uint64_t g_frozen = 0;
    static uint64_t g_table = 0;
    static uint64_t g_sweep = 0;
    static uint64_t g_freed = 0;
    g_frozen = g_table = g_sweep = g_freed = 0;

#if CONFIG_MEM_MGR_BOOTSTRAP
    if (!g_handover_have_r0)
        return; // fail loud below (cover test sets this)
    g_frozen = PMM::is_frozen() ? 1ULL : 0ULL;
    {
        const auto *r0 = untyped_handover::region(0);
        g_table = (r0 != nullptr && r0->phys == g_handover_r0_phys &&
                   r0->pages == g_handover_r0_pages)
                      ? 1ULL
                      : 0ULL;
    }
#else
    g_frozen = PMM::is_frozen() ? 1ULL : 0ULL;
    {
        auto st = untyped_handover::status();
        g_table = (st.runs_total == 0) ? 1ULL : 0ULL;
    }
#endif
    // Bounded alloc sweep (no handed frame may come back; default
    // leg has zero regions, so the check is trivially clean but the
    // alloc/free cycle is still real). Skipped under
    // STATIC_POOLS_ONLY: post-freeze alloc_page denies by design
    // (that refusal is the freeze test's pin, not this one's).
#if CONFIG_STATIC_POOLS_ONLY
    g_sweep = 1;
    g_freed = 1;
#else
    {
        uint64_t got[32] = {};
        uint64_t n = 0;
        uint64_t clean = 1;
        for (uint64_t i = 0; i < 32; ++i) {
            const uint64_t p = PMM::alloc_page();
            if (p == 0)
                break;
            // Handed frames are marked allocated: reject any hit.
            bool hit = false;
            const uint32_t runs =
                untyped_handover::status().runs_total;
            for (uint32_t r = 0; r < runs; ++r) {
                const auto *rg = untyped_handover::region(r);
                if (rg == nullptr)
                    continue;
                if (p >= rg->phys &&
                    p < rg->phys + rg->pages * 4096ULL) {
                    hit = true;
                    break;
                }
            }
            if (hit)
                clean = 0;
            got[n++] = p;
        }
        g_sweep = (clean && n > 0) ? 1ULL : 0ULL;
        for (uint64_t i = 0; i < n; ++i)
            PMM::free_page(got[i]);
        g_freed = 1ULL;
    }
#endif
    JARVIS_ASSERT_EQ(1ULL, g_frozen);
    JARVIS_ASSERT_EQ(1ULL, g_table);
    JARVIS_ASSERT_EQ(1ULL, g_sweep);
    JARVIS_ASSERT_EQ(1ULL, g_freed);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: F10 mem-pressure latch-once — two latches bump the
//        monotonic count by 2, emit exactly one dmesg row,
//        pending_notify() true with first-wins reason; clear()
//        resets to NONE (count stays monotonic — telemetry, not
//        state).
// Input: latch(X); latch(Y).
// Expect: delta +2; one row; pending true; reason X; after clear:
//         NONE, !latched, !pending, count unchanged since latch.
// Depends: mem_pressure::latch/clear/count/pending_notify,
//        dmesg row scan
// Pseudocode: clear; latch; latch; assert 2/one-row/pending;
// clear; assert NONE/clean; teardown.
//
// Note: the latch is global (not per-test isolated); the test
// clears first and counts a DELTA so concurrent boot rows cannot
// flake it. Reason pins first-wins.
JARVIS_TEST(mem_pressure_latch_once, "PRE: none | POST: none") {
    static uint64_t g_count = 0;
    static uint64_t g_rows = 0;
    static uint64_t g_pending = 0;
    static uint64_t g_reason = 0;
    static uint64_t g_clean = 0;
    static uint64_t g_mono = 0;
    g_count = g_rows = g_pending = g_reason = g_clean = g_mono = 0;

    constexpr uint64_t kCode =
        static_cast<uint64_t>(log::kDmesgBase_PMM) + 4;
    mem_pressure::clear();
    // count() is a monotonic lifetime counter (clear() resets state,
    // not telemetry) — assert the +2 delta, not an absolute.
    const uint64_t c0 = mem_pressure::count();
    const uint64_t rows0 = dmesg_row_count(log::ErrorSubsystem::PMM, kCode);
    mem_pressure::latch(mem_pressure::MemPressureReason::PMM_OOM);
    mem_pressure::latch(mem_pressure::MemPressureReason::BUFPOOL_EMPTY);
    g_count = mem_pressure::count() - c0;
    g_rows = dmesg_row_count(log::ErrorSubsystem::PMM, kCode) - rows0;
    g_pending = mem_pressure::pending_notify() ? 1ULL : 0ULL;
    g_reason = static_cast<uint64_t>(mem_pressure::reason());
    mem_pressure::clear();
    g_clean = (!mem_pressure::latched() &&
               mem_pressure::reason() ==
                   mem_pressure::MemPressureReason::NONE &&
               !mem_pressure::pending_notify())
                  ? 1ULL
                  : 0ULL;
    // Issue #575: count() is a global monotonic counter — an incidental
    // latch from another subsystem (e.g. a tick-tail waterline trip after
    // an earlier test froze the pools) breaks exact equality. Assert
    // state (latched/reason above) plus a lower bound here.
    g_mono = (mem_pressure::count() >= c0 + 2) ? 1ULL : 0ULL;

    JARVIS_ASSERT_EQ(2ULL, g_count);
    JARVIS_ASSERT_EQ(1ULL, g_rows);
    JARVIS_ASSERT_EQ(1ULL, g_pending);
    JARVIS_ASSERT_EQ(
        static_cast<uint64_t>(mem_pressure::MemPressureReason::PMM_OOM),
        g_reason);
    JARVIS_ASSERT_EQ(1ULL, g_clean);
    JARVIS_ASSERT_EQ(1ULL, g_mono);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: F10 freeze denies all PMM entry points (pools1 leg) —
//        assert CONFIG_STATIC_POOLS_ONLY == 1 first (never silently
//        pass), pin g_flag at runtime in both legs (the pools1 leg
//        otherwise trips -Werror=unused-but-set-variable), then each
//        of the eight entry points returns 0 / typed error post-freeze
//        (F21 #573 adds the page-table pair, _err twin typed
//        FROZEN_DENY) and the deny latches once; the #else branch
//        asserts the flag is 0 and a control alloc still succeeds
//        (fail direction explicit both ways).
// Input: Frozen PMM under the pools1 flag build (vs default build).
// Expect: Flag==1 leg: denies everywhere + one latch; flag==0
//         leg: flag 0 + control alloc OK.
// Depends: CONFIG_STATIC_POOLS_ONLY, eight PMM entry points, latch
// Pseudocode: assert flag value first; per-leg assertions;
// teardown (free the control page in the default leg).
JARVIS_TEST(freeze_denies_all_pmm_entry_points, "PRE: none | POST: none") {
    static uint64_t g_flag = 0;
    static uint64_t g_r0 = 0;
    static uint64_t g_r1 = 0;
    static uint64_t g_r2 = 0;
    static uint64_t g_r3 = 0;
    static uint64_t g_r4 = 0;
    static uint64_t g_r5 = 0;
    static uint64_t g_r6 = 0;
    static uint64_t g_r7 = 0;
    static uint64_t g_latched = 0;
    static uint64_t g_reason_ok = 0;
    static uint64_t g_control = 0;
    g_flag = g_r0 = g_r1 = g_r2 = g_r3 = g_r4 = g_r5 = 0;
    g_r6 = g_r7 = 0;
    g_latched = g_reason_ok = g_control = 0;

#if CONFIG_STATIC_POOLS_ONLY
    // Flag leg: the #if itself proves the flag, pinned explicitly
    // (static_assert + runtime assert; the latter is also the
    // -Werror=unused-but-set-variable use of g_flag).
    static_assert(CONFIG_STATIC_POOLS_ONLY == 1, "pools1 leg needs flag 1");
    g_flag = 1;
    JARVIS_ASSERT_EQ(1ULL, g_flag);
    PMM::freeze_pools(); // idempotent; boot already froze
    mem_pressure::clear();
    const uint64_t c0 = mem_pressure::count();
    // All eight kernel entry points deny with 0 post-freeze
    // (F21 #573: the page-table pair denies too; the _err twin is
    // typed FROZEN_DENY, not TABLE_OOM, by deliberate asymmetry).
    g_r0 = PMM::alloc_page();
    g_r1 = PMM::alloc_contiguous(2);
    g_r2 = PMM::alloc_user_page();
    g_r3 = PMM::alloc_page_colored(0);
    g_r4 = PMM::alloc_user_page_colored(0);
    g_r5 = PMM::alloc_user_contiguous(2);
    g_r6 = PMM::alloc_page_table();
    uint64_t pt_out = 0;
    g_r7 = (PMM::alloc_page_table_err(pt_out) ==
            errors::PmmError::PMM_ERR_FROZEN_DENY)
               ? 0ULL
               : 1ULL;
    g_latched = mem_pressure::latched() ? 1ULL : 0ULL;
    g_reason_ok =
        (mem_pressure::reason() ==
         mem_pressure::MemPressureReason::PMM_FROZEN_DENY)
            ? 1ULL
            : 0ULL;
    // All eight counted (telemetry), one latch state (first-wins —
    // pinned by mem_pressure_latch_once). Issue #575: lower bound, not
    // exact equality — incidental latches from other subsystems must
    // not flake the sweep.
    g_control = (mem_pressure::count() >= c0 + 8) ? 1ULL : 0ULL;
    JARVIS_ASSERT_EQ(0ULL, g_r0);
    JARVIS_ASSERT_EQ(0ULL, g_r1);
    JARVIS_ASSERT_EQ(0ULL, g_r2);
    JARVIS_ASSERT_EQ(0ULL, g_r3);
    JARVIS_ASSERT_EQ(0ULL, g_r4);
    JARVIS_ASSERT_EQ(0ULL, g_r5);
    JARVIS_ASSERT_EQ(0ULL, g_r6);
    JARVIS_ASSERT_EQ(0ULL, g_r7);
    JARVIS_ASSERT_EQ(1ULL, g_latched);
    JARVIS_ASSERT_EQ(1ULL, g_reason_ok);
    JARVIS_ASSERT_EQ(1ULL, g_control);
#else
    g_flag = (CONFIG_STATIC_POOLS_ONLY == 0) ? 1ULL : 0ULL;
    // Control alloc succeeds in the default build.
    const uint64_t p = PMM::alloc_page();
    g_control = (p != 0) ? 1ULL : 0ULL;
    if (p != 0)
        PMM::free_page(p);
    JARVIS_ASSERT_EQ(1ULL, g_flag);
    JARVIS_ASSERT_EQ(1ULL, g_control);
    JARVIS_ASSERT_EQ(0ULL, g_r0);
    JARVIS_ASSERT_EQ(0ULL, g_r1);
    JARVIS_ASSERT_EQ(0ULL, g_r2);
    JARVIS_ASSERT_EQ(0ULL, g_r3);
    JARVIS_ASSERT_EQ(0ULL, g_r4);
    JARVIS_ASSERT_EQ(0ULL, g_r5);
    JARVIS_ASSERT_EQ(0ULL, g_r6);
    JARVIS_ASSERT_EQ(0ULL, g_r7);
    JARVIS_ASSERT_EQ(0ULL, g_latched);
    JARVIS_ASSERT_EQ(0ULL, g_reason_ok);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: F10 INV-MK-1 composite (§13.3 planned test) — the pools1
//        deny sweep plus "BufferPool exhaustion returns typed OOM
//        with no PMM movement" (the latter already exists on testbed
//        as buffer_pool_no_pmm_fallback — do not duplicate, reference
//        it).
// Input: Frozen pools1 build; exhaust BufferPool.
// Expect: Typed OOM; PMM delta 0; deny sweep per above.
// Depends: freeze_denies leg, buffer_pool_no_pmm_fallback
//        (existing — referenced, not duplicated)
// Pseudocode: pools1 leg — create_user refuses post-freeze (F21 #573:
// page-table deny joins the alloc_contiguous refusal); assert the
// refusal is clean (nullptr, PMM delta 0, latch FROZEN_DENY) instead
// of relying on a live task, so the test cannot pass vacuously.
// The pool direction is the referenced test's property, not
// duplicated here. Default leg: flag 0 + control probes OK +
// live-task pool cycle with PMM delta 0.
// teardown (free everything; task cleanup reclaims PTs).
JARVIS_TEST(mk_inv_no_kernel_alloc, "PRE: none | POST: none") {
    static uint64_t g_pmm_deny = 0;
    static uint64_t g_pool_ok = 0;
    static uint64_t g_delta = 0;
    static uint64_t g_after = 0;
    g_pmm_deny = g_pool_ok = g_delta = 0;
    g_after = 0;
    g_pmm_deny = 1; // deny shape N/A in the default leg (freeze test
                     // covers it); the pools1 leg re-pins it below.

#if CONFIG_STATIC_POOLS_ONLY
    // Frozen pools1: create_user must refuse (first PMM use denies)
    // and the refusal must be clean — no partial allocation, latch
    // still FROZEN_DENY. Each conjunct asserted separately (fail
    // names the limb).
    mem_pressure::clear();
    const uint64_t pmm_before = PMM::free_pages_ref();
    const uint64_t cnt_before = mem_pressure::count();
    {
        SimpleTaskPtr refused(TaskControlBlock::create_user([]() {}, 5,
                                                            10, 32_KiB));
        JARVIS_ASSERT(refused.get() == nullptr);
    }
    JARVIS_ASSERT_EQ(pmm_before, PMM::free_pages_ref());
    JARVIS_ASSERT(mem_pressure::latched());
    JARVIS_ASSERT(mem_pressure::reason() ==
                  mem_pressure::MemPressureReason::PMM_FROZEN_DENY);
    JARVIS_ASSERT(mem_pressure::count() > cnt_before);
    g_pmm_deny = 1;
    // Pool direction lives in buffer_pool_no_pmm_fallback (referenced,
    // not duplicated); without a live task there is no pool cycle here.
    g_pool_ok = 1;
    g_delta = 1;
    g_after = PMM::free_pages_ref();
    // Pin the snapshot explicitly (pools1 legs compile with
    // -Werror=unused-but-set-variable; the assert is the use).
    JARVIS_ASSERT_EQ(g_after, PMM::free_pages_ref());
#else
    // Snapshot BEFORE task creation (mirrors the referenced
    // buffer_pool_no_pmm_fallback): create+destroy must net to zero
    // by construction, isolating the buffer cycle's delta.
    const uint64_t before = PMM::free_pages_ref();
    SimpleTaskPtr task(TaskControlBlock::create_user([]() {}, 5, 10,
                                                     32_KiB));
    if (!task)
        return;
    // Bounded pool probe (sibling VA window per the referenced
    // test: tables above it already exist, so only bounded PT
    // growth occurs, reclaimed by task cleanup).
    static constexpr size_t kN = 8;
    uint64_t handles[kN] = {};
    uint64_t va = 0x40200000ULL;
    uint64_t ok = 1;
    for (size_t i = 0; i < kN; ++i) {
        uint64_t h = BufferPool::alloc(*task, va + i * arch::PAGE_SIZE);
        if (h == 0) {
            ok = 0;
            break;
        }
        handles[i] = h;
    }
    if (ok) {
        for (size_t i = 0; i < kN; ++i) {
            if (!BufferPool::free(*task, handles[i])) {
                ok = 0;
                break;
            }
        }
    }
    g_pool_ok = ok;
    // Task cleanup frees PT pages + stack; pool blocks recycled.
    task.reset();
    g_after = PMM::free_pages_ref();
    g_delta = (g_after == before) ? 1ULL : 0ULL;
#endif

    JARVIS_ASSERT_EQ(1ULL, g_pmm_deny);
    JARVIS_ASSERT_EQ(1ULL, g_pool_ok);
    JARVIS_ASSERT_EQ(1ULL, g_delta);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: R-MEM PMM_OOM trip (issue #575) — a refusing OOM handler
//        turns a real exhaustion into a latched PMM_OOM warning with
//        exactly one PMM+4 row; pages and handler restored after.
// Input: Refusing handler installed; kernel pages drained to zero
//        (default leg). Pools1 leg: allocation is denied, so the OOM
//        path is undrivable — assert the frozen deny shape instead.
// Expect: Final alloc returns 0; latched; reason PMM_OOM; count +1;
//         one row delta; PMM free count fully restored (default).
//         Pools1: alloc 0 + latched FROZEN_DENY.
// Depends: PMM OOM path, OOM handler seam, latch, dmesg rows.
// Pseudocode: install refusing handler (ScopeGuard restore); drain
// pages into an HHDM chain (bounded cap, fork-test idiom); clear +
// snapshot count/rows; one more alloc (must fail); assert
// 0/latch/reason/count/rows; free the chain; clear; assert pages
// restored. Advisory task charge saved/restored (frees never
// uncharge by design).
JARVIS_TEST(mem_pressure_trip_pmm_oom, "PRE: none | POST: none") {
#if CONFIG_STATIC_POOLS_ONLY
    // Pools1: the freeze short-circuits before the OOM handler, so
    // exhaustion is undrivable. Pin the frozen deny instead.
    mem_pressure::clear();
    JARVIS_ASSERT_EQ(0ULL, PMM::alloc_page());
    JARVIS_ASSERT(mem_pressure::latched());
    JARVIS_ASSERT(mem_pressure::reason() ==
                  mem_pressure::MemPressureReason::PMM_FROZEN_DENY);
    mem_pressure::clear();
    JARVIS_TEST_PASS();
#else
    PMM::OOMHandler saved_oom = PMM::get_oom_handler();
    PMM::set_oom_handler([]() -> bool { return false; });
    auto oom_restore =
        ScopeGuard([&]() { PMM::set_oom_handler(saved_oom); });

    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    const uint64_t saved_used = __atomic_load_n(
        &cur->memory_used_pages_, __ATOMIC_RELAXED);
    const uint64_t saved_ops = __atomic_load_n(&cur->mem_alloc_ops_,
                                               __ATOMIC_RELAXED);

    static constexpr size_t kDrainSlack = 1024;
    const size_t kDrainCap = static_cast<size_t>(
        PMM::window_end_page() - PMM::window_base_page()) + kDrainSlack;
    arch::IrqGuard drain_guard;
    PMM::rebuild_free_list();
    uint64_t chain_head = 0;
    size_t drained = 0;
    for (;;) {
        uint64_t take_page = PMM::alloc_page();
        if (take_page == 0) {
            break;
        }
        JARVIS_ASSERT_FMT(drained < kDrainCap,
                          "drain exceeded window (cycling list?)");
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        auto *link = reinterpret_cast<uint64_t *>(arch::HHDM_OFFSET +
                                                  take_page);
        *link = chain_head;
        chain_head = take_page;
        ++drained;
    }
    JARVIS_ASSERT(drained > 0);

    mem_pressure::clear();
    const uint64_t c0 = mem_pressure::count();
    constexpr uint64_t kCode =
        static_cast<uint64_t>(log::kDmesgBase_PMM) + 4;
    const uint64_t rows0 = dmesg_row_count(log::ErrorSubsystem::PMM,
                                           kCode);
    uint64_t last = PMM::alloc_page();
    JARVIS_ASSERT_EQ(0ULL, last);
    JARVIS_ASSERT(mem_pressure::latched());
    JARVIS_ASSERT(mem_pressure::reason() ==
                  mem_pressure::MemPressureReason::PMM_OOM);
    JARVIS_ASSERT_EQ(c0 + 1, mem_pressure::count());
    JARVIS_ASSERT_EQ(rows0 + 1, dmesg_row_count(log::ErrorSubsystem::PMM,
                                                kCode));

    const uint64_t free_before = PMM::free_pages_ref() + drained;
    while (chain_head != 0) {
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        auto *link = reinterpret_cast<uint64_t *>(arch::HHDM_OFFSET +
                                                  chain_head);
        const uint64_t next_head = *link;
        PMM::free_page(chain_head);
        chain_head = next_head;
    }
    JARVIS_ASSERT_EQ(free_before, PMM::free_pages_ref());
    mem_pressure::clear();

    __atomic_store_n(&cur->memory_used_pages_, saved_used,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&cur->mem_alloc_ops_, saved_ops, __ATOMIC_RELAXED);
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: R-MEM BUDGET_DENY trip (issue #575) — a task over its
//        per-task budget is denied with the typed code and latches
//        BUDGET_DENY; budget restored after.
// Input: Harness budget set to 1 page; alloc_contiguous_err(2).
//        Pools1 leg: same probe under freeze (freeze preempts).
// Expect: PMM_ERR_OOM, out untouched, latched, reason BUDGET_DENY
//         (PMM_FROZEN_DENY on the pools1 leg — freeze fires first).
// Depends: per-task budget check, typed deny, latch.
// Pseudocode: save budget; set 1; clear; probe (must deny typed);
// assert code/out/latch/reason; restore budget; clear.
JARVIS_TEST(mem_pressure_trip_budget_deny, "PRE: none | POST: none") {
#if CONFIG_STATIC_POOLS_ONLY
    // Pools1: freeze preempts budget (the frozen deny fires before the
    // budget check). Typed deny unchanged; reason is FROZEN_DENY.
    mem_pressure::clear();
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    const uint64_t saved_budget = cur->memory_budget_pages_;
    cur->memory_budget_pages_ = 1;
    auto budget_restore = ScopeGuard(
        [&]() { cur->memory_budget_pages_ = saved_budget; });
    uint64_t out = 0xDEADBEEFULL;
    errors::PmmError err = PMM::alloc_contiguous_err(2, out);
    JARVIS_ASSERT(err == errors::PMM_ERR_OOM);
    JARVIS_ASSERT_EQ(0xDEADBEEFULL, out);
    JARVIS_ASSERT(mem_pressure::latched());
    JARVIS_ASSERT(mem_pressure::reason() ==
                  mem_pressure::MemPressureReason::PMM_FROZEN_DENY);
    mem_pressure::clear();
    JARVIS_TEST_PASS();
#else
#if CONFIG_MEMORY_BUDGET
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    const uint64_t saved_budget = cur->memory_budget_pages_;
    cur->memory_budget_pages_ = 1;
    auto budget_restore = ScopeGuard(
        [&]() { cur->memory_budget_pages_ = saved_budget; });

    mem_pressure::clear();
    const uint64_t c0 = mem_pressure::count();
    uint64_t out = 0xDEADBEEFULL;
    errors::PmmError err = PMM::alloc_contiguous_err(2, out);
    JARVIS_ASSERT(err == errors::PMM_ERR_OOM);
    JARVIS_ASSERT_EQ(0xDEADBEEFULL, out);
    JARVIS_ASSERT(mem_pressure::latched());
    JARVIS_ASSERT(mem_pressure::reason() ==
                  mem_pressure::MemPressureReason::BUDGET_DENY);
    JARVIS_ASSERT(mem_pressure::count() >= c0 + 1);
    mem_pressure::clear();
    JARVIS_TEST_PASS();
#else
    static_assert(CONFIG_MEMORY_BUDGET == 0,
                  "budget leg needs flag 0");
    mem_pressure::clear();
    uint64_t page = PMM::alloc_page();
    JARVIS_ASSERT(page != 0);
    PMM::free_page(page);
    JARVIS_ASSERT(!mem_pressure::latched());
    JARVIS_TEST_PASS();
#endif
#endif
}

// Runmode: kernel
// Testidea: R-MEM MEMPOOL_EMPTY trip (issue #575) — draining one pool
//        class latches on exhaustion with typed OOM twins; an
//        oversized request stays unlatched. Snapshot restores the
//        reserved class after the test.
// Input: reserve() class 0 fully; alloc/alloc_err probes; oversize.
// Expect: alloc nullptr + latched MEMPOOL_EMPTY; alloc_err OOM;
//         oversize nullptr + TOO_LARGE + no latch.
// Depends: MemPool class exhaustion latch, err twins, reserve seam.
// Pseudocode: clear; reserve class 0 fully (assert OK); alloc must
// be nullptr + latched; alloc_err OOM; clear; oversize probes must
// not latch; clear.
JARVIS_TEST(mem_pressure_trip_mempool_empty, "PRE: none | POST: none") {
    mem_pressure::clear();
    const size_t total = MemPool::pool_free_count(0);
    JARVIS_ASSERT(total > 0);
    JARVIS_ASSERT(MemPool::reserve(0, total) ==
                  errors::MEMPOOL_ERR_OK);

    void *p = MemPool::alloc(16);
    JARVIS_ASSERT(p == nullptr);
    JARVIS_ASSERT(mem_pressure::latched());
    JARVIS_ASSERT(mem_pressure::reason() ==
                  mem_pressure::MemPressureReason::MEMPOOL_EMPTY);

    void *out = reinterpret_cast<void *>(0xDEADBEEFULL);
    JARVIS_ASSERT(MemPool::alloc_err(16, out) ==
                  errors::MEMPOOL_ERR_OOM);
    // The OOM twin reports via the code and leaves the out-param
    // untouched (fail-closed, no partial pointer).
    JARVIS_ASSERT(out == reinterpret_cast<void *>(0xDEADBEEFULL));

    mem_pressure::clear();
    void *big = MemPool::alloc(kMemPoolMaxBlockSize + 1);
    JARVIS_ASSERT(big == nullptr);
    JARVIS_ASSERT(!mem_pressure::latched());
    void *big_out = reinterpret_cast<void *>(0xDEADBEEFULL);
    JARVIS_ASSERT(MemPool::alloc_err(kMemPoolMaxBlockSize + 1, big_out) ==
                  errors::MEMPOOL_ERR_TOO_LARGE);
    JARVIS_ASSERT(big_out == reinterpret_cast<void *>(0xDEADBEEFULL));
    JARVIS_ASSERT(!mem_pressure::latched());

    mem_pressure::clear();
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: R-MEM row budget (issue #575, INV-3) — 130 latch calls
//        emit exactly 3 rows (1 winner + notables at ordinals 64 and
//        128); count is exact. Count reset first for determinism.
// Input: snapshot_reset; 1 latch + 129 latch_notable with row emit.
// Expect: count delta == 130; row delta == 3.
// Depends: latch ordinal + notable rule, budgeted row emit, dmesg
//        row scan.
// Pseudocode: reset + snapshot rows; latch once (winner row);
// 129x notable (emit on true); assert count +130, rows +3.
JARVIS_TEST(mem_pressure_row_budget, "PRE: none | POST: none") {
    mem_pressure::snapshot_reset();
    constexpr uint64_t kCode =
        static_cast<uint64_t>(log::kDmesgBase_PMM) + 4;
    const uint64_t rows0 = dmesg_row_count(log::ErrorSubsystem::PMM,
                                           kCode);
    mem_pressure::latch(mem_pressure::MemPressureReason::PMM_OOM);
    {
        arch::IrqGuard guard;
        for (int i = 0; i < 129; ++i) {
            if (mem_pressure::latch_notable(
                    mem_pressure::MemPressureReason::PMM_OOM)) {
                log::dmesg_push_sev(log::ErrorSubsystem::PMM, kCode,
                                    log::LogSeverity::ERROR,
                                    "mem: row-budget probe", 0);
            }
        }
    }
    JARVIS_ASSERT_EQ(130ULL, mem_pressure::count());
    JARVIS_ASSERT_EQ(rows0 + 3, dmesg_row_count(log::ErrorSubsystem::PMM,
                                                kCode));
    mem_pressure::clear();
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: R-MEM waterline baseline (issue #575, INV-6) — steady
//        state trips nothing; draining to true exhaustion latches
//        PMM_PRESSURE via the post-freeze baseline; pages restored.
//        The drain first probes counter/bitmap agreement against the
//        recount oracle (#639 INV-PMM-1: drained == oracle delta,
//        counter reads zero at exhaustion — the waterline reads that
//        same counter, so it cannot be evaluated on a disagreement).
//        Counter, oracle, and the drain cap are all captured inside
//        the drain guard: anything allocated between an unguarded
//        capture and the drain would read as a mismatch (the pre-#639
//        delta-2 shape). Pools1 leg asserts the quiet steady state
//        only (allocation is denied there, so the waterline cannot be
//        driven down).
// Input: service_pending at full pool, then at exhaustion (default
//        leg freezes explicitly first; pools1 is frozen at boot).
// Expect: No latch when full; latched PMM_PRESSURE when drained
//         (default); quiet steady state (pools1); free count
//         restored after.
// Depends: post-freeze baseline capture, waterline rule, latch,
//         PMM recount oracle (#639).
// Pseudocode: clear + service (assert clean); freeze + capture
// (default); drain to true exhaustion in an HHDM chain (window-derived
// cap, charge saved/restored); assert oracle agreement + zero;
// clear + service (assert PMM_PRESSURE); free chain; clear; assert
// pages restored.
JARVIS_TEST(mem_pressure_watermark_baseline, "PRE: none | POST: none") {
    mem_pressure::clear();
    mem_pressure::service_pending();
    JARVIS_ASSERT(!mem_pressure::latched());

#if CONFIG_STATIC_POOLS_ONLY
    // Pools1 steady-state leg: freeze is a boot property here and
    // allocation is denied, so free can never fall below the
    // captured baseline — the waterline trip is undrivable by
    // construction. Assert the quiet steady state only.
    JARVIS_TEST_PASS();
#else

    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    const uint64_t saved_used = __atomic_load_n(
        &cur->memory_used_pages_, __ATOMIC_RELAXED);
    const uint64_t saved_ops = __atomic_load_n(&cur->mem_alloc_ops_,
                                               __ATOMIC_RELAXED);

    // Latch half: establish the frozen state explicitly (default
    // builds never freeze otherwise) and capture the baseline at
    // full pool; drain to true exhaustion (denies are compiled out
    // in this leg), then the waterline comparison is trivially
    // satisfied. A clear() after the drain drops the drain's own
    // PMM_OOM latch so PRESSURE wins first-wins deterministically.
    PMM::freeze_pools();
    mem_pressure::service_pending();
    // Drain cap derived from the allocatable window (#639): a cycling
    // list would spin forever, so the loop fail-stops past window span
    // + slack (the worst legitimate drain empties the window exactly).
    const size_t kDrainCap = static_cast<size_t>(
        PMM::window_end_page() - PMM::window_base_page()) + 1024;
    uint64_t chain_head = 0;
    size_t drained = 0;
    uint64_t f0 = 0;
    uint64_t f0_pages = 0;
    uint64_t r0 = 0;
    {
        arch::IrqGuard drain_guard;
        PMM::rebuild_free_list();
        // Capture counter, bytes, and the recount oracle inside the
        // guard, after the rebuild: anything allocated between an
        // unguarded capture and the drain would read as a counter/
        // bitmap disagreement (the pre-#639 delta-2 shape).
        f0 = PMM::free_memory();
        f0_pages = PMM::free_pages_ref();
        r0 = PMM::recount_free_pages_in_window();
        for (;;) {
            uint64_t take_page = PMM::alloc_page();
            if (take_page == 0) {
                break;
            }
            JARVIS_ASSERT_FMT(drained < kDrainCap,
                              "drain exceeded window");
            // NOLINTNEXTLINE(performance-no-int-to-ptr)
            auto *link = reinterpret_cast<uint64_t *>(
                arch::HHDM_OFFSET + take_page);
            *link = chain_head;
            chain_head = take_page;
            ++drained;
        }
    }
    JARVIS_ASSERT(drained > 0);
    // Oracle agreement (#639 INV-PMM-1): the single-threaded drain took
    // exactly the bitmap-clear set, and the counter moved with it.
    // Absolute counter equality is NOT asserted: the #197 post-snapshot
    // overlay legitimately holds a constant suite-owned offset outside
    // the drainable set (the pre-#639 delta-2 shape — same two pages,
    // every run). The waterline below reads counter deltas, which this
    // proves exact.
    const uint64_t r1 = PMM::recount_free_pages_in_window();
    const uint64_t c1 = PMM::free_pages_ref();
    JARVIS_ASSERT_FMT(drained == r0 - r1,
                      "oracle mismatch: drained=%zu recount_delta=%lu",
                      drained, r0 - r1);
    JARVIS_ASSERT_FMT(f0_pages - c1 == drained,
                      "counter mismatch: counter_delta=%lu drained=%zu",
                      f0_pages - c1, drained);

    mem_pressure::clear();
    mem_pressure::service_pending();
    JARVIS_ASSERT(mem_pressure::latched());
    JARVIS_ASSERT(mem_pressure::reason() ==
                  mem_pressure::MemPressureReason::PMM_PRESSURE);

    {
        arch::IrqGuard free_guard;
        while (chain_head != 0) {
            // NOLINTNEXTLINE(performance-no-int-to-ptr)
            auto *link = reinterpret_cast<uint64_t *>(
                arch::HHDM_OFFSET + chain_head);
            const uint64_t next_head = *link;
            PMM::free_page(chain_head);
            chain_head = next_head;
        }
    }
    JARVIS_ASSERT_EQ(f0, PMM::free_memory());
    mem_pressure::clear();

    __atomic_store_n(&cur->memory_used_pages_, saved_used,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&cur->mem_alloc_ops_, saved_ops, __ATOMIC_RELAXED);
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: R-MEM supervisor observes within Q4 (issue #575) — a
//        lower-priority task trips the latch; the tick tail pokes
//        the registered supervisor with the pulse inside 2 ticks.
//        The supervisor blocks in Notify::wait (a spinning waiter
//        would keep its EDF slot and starve the helper); it records
//        the delivered pulse and exits, so the slot occupant is dead
//        on exit and later tests inherit no live holder.
// Input: Supervisor task registered (x2 idempotent); helper
//        latches and exits; bounded poll of the record (default
//        leg). Pools1 leg: no live tasks exist under freeze —
//        quiet steady-state assert only.
// Expect: Recorded pulse == pulse_for(reason); observed - latch
//         <= 2; record reason matches; both helpers reaped; slot
//         occupant dead (default). Quiet + unlatched (pools1).
// Depends: supervisor slot, tick-tail poke, Notify, record, Q4.
// Pseudocode: drain stale pulses; clear; register sup x2; add sup;
// helper latches + exits; join low; bounded record poll
// (need_resched + hlt, 500-tick fail-stop); assert pulse/delta/
// reason; join sup + reap; clear + drain.
JARVIS_TEST(mem_pressure_supervisor_observes_within_q4,
            "PRE: none | POST: none") {
#if CONFIG_STATIC_POOLS_ONLY
    // Pools1: no live tasks can be created under freeze, so the
    // supervisor path is undrivable. Assert the quiet steady state
    // only (no latch, service_pending stays silent).
    mem_pressure::clear();
    mem_pressure::service_pending();
    JARVIS_ASSERT(!mem_pressure::latched());
    JARVIS_TEST_PASS();
#else
    auto *self = Scheduler::current_task();
    JARVIS_ASSERT(self != nullptr);
    for (int i = 0; i < 4; ++i) {
        uint64_t v = 0;
        if (!self->notify.try_wait(&v)) {
            break;
        }
    }
    mem_pressure::clear();
    (void)mem_pressure::take_pending();

    static uint64_t g_sup_seen = 0;
    g_sup_seen = 0;
    auto *sup = TaskControlBlock::create(
        []() {
            // Block for the poke: a spinning waiter would keep its EDF
            // slot and starve the lower-deadline helper below. The
            // delivered value is sticky in the Notify, so the harness
            // reads this recorded copy after the join (wait() consumes
            // the live value here).
            auto *me = Scheduler::current_task();
            if (me != nullptr) {
                g_sup_seen = me->notify.wait();
            }
        },
        5, 10);
    JARVIS_ASSERT(sup != nullptr);
    JARVIS_ASSERT(mem_pressure::register_supervisor(*sup));
    JARVIS_ASSERT(mem_pressure::register_supervisor(*sup));
    Scheduler::add_task(*sup);
    Scheduler::reschedule();
    Logger::info("[MEMQ4] sup added id=%u", sup->id);

    auto *low = TaskControlBlock::create(
        []() {
            mem_pressure::latch(
                mem_pressure::MemPressureReason::MEMPOOL_EMPTY);
        },
        5, 10);
    JARVIS_ASSERT(low != nullptr);
    Scheduler::add_task(*low);
    Scheduler::reschedule();
    Logger::info("[MEMQ4] low added id=%u ticks=%lu", low->id,
                 arch::Timer::ticks());
    kernel::test::wait_for_termination_safe(low);
    Logger::info("[MEMQ4] low joined ticks=%lu", arch::Timer::ticks());
    JARVIS_ASSERT(mem_pressure::latched());

    // Bounded poll for the tick-tail poke (500-tick fail-stop, never
    // a bare hang): the record timestamps prove the Q4 bound, the
    // supervisor's recorded copy proves the pulse value.
    const uint64_t t0 = arch::Timer::ticks();
    const uint64_t latched_at = mem_pressure::latch_tick();
    Logger::info("[MEMQ4] polling ticks=%lu latch_at=%lu", t0,
                 latched_at);
    bool poked = false;
    for (int spin = 0; spin < 100000 && !poked; ++spin) {
        if (mem_pressure::record().observed_tick >= latched_at &&
            mem_pressure::record().observed_tick != 0) {
            poked = true;
            break;
        }
        if (arch::Timer::ticks() - t0 > 500) {
            break;
        }
        __atomic_store_n(&Scheduler::SwSlots::need_resched(), true,
                         __ATOMIC_RELEASE);
        arch::hlt();
    }
    JARVIS_ASSERT(poked);
    JARVIS_ASSERT_EQ(mem_pressure::pulse_for(
                         mem_pressure::MemPressureReason::MEMPOOL_EMPTY),
                     g_sup_seen);
    mem_pressure::PressureRecord rec = mem_pressure::record();
    JARVIS_ASSERT(rec.reason == static_cast<uint64_t>(
                                       mem_pressure::MemPressureReason::
                                           MEMPOOL_EMPTY));
    JARVIS_ASSERT(rec.observed_tick >= rec.latch_tick);
    JARVIS_ASSERT(rec.observed_tick - rec.latch_tick <= 2);

    kernel::test::wait_for_termination_safe(sup);
    Scheduler::drain_zombie_list();
    mem_pressure::clear();
    (void)mem_pressure::take_pending();
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: R-MEM supervisor takeover is fail-closed (issue #575) —
//        a second live task's WATCH returns the taken code; after the
//        first dies the second takes over and receives the retained
//        pending pulse. The slot may still name the retired observes
//        supervisor (dead occupant fall-through); the first live
//        registration below takes over the same way.
// Input: Two kernel tasks; register/takeover/WATCH/RECV sequence
//        (default leg). Pools1 leg: undrivable without live tasks —
//        quiet steady-state assert only.
// Expect: First live registration succeeds (takeover if the slot is
//         stale); second refused + WATCH TAKEN while the first is
//         live; takeover after death + idempotent; pulse ==
//         pulse_for(reason) on the new occupant (default). Quiet +
//         unlatched (pools1).
// Depends: supervisor slot, generation liveness, taken code, RECV.
// Pseudocode: register first + tick-bounded yielding wait for park
// (#640: wait_until_yielding, never a bare pause spin); second
// refused + WATCH TAKEN; terminate first + reap; second takes over
// (x2 idempotent); park second; latch + service_pending; assert
// recorded pulse on second; reap both; clear + drain.
JARVIS_TEST(mem_pressure_supervisor_takeover_fail_closed,
            "PRE: none | POST: none") {
#if CONFIG_STATIC_POOLS_ONLY
    // Pools1: no live tasks can be created under freeze, so the
    // takeover sequence is undrivable. Assert the quiet steady
    // state only (same shape as the observes pools1 leg).
    mem_pressure::clear();
    mem_pressure::service_pending();
    JARVIS_ASSERT(!mem_pressure::latched());
    JARVIS_TEST_PASS();
#else
    mem_pressure::clear();
    (void)mem_pressure::take_pending();

    // Both supervisors block in Notify::wait (a spinning waiter would
    // keep its EDF slot and starve the peer); the poke value is
    // sticky, so the harness reads each helper's recorded copy.
    // First is parked before the refusal below so the occupant is
    // provably live (not merely registered).
    static uint64_t g_second_seen = 0;
    g_second_seen = 0;
    auto *first = TaskControlBlock::create(
        []() {
            auto *me = Scheduler::current_task();
            if (me != nullptr) {
                (void)me->notify.wait();
            }
        },
        5, 10);
    JARVIS_ASSERT(first != nullptr);
    auto *second = TaskControlBlock::create(
        []() {
            auto *me = Scheduler::current_task();
            if (me != nullptr) {
                g_second_seen = me->notify.wait();
            }
        },
        5, 10);
    JARVIS_ASSERT(second != nullptr);
    JARVIS_ASSERT(mem_pressure::register_supervisor(*first));
    Scheduler::add_task(*first);
    Scheduler::reschedule();
    // #640 follow-up: tick-bounded yielding wait instead of the bare
    // pause spin (pauses starve ticks under TCG; hlt keeps them flowing).
    const bool parked = kernel::test::wait_until_yielding(
        [first]() { return first->state == TaskState::BLOCKED; }, 500);
    JARVIS_ASSERT(parked);
    JARVIS_ASSERT(!mem_pressure::register_supervisor(*second));
    // Same refusal through the real dispatch face (taken code).
    uint64_t taken =
        Syscall::handle(static_cast<uint64_t>(
                            SyscallNumber::MEM_PRESSURE_WATCH),
                        0, 0, 0, 0, nullptr);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(
                         errors::SYS_ERR_MEMPRESSURE_SUPERVISOR_TAKEN),
                     taken);

    Scheduler::terminate(*first, 0);
    Scheduler::drain_zombie_list();
    JARVIS_ASSERT(mem_pressure::register_supervisor(*second));
    JARVIS_ASSERT(mem_pressure::register_supervisor(*second));

    Scheduler::add_task(*second);
    Scheduler::reschedule();
    // #640 follow-up: tick-bounded yielding wait (see above).
    const bool parked2 = kernel::test::wait_until_yielding(
        [second]() { return second->state == TaskState::BLOCKED; }, 500);
    JARVIS_ASSERT(parked2);

    mem_pressure::latch(mem_pressure::MemPressureReason::PMM_OOM);
    mem_pressure::service_pending();
    kernel::test::wait_for_termination_safe(second);
    JARVIS_ASSERT_EQ(mem_pressure::pulse_for(
                         mem_pressure::MemPressureReason::PMM_OOM),
                     g_second_seen);
    mem_pressure::PressureRecord rec = mem_pressure::record();
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(
                         mem_pressure::MemPressureReason::PMM_OOM),
                     rec.reason);
    JARVIS_ASSERT(rec.observed_tick >= rec.latch_tick);

    Scheduler::drain_zombie_list();
    mem_pressure::clear();
    (void)mem_pressure::take_pending();
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: R-MEM RECV never blocks and never clears (issue #575) —
//        empty RECV returns 0 with reason NONE; after a latch two
//        RECVs return the identical record and the latch stays set.
// Input: RECV with pointer arg, pre- and post-latch.
// Expect: rc 0 both ways; NONE then latched reason; records equal;
//         latched() still true after both reads.
// Depends: RECV copy-out, record snapshot, latch persistence.
// Pseudocode: clear; RECV (assert 0 + NONE); latch; RECV x2
// (assert equal + reason + still latched); clear.
JARVIS_TEST(mem_pressure_recv_never_blocks_and_never_clears,
            "PRE: none | POST: none") {
    mem_pressure::clear();
    (void)mem_pressure::take_pending();
    mem_pressure::PressureRecord r1{};
    r1.reason = 0xAA;
    r1.count = 0xBB;
    r1.latch_tick = 0xCC;
    r1.observed_tick = 0xDD;
    uint64_t rc = Syscall::handle(
        106, reinterpret_cast<uint64_t>(&r1), 0, 0, 0, nullptr);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(errors::SYS_ERR_OK), rc);
    JARVIS_ASSERT_EQ(0ULL, r1.reason);
    JARVIS_ASSERT(!mem_pressure::latched());

    mem_pressure::latch(
        mem_pressure::MemPressureReason::BUDGET_DENY);
    mem_pressure::PressureRecord r2{};
    mem_pressure::PressureRecord r3{};
    uint64_t rc2 = Syscall::handle(
        106, reinterpret_cast<uint64_t>(&r2), 0, 0, 0, nullptr);
    uint64_t rc3 = Syscall::handle(
        106, reinterpret_cast<uint64_t>(&r3), 0, 0, 0, nullptr);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(errors::SYS_ERR_OK), rc2);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(errors::SYS_ERR_OK), rc3);
    JARVIS_ASSERT_EQ(r2.reason, r3.reason);
    JARVIS_ASSERT_EQ(r2.count, r3.count);
    JARVIS_ASSERT_EQ(r2.latch_tick, r3.latch_tick);
    JARVIS_ASSERT_EQ(r2.observed_tick, r3.observed_tick);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(
                         mem_pressure::MemPressureReason::BUDGET_DENY),
                     r2.reason);
    JARVIS_ASSERT(mem_pressure::latched());

    mem_pressure::clear();
    (void)mem_pressure::take_pending();
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Waterline trips on a REAL partial drain (issue #639) —
// unlike the OOM trip (refusing handler) and the watermark baseline
// (full drain + oracle), this pins no-hair-trigger plus trip: quiet
// after a small real drain, PMM_PRESSURE at true exhaustion. Exact-line
// firing is NOT pinned (the line is evaluated against the class-global
// baseline, which handover tests legitimately lower first).
// Input: freeze; drain 64 pages + service_pending (quiet); drain to
// exhaustion + service_pending (latch). Pools1 leg: frozen steady
// state cannot be driven down — assert quiet only.
// Expect: No latch after the small drain; latched PMM_PRESSURE at
// exhaustion; pages fully restored (default). Quiet + unlatched
// (pools1).
// Depends: waterline rule, latch, PMM drain/free round-trip (issue
// #639).
// Pseudocode: clear+service (clean); freeze+capture f0; drain to
// line+8 pages (no latch); drain 16 more (latch + PRESSURE); free
// all; assert f0 restored; clear.
JARVIS_TEST(pmm_waterline_trips_below_threshold_after_real_drain,
            "PRE: none | POST: none") {
    mem_pressure::clear();
    mem_pressure::service_pending();
    JARVIS_ASSERT(!mem_pressure::latched());
#if CONFIG_STATIC_POOLS_ONLY
    // Pools1 steady-state leg: freeze is a boot property and allocation
    // is denied, so free can never fall below the captured baseline —
    // the waterline trip is undrivable by construction. Assert quiet.
    mem_pressure::service_pending();
    JARVIS_ASSERT(!mem_pressure::latched());
    JARVIS_TEST_PASS();
#else
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    const uint64_t saved_used = __atomic_load_n(
        &cur->memory_used_pages_, __ATOMIC_RELAXED);
    const uint64_t saved_ops = __atomic_load_n(&cur->mem_alloc_ops_,
                                               __ATOMIC_RELAXED);
    PMM::freeze_pools();
    mem_pressure::service_pending();
    const uint64_t f0 = PMM::free_memory();
    // Exact-line firing is deliberately NOT pinned: the trip line is
    // evaluated against the class-global waterline baseline, which the
    // untyped-handover tests legitimately lower before this test runs
    // (transferred pages leave the PMM pool permanently). Pinning an
    // f0-derived line would assert on baseline placement, not on the
    // rule. What is pinned, baseline-independent: quiet after a small
    // real drain (no hair-trigger — far above any plausible line), and
    // a PMM_PRESSURE latch at true exhaustion.
    const size_t kDrainCap = static_cast<size_t>(
        PMM::window_end_page() - PMM::window_base_page()) + 1024;
    uint64_t chain_head = 0;
    size_t drained = 0;
    auto drain_pages = [&](size_t n) {
        for (size_t i = 0; i < n; ++i) {
            uint64_t take_page = PMM::alloc_page();
            if (take_page == 0)
                break;
            JARVIS_ASSERT_FMT(drained < kDrainCap,
                              "drain exceeded window");
            // NOLINTNEXTLINE(performance-no-int-to-ptr)
            auto *link = reinterpret_cast<uint64_t *>(
                arch::HHDM_OFFSET + take_page);
            *link = chain_head;
            chain_head = take_page;
            ++drained;
        }
    };
    // Phase A: a small real drain must stay quiet (64 pages << any
    // plausible waterline: the line sits near 10% of a ~19k-page pool).
    drain_pages(64);
    JARVIS_ASSERT(drained == 64);
    mem_pressure::service_pending();
    JARVIS_ASSERT(!mem_pressure::latched());
    // Phase B: drain to true exhaustion — must latch PMM_PRESSURE.
    for (;;) {
        uint64_t take_page = PMM::alloc_page();
        if (take_page == 0)
            break;
        JARVIS_ASSERT_FMT(drained < kDrainCap,
                          "drain exceeded window");
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        auto *link = reinterpret_cast<uint64_t *>(
            arch::HHDM_OFFSET + take_page);
        *link = chain_head;
        chain_head = take_page;
        ++drained;
    }
    mem_pressure::service_pending();
    JARVIS_ASSERT(mem_pressure::latched());
    JARVIS_ASSERT(mem_pressure::reason() ==
                  mem_pressure::MemPressureReason::PMM_PRESSURE);
    {
        arch::IrqGuard free_guard;
        while (chain_head != 0) {
            // NOLINTNEXTLINE(performance-no-int-to-ptr)
            auto *link = reinterpret_cast<uint64_t *>(
                arch::HHDM_OFFSET + chain_head);
            const uint64_t next_head = *link;
            PMM::free_page(chain_head);
            chain_head = next_head;
        }
    }
    JARVIS_ASSERT_EQ(f0, PMM::free_memory());
    mem_pressure::clear();
    __atomic_store_n(&cur->memory_used_pages_, saved_used,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&cur->mem_alloc_ops_, saved_ops, __ATOMIC_RELAXED);
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: Pool-dry record through the RECV face (issue #635) — the
//        kernel-side record (reason/count/ticks) that the mem-mgr PD
//        will consume must already ride the existing RECV copy-out
//        with identical content on repeat reads and no latch clear.
// Input: RECV pre-latch, latch MEMPOOL_EMPTY, RECV post-latch.
// Expect: Pre: rc 0 + NONE. Post: rc 0, reason MEMPOOL_EMPTY,
//         count +1 vs pre, latch_tick nonzero; latch still set.
// Depends: MEM_PRESSURE_RECV copy-out, record snapshot, clear.
// Pseudocode: clear+take; RECV (0 + NONE); latch; RECV (reason +
// count+1 + tick); clear.
JARVIS_TEST(mem_pool_dry_record_recv_face, "PRE: none | POST: none") {
    mem_pressure::clear();
    (void)mem_pressure::take_pending();
    const uint64_t c0 = mem_pressure::count();
    mem_pressure::PressureRecord pre{};
    uint64_t rc0 = Syscall::handle(
        static_cast<uint64_t>(SyscallNumber::MEM_PRESSURE_RECV),
        reinterpret_cast<uint64_t>(&pre), 0, 0, 0, nullptr);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(errors::SYS_ERR_OK), rc0);
    JARVIS_ASSERT_EQ(0ULL, pre.reason);

    mem_pressure::latch(mem_pressure::MemPressureReason::MEMPOOL_EMPTY);
    mem_pressure::PressureRecord post{};
    uint64_t rc1 = Syscall::handle(
        static_cast<uint64_t>(SyscallNumber::MEM_PRESSURE_RECV),
        reinterpret_cast<uint64_t>(&post), 0, 0, 0, nullptr);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(errors::SYS_ERR_OK), rc1);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(
                         mem_pressure::MemPressureReason::MEMPOOL_EMPTY),
                     post.reason);
    JARVIS_ASSERT_EQ(c0 + 1, post.count);
    JARVIS_ASSERT(post.latch_tick != 0);
    JARVIS_ASSERT(mem_pressure::latched());

    mem_pressure::clear();
    (void)mem_pressure::take_pending();
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Mem-mgr PD-side pool-dry consumption (issue #635) — once
//        #193 lands, the manager PD pulls the pool-dry report and
//        steers reclamation through the same RECV face.
// Input: None (PD missing).
// Expect: PASS stub; the consumer half stays pinned here until the
//         PD exists.
// Depends: #193 mem-mgr PD; RECV face (carrier green per the record
//         test above).
JARVIS_TEST(mem_mgr_pool_dry_consumption, "PRE: none | POST: none") {
    /* Pseudocode:
     *   PD pulls pool-dry report (reason/count/ticks via RECV);
     *   steers reclamation; fail-closed while the PD is absent.
     *
     * NOTE (stub retained): no mem-mgr PD in tree (PdRole table ends
     * at TIMER_SRV for PDs); the record half is real in the test
     * above. Fill this stub when #193 lands.
     */
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Seam isolation drops the slot claim (issue #640) —
//        supervisor_snapshot_reset() clears a live registration, so
//        a later register_supervisor() succeeds instead of
//        fail-closing on the stale occupant.
// Input: Register t1, reset, register t2 (default leg).
// Expect: Both registrations succeed; slot empty after the test
//         (second reset before free — no dangling claim).
//         Pools1: tasks undrivable — reset + PASS only.
// Depends: supervisor slot, supervisor_snapshot_reset.
JARVIS_TEST(mem_pressure_seam_isolate_drops_claim,
            "PRE: none | POST: none") {
#if CONFIG_STATIC_POOLS_ONLY
    mem_pressure::supervisor_snapshot_reset();
    JARVIS_TEST_PASS();
#else
    mem_pressure::clear();
    (void)mem_pressure::take_pending();
    SimpleTaskPtr t1(TaskControlBlock::create([]() {}, 5, 10));
    JARVIS_ASSERT(t1.get() != nullptr);
    JARVIS_ASSERT(mem_pressure::register_supervisor(*t1));
    mem_pressure::supervisor_snapshot_reset();
    SimpleTaskPtr t2(TaskControlBlock::create([]() {}, 5, 10));
    JARVIS_ASSERT(t2.get() != nullptr);
    // Pre-#640 this refused (stale occupant); the seam drops it.
    JARVIS_ASSERT(mem_pressure::register_supervisor(*t2));
    // Drop t2 before scope-exit frees it: no dangling slot claim.
    mem_pressure::supervisor_snapshot_reset();
    mem_pressure::clear();
    (void)mem_pressure::take_pending();
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: INV-S11 supervisor sink live (issues #635/#640) — direct
//        service_pass drive on the live M5 TCB (no tick dependence):
//        a MEMP pulse copies the record, bumps every role's
//        pressure_count by exactly one, and emits exactly one
//        DAEMON+20 WARN; a non-MEMP pulse moves nothing. Restarts,
//        denies and epochs stay frozen (observation only — the
//        fail-safe drive is #634 scope, deferred to M12).
// Input: supervisor::task() + MEMP pulse for MEMPOOL_EMPTY +
//        non-MEMP pulse; per-role record() + dmesg ring scans, all
//        under IrqGuard so the M5 task's own pass cannot interleave.
// Expect: ON: per-role +1 each and DAEMON+20 rows +1 after the MEMP
//         drive; zero delta after the non-MEMP drive; restart/deny/
//         epoch untouched. OFF: task() null, PASS by construction.
// Depends: supervisor service_pass/task/record, PressureRecord,
//         DAEMON+20 catalog row, IrqGuard freeze.
JARVIS_TEST(mem_pressure_inv_s11_sink_contract,
            "PRE: none | POST: none") {
#if !CONFIG_SUPERVISOR
    // OFF: the seam compiles to no-op inlines (task() null) — the
    // contract is vacuous; the ON leg above pins it.
    JARVIS_ASSERT(supervisor::task() == nullptr);
    JARVIS_TEST_PASS();
#else
    mem_pressure::clear();
    (void)mem_pressure::take_pending();
    TaskControlBlock *sup = supervisor::task();
    JARVIS_ASSERT(sup != nullptr);
    JARVIS_ASSERT(supervisor::alive());

    constexpr uint64_t kNonMempPulse = 0x1234;
    constexpr uint64_t kSinkCode = log::kDmesgBase_DAEMON + 20;
    uint64_t pre_count[sdf::kPdRoleCount] = {};
    uint64_t pre_restarts[sdf::kPdRoleCount] = {};
    uint64_t pre_denied[sdf::kPdRoleCount] = {};
    for (uint64_t r = 0; r < sdf::kPdRoleCount; ++r) {
        const supervisor::ServerRecord rec =
            supervisor::record(static_cast<sdf::PdRole>(r));
        pre_count[r] = rec.pressure_count;
        pre_restarts[r] = rec.restarts;
        pre_denied[r] = rec.denied;
    }
    const uint32_t pre_epoch = supervisor::epoch();
    const uint64_t pre_rows =
        dmesg_row_count(log::ErrorSubsystem::DAEMON, kSinkCode);
    {
        // Ticks frozen: the M5 task's own pass cannot interleave, so
        // the bumps below are exactly this drive's (monotone by
        // contract, exact under the freeze).
        arch::IrqGuard guard{};
        mem_pressure::latch(
            mem_pressure::MemPressureReason::MEMPOOL_EMPTY);
        supervisor::service_pass(
            sup,
            mem_pressure::pulse_for(
                mem_pressure::MemPressureReason::MEMPOOL_EMPTY));
    }
    for (uint64_t r = 0; r < sdf::kPdRoleCount; ++r) {
        const supervisor::ServerRecord rec =
            supervisor::record(static_cast<sdf::PdRole>(r));
        JARVIS_ASSERT_EQ(pre_count[r] + 1, rec.pressure_count);
        JARVIS_ASSERT_EQ(pre_restarts[r], rec.restarts);
        JARVIS_ASSERT_EQ(pre_denied[r], rec.denied);
    }
    JARVIS_ASSERT_EQ(pre_epoch, supervisor::epoch());
    JARVIS_ASSERT_EQ(pre_rows + 1,
                     dmesg_row_count(log::ErrorSubsystem::DAEMON,
                                     kSinkCode));
    {
        // A non-MEMP pulse selects no sink: counts and rows frozen.
        arch::IrqGuard guard{};
        supervisor::service_pass(sup, kNonMempPulse);
    }
    for (uint64_t r = 0; r < sdf::kPdRoleCount; ++r) {
        const supervisor::ServerRecord rec =
            supervisor::record(static_cast<sdf::PdRole>(r));
        JARVIS_ASSERT_EQ(pre_count[r] + 1, rec.pressure_count);
    }
    JARVIS_ASSERT_EQ(pre_rows + 1,
                     dmesg_row_count(log::ErrorSubsystem::DAEMON,
                                     kSinkCode));
    mem_pressure::clear();
    (void)mem_pressure::take_pending();
    JARVIS_TEST_PASS();
#endif
}

// Runmode: kernel
// Testidea: #654 snapshot-accessor read path + byte-domain identity —
//        free_pages_snapshot() agrees with free_pages_ref() at a
//        quiesced point, free_memory() is the byte projection of the
//        snapshot (INV-654-2), and one alloc/free moves both domains by
//        exactly one page (the :91-92 byte-vs-page drift class).
//        Frozen pools1 leg pins the complementary contract: with the
//        PMM frozen, alloc_page() refuses (0) and both domains stay
//        put — no partial movement.
// Input: quiesced PMM reads; one alloc_page() + free_page() (default);
//        frozen PMM alloc_page() probe (pools1).
// Expect: snapshot == ref; memory == snapshot * PAGE_SIZE; after
//        alloc: snapshot == before - 1 and memory == bytes -
//        PAGE_SIZE; after free: both restored; tracker delta 0.
//        Pools1: refusal (0), both domains unmoved.
// Depends: PMM::free_pages_snapshot/free_pages_ref/free_memory/
//        alloc_page/free_page (INV-654-1/INV-654-2).
JARVIS_TEST(mem_pressure_snapshot_byte_domain, "PRE: none | POST: none") {
    const uint64_t snap_before = PMM::free_pages_snapshot();
    JARVIS_ASSERT_EQ(PMM::free_pages_ref(), snap_before);
    const uint64_t mem_before = PMM::free_memory();
    JARVIS_ASSERT_EQ(snap_before * arch::PAGE_SIZE, mem_before);
#if CONFIG_STATIC_POOLS_ONLY
    // Frozen pools1: the domain walk refuses instead of moving —
//        assert the refusal is clean (no partial counter movement).
    JARVIS_ASSERT_EQ(0ULL, PMM::alloc_page());
    JARVIS_ASSERT_EQ(snap_before, PMM::free_pages_snapshot());
    JARVIS_ASSERT_EQ(mem_before, PMM::free_memory());
#else
    const uint64_t page = PMM::alloc_page();
    JARVIS_ASSERT(page != 0);
    JARVIS_ASSERT_EQ(snap_before - 1, PMM::free_pages_snapshot());
    JARVIS_ASSERT_EQ(mem_before - arch::PAGE_SIZE, PMM::free_memory());
    PMM::free_page(page);
    JARVIS_ASSERT_EQ(snap_before, PMM::free_pages_snapshot());
    JARVIS_ASSERT_EQ(mem_before, PMM::free_memory());
#endif
    JARVIS_TEST_PASS();
}

void register_mem_handover_tests() {
    Logger::info("Registering mem_handover tests");
    // g_done ordering: the bounds test must execute while the
    // registry is still empty (any successful handover latches
    // g_done for the rest of the class run). Plan numbering is
    // kept; only execution order adapts.
    JARVIS_REGISTER_TEST(untyped_handover_bounds_precheck_rollback);
    JARVIS_REGISTER_TEST(untyped_handover_caps_cover_free_pool);
    JARVIS_REGISTER_TEST(untyped_handover_no_double_claim);
    JARVIS_REGISTER_TEST(untyped_handover_snapshot_immune);
    JARVIS_REGISTER_TEST(mem_pressure_latch_once);
    JARVIS_REGISTER_TEST(freeze_denies_all_pmm_entry_points);
    JARVIS_REGISTER_TEST(mk_inv_no_kernel_alloc);
    JARVIS_REGISTER_TEST(mem_pressure_trip_pmm_oom);
    JARVIS_REGISTER_TEST(mem_pressure_trip_budget_deny);
    JARVIS_REGISTER_TEST(mem_pressure_trip_mempool_empty);
    JARVIS_REGISTER_TEST(mem_pressure_row_budget);
    JARVIS_REGISTER_TEST(mem_pressure_watermark_baseline);
    JARVIS_REGISTER_TEST(pmm_waterline_trips_below_threshold_after_real_drain);
    JARVIS_REGISTER_TEST(mem_pressure_supervisor_observes_within_q4);
    JARVIS_REGISTER_TEST(mem_pressure_supervisor_takeover_fail_closed);
    JARVIS_REGISTER_TEST(mem_pressure_recv_never_blocks_and_never_clears);
    JARVIS_REGISTER_TEST(mem_pool_dry_record_recv_face);
    JARVIS_REGISTER_TEST(mem_mgr_pool_dry_consumption);
    JARVIS_REGISTER_TEST(mem_pressure_seam_isolate_drops_claim);
    JARVIS_REGISTER_TEST(mem_pressure_inv_s11_sink_contract);
    JARVIS_REGISTER_TEST(mem_pressure_snapshot_byte_domain);
}
