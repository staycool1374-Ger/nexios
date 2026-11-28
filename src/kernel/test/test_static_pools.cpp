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

#include <test.hpp>
#include <logger.hpp>
#include <scope_guard.hpp>
#include <kernel/memory/pmm.hpp>
#include <kernel/memory/mempool.hpp>

using namespace kernel;

#if CONFIG_STATIC_POOLS_ONLY
JARVIS_TEST(static_pools_pmm_disabled_after_init, "PRE: none | POST: none") {
    PMM::mark_init_done();
    uint64_t page = PMM::alloc_page();
    JARVIS_ASSERT_EQ(0ULL, page);
    JARVIS_TEST_PASS();
}

JARVIS_TEST(static_pools_contiguous_disabled_after_init,
            "PRE: none | POST: none") {
    PMM::mark_init_done();
    uint64_t pages = PMM::alloc_contiguous(4);
    JARVIS_ASSERT_EQ(0ULL, pages);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: F21 page-table deny (issue #573) — post-freeze the table
//        pool refuses with a typed code, and the success path still
//        works when the flag is off (both directions explicit).
// Input: pools1 leg: mark_init_done + both page-table entry points;
//        default leg: flag 0 + control alloc_page_table + free.
// Expect: Pools1: 0 + FROZEN_DENY; default: flag 0 + page != 0.
// Depends: CONFIG_STATIC_POOLS_ONLY, page-table pool, PMM_ERR codes.
// Pseudocode: per-leg probes; default leg frees the control page.
JARVIS_TEST(static_pools_page_table_disabled_after_init,
            "PRE: none | POST: none") {
    PMM::mark_init_done();
    uint64_t page = PMM::alloc_page_table();
    JARVIS_ASSERT_EQ(0ULL, page);
    uint64_t pt_out = 0;
    JARVIS_ASSERT(PMM::alloc_page_table_err(pt_out) ==
                  errors::PmmError::PMM_ERR_FROZEN_DENY);
    JARVIS_TEST_PASS();
}
#else
JARVIS_TEST(static_pools_page_table_disabled_after_init,
            "PRE: none | POST: none") {
    // Default leg: flag is 0 and a control table-page still allocates;
    // freed immediately (fail direction explicit both ways).
    static_assert(CONFIG_STATIC_POOLS_ONLY == 0,
                  "default leg needs flag 0");
    uint64_t page = PMM::alloc_page_table();
    JARVIS_ASSERT(page != 0);
    PMM::free_page(page);
    JARVIS_TEST_PASS();
}
#endif

JARVIS_TEST(static_pools_mempool_reserve_success, "PRE: none | POST: none") {
    size_t before = MemPool::pool_free_count(0);
    errors::MemPoolError err = MemPool::reserve(0, 1);
    JARVIS_ASSERT(err == errors::MemPoolError::MEMPOOL_ERR_OK);
    size_t after = MemPool::pool_free_count(0);
    JARVIS_ASSERT(after == before - 1);
    JARVIS_TEST_PASS();
}

JARVIS_TEST(static_pools_mempool_reserve_exhaustion,
            "PRE: none | POST: none") {
    size_t total = MemPool::pool_free_count(0);
    errors::MemPoolError err = MemPool::reserve(0, total + 1);
    JARVIS_ASSERT(err == errors::MemPoolError::MEMPOOL_ERR_OOM);
    JARVIS_TEST_PASS();
}

JARVIS_TEST(static_pools_mempool_reserve_then_alloc,
            "PRE: none | POST: none") {
    errors::MemPoolError err = MemPool::reserve(1, 1);
    JARVIS_ASSERT(err == errors::MemPoolError::MEMPOOL_ERR_OK);
    void *p = MemPool::alloc(32);
    JARVIS_ASSERT(p != nullptr);
    if (p)
        MemPool::free(p);
    JARVIS_TEST_PASS();
}

JARVIS_TEST(static_pools_mempool_reserve_all_then_alloc_fails,
            "PRE: none | POST: none") {
    size_t total = MemPool::pool_free_count(2);
    errors::MemPoolError err = MemPool::reserve(2, total);
    JARVIS_ASSERT(err == errors::MemPoolError::MEMPOOL_ERR_OK);
    void *p = MemPool::alloc(64);
    JARVIS_ASSERT(p == nullptr);
    JARVIS_TEST_PASS();
}

void register_static_pools_tests() {
    Logger::info("Registering static pools tests");
#if CONFIG_STATIC_POOLS_ONLY
    JARVIS_REGISTER_TEST(static_pools_pmm_disabled_after_init);
    JARVIS_REGISTER_TEST(static_pools_contiguous_disabled_after_init);
    JARVIS_REGISTER_TEST(static_pools_page_table_disabled_after_init);
#else
    JARVIS_REGISTER_TEST(static_pools_page_table_disabled_after_init);
#endif
    JARVIS_REGISTER_TEST(static_pools_mempool_reserve_success);
    JARVIS_REGISTER_TEST(static_pools_mempool_reserve_exhaustion);
    JARVIS_REGISTER_TEST(static_pools_mempool_reserve_then_alloc);
    JARVIS_REGISTER_TEST(static_pools_mempool_reserve_all_then_alloc_fails);
}
