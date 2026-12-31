/*
 * NexIOS RTOS — Development Roadmap / Kernel Core
 * Copyright (C) 2026 Arnold Hasshold
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General
 * Public License as published by the Free Software Foundation, either
 * version 3 of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

/// @file test_mm_usermgr.cpp
/// @brief #49 WP2 Stage A mem-mgr acceptance tests (issue #803): the
///        `mm_usermgr` class. Default builds ship CONFIG_MEM_MGR_SRV=0 —
///        there `mm_usermgr_default_off_identity` carries the real
///        assertions (no row, no PID, handover sink) and every ON-only
///        leg compiles to a clean skip. The ON builddir
///        (-DCONFIG_MEM_MGR_SRV=1 -DCONFIG_MEM_MGR_BOOTSTRAP=1) exercises
///        the real userspace mem-mgr PD dispatch through
///        sdf::mem_mgr_srv::call.
///
/// Leg order is registration order: partition_isolation allocates before
/// alloc_no_pmm_delta (the PD grant table is global, 64 entries), and
/// the inventory leg only reads the boot-published map page — calling
/// handover_to_mem_mgr() again would republish a broken map
/// (ALREADY_TRANSFERRED), so it is never re-driven here.

#include <test.hpp>
#include <logger.hpp>
#include <kernel/nexios_config.h>
#include <kernel/ipc/driver_client.hpp>
#include <kernel/ipc/pd_registry.hpp>
#include <kernel/memory/address.hpp>
#include <kernel/memory/pmm.hpp>
#include <kernel/memory/untyped_handover.hpp>
#include <kernel/task/boot_sdf.hpp>
#include <kernel/arch/hal/timer.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/test/test_isolate.hpp>

using namespace kernel;

namespace {

static_assert(sizeof(sdf::MemRpc) == 48, "MemRpc wire must be 48 B");
static_assert(sizeof(sdf::MemMapEntry) == 32, "MemMapEntry must be 32 B");
static_assert(sizeof(driver_client::DriverCapDesc) == 56,
              "DriverCapDesc must be 56 B");

#if CONFIG_MEM_MGR_SRV
/// @brief Collect the row's client PIDs (MEM_CLIENT_CNODE phys cells).
/// @return Count written (0 in the OFF build).
uint64_t mem_mgr_client_pids(uint32_t *out, uint64_t capacity) {
    sdf::CapSpec specs[20] = {};
    const uint64_t count =
        sdf::sdf_row(sdf::PdRole::MEM_MGR, specs, 20);
    const uint64_t n = count < 20 ? count : 20;
    uint64_t found = 0;
    for (uint64_t i = 3; i < n && found < capacity; ++i) {
        if (specs[i].tag == sdf::CapTag::MEM_CLIENT_CNODE &&
            specs[i].addr != 0) {
            out[found++] = static_cast<uint32_t>(specs[i].addr);
        }
    }
    return found;
}

/// @brief One typed mem-mgr RPC; false carries the transport error only.
bool mem_call(sdf::MemRpcOp op, uint32_t owner, uint16_t pages,
              uint64_t handle, sdf::MemRpc &rep) {
    sdf::MemRpc req{};
    req.op = static_cast<uint8_t>(op);
    req.epoch = sdf::mem_mgr_srv::epoch();
    req.owner_id = owner;
    req.pages = pages;
    req.handle = handle;
    return sdf::mem_mgr_srv::call(req, rep) == errors::IPC_ERR_OK;
}

/// @brief STATS helper: total pages out, grant count in rep.handle.
bool mem_stats(uint32_t owner, sdf::MemRpc &rep) {
    return mem_call(sdf::MemRpcOp::STATS, owner, 0, 0, rep) &&
           rep.status == sdf::MEM_ERR_OK;
}

#endif // CONFIG_MEM_MGR_SRV

void test_mm_usermgr_default_off_identity() {
#if CONFIG_MEM_MGR_SRV
    // ON build: the identity leg pins the live PD instead.
    JARVIS_ASSERT(sdf::mem_mgr_srv::get_pid() != 0);
    JARVIS_ASSERT(sdf::mem_mgr_srv::alive());
#else
    static_assert(sdf::kMaxStoredCapsPerRole == sdf::kMaxCapsPerRole,
                  "OFF storage bound must equal today's constant");
    sdf::CapSpec specs[20] = {};
    JARVIS_ASSERT_EQ(0ULL, sdf::sdf_row(sdf::PdRole::MEM_MGR, specs, 20));
    JARVIS_ASSERT_EQ(0ULL,
                     pd_registry::role_pid(sdf::PdRole::MEM_MGR));
    JARVIS_ASSERT_EQ(0ULL, sdf::mem_mgr_srv::get_pid());
    JARVIS_ASSERT(!sdf::mem_mgr_srv::alive());
    JARVIS_ASSERT(!sdf::mem_mgr_srv::ensure_bound());
    sdf::MemRpc req{};
    sdf::MemRpc rep{};
    JARVIS_ASSERT(sdf::mem_mgr_srv::call(req, rep) ==
                  errors::IPC_ERR_NO_DEST);
    JARVIS_ASSERT(!sdf::mem_mgr_boot::handover_to_mem_mgr());
    JARVIS_ASSERT(!sdf::mem_mgr_boot::publish_map(
        *Scheduler::current_task(), errors::MEM_HANDOVER_ERR_OK, true));
#endif
    JARVIS_TEST_PASS();
}

void test_mm_usermgr_arch_parity() {
    // Compile-time wire/shape invariants, identical on every arch.
    static_assert(sdf::kMemMgrRowMaxCaps == 19, "row cap budget 3+16");
    static_assert(sdf::kMemMgrReservedSlots == 45, "reserved slots");
    static_assert(sdf::kMemMgrRowMaxCaps + sdf::kMemMgrReservedSlots ==
                      CONFIG_CSLOT_COUNT,
                  "row budget must partition the CSpace");
    JARVIS_ASSERT(CONFIG_MEM_MGR_MAX_RUNS >= 1 &&
                  CONFIG_MEM_MGR_MAX_RUNS <= 32);
    JARVIS_ASSERT_EQ(16ULL, sdf::kMemMgrClientCapBudget);
    JARVIS_ASSERT_EQ(32ULL, static_cast<uint64_t>(sizeof(sdf::MemMapEntry)));
    JARVIS_TEST_PASS();
}

void test_mm_usermgr_row_shape() {
    static_assert(sdf::kMaxStoredCapsPerRole >= 19 ||
                      !CONFIG_MEM_MGR_SRV,
                  "ON buffer must hold the full 19-cap row");
    sdf::CapSpec specs[20] = {};
    const uint64_t count = sdf::sdf_row(sdf::PdRole::MEM_MGR, specs, 20);
    JARVIS_ASSERT(count <= 19);
#if CONFIG_MEM_MGR_SRV
    JARVIS_ASSERT(count >= 3);
    JARVIS_ASSERT(specs[0].tag == sdf::CapTag::MEM_MAP_PAGE);
    JARVIS_ASSERT(specs[0].kind == sdf::CapKind::DMA_REGION);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(arch::PAGE_SIZE), specs[0].size);
    JARVIS_ASSERT(specs[1].tag == sdf::CapTag::MEM_DOORBELL);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(sdf::kMemMgrDoorbellBadge),
                     static_cast<uint64_t>(specs[1].vector));
    JARVIS_ASSERT(specs[2].tag == sdf::CapTag::MEM_PRESSURE_EP);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(sdf::kMemMgrPressureBadge),
                     static_cast<uint64_t>(specs[2].vector));
    // Over-count refusal: a 2-deep buffer sees the full count and only
    // the first two descriptors — never an overrun write.
    sdf::CapSpec small[2] = {};
    JARVIS_ASSERT_EQ(count, sdf::sdf_row(sdf::PdRole::MEM_MGR, small, 2));
    JARVIS_ASSERT(small[0].tag == sdf::CapTag::MEM_MAP_PAGE);
    JARVIS_ASSERT(small[1].tag == sdf::CapTag::MEM_DOORBELL);
#endif
    JARVIS_TEST_PASS();
}

void test_mm_usermgr_handover_inventory() {
#if CONFIG_MEM_MGR_SRV
    const untyped_handover::HandoverStatus st =
        untyped_handover::status();
    JARVIS_ASSERT(st.frozen);
    JARVIS_ASSERT(st.result == errors::MEM_HANDOVER_ERR_OK);
    JARVIS_ASSERT(st.runs_total > 0);

    uint64_t phys = 0;
    uint64_t pages = 0;
    JARVIS_ASSERT(sdf::sdf_role_frame(sdf::PdRole::MEM_MGR, 0, phys,
                                      pages));
    JARVIS_ASSERT(phys != 0);
    JARVIS_ASSERT_EQ(1ULL, pages);
    const auto *page =
        reinterpret_cast<const sdf::MemMapPage *>(arch::HHDM_OFFSET + phys);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(sdf::kMemMapMagic),
                     static_cast<uint64_t>(page->magic));
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(sizeof(sdf::MemMapEntry)),
                     static_cast<uint64_t>(page->entry_stride));
    JARVIS_ASSERT_EQ(0, page->handover_result);
    JARVIS_ASSERT(page->runs_total > 0);
    JARVIS_ASSERT(page->runs_total <=
                  static_cast<uint32_t>(CONFIG_MEM_MGR_MAX_RUNS));
    JARVIS_ASSERT_EQ(st.pages_handed, page->pages_handed);
    JARVIS_ASSERT_EQ(
        static_cast<uint64_t>(CONFIG_MEM_HANDOVER_KERNEL_RESERVE_PAGES),
        page->reserved_pages);

    uint64_t summed = 0;
    for (uint32_t i = 0; i < page->runs_total; ++i) {
        const sdf::MemMapEntry &e = page->entries[i];
        // The PD's map_load contract requires phys/pages/handle; slot
        // and gen may legitimately be 0 for the first run.
        JARVIS_ASSERT(e.phys != 0 && e.pages != 0 && e.handle != 0);
        summed += e.pages;
        // Slot/gen resolves to the same live handover run.
        bool found = false;
        for (uint32_t r = 0; r < st.runs_total; ++r) {
            const untyped_handover::HandoverRun *run =
                untyped_handover::region(r);
            if (run != nullptr && run->slot == e.slot &&
                run->gen == e.gen && run->phys == e.phys &&
                run->pages == e.pages) {
                found = true;
                break;
            }
        }
        JARVIS_ASSERT(found);
    }
    JARVIS_ASSERT(summed > 0 && summed <= page->pages_handed);
    // Stale coordinates resolve to nothing.
    bool stale_found = false;
    for (uint32_t r = 0; r < st.runs_total; ++r) {
        const untyped_handover::HandoverRun *run =
            untyped_handover::region(r);
        if (run != nullptr && run->gen == page->entries[0].gen + 9999) {
            stale_found = true;
        }
    }
    JARVIS_ASSERT(!stale_found);
#endif
    JARVIS_TEST_PASS();
}

void test_mm_usermgr_bind_caps() {
#if CONFIG_MEM_MGR_SRV
    JARVIS_ASSERT(sdf::mem_mgr_srv::ensure_bound());
    JARVIS_ASSERT_EQ(0, sdf::mem_mgr_srv::probe_bind());
    sdf::CapSpec specs[20] = {};
    const uint64_t count = sdf::sdf_row(sdf::PdRole::MEM_MGR, specs, 20);
    JARVIS_ASSERT(count >= 3 && count <= sdf::kMemMgrRowMaxCaps);
    JARVIS_ASSERT(specs[0].tag == sdf::CapTag::MEM_MAP_PAGE);
    for (uint64_t i = 3; i < count; ++i) {
        JARVIS_ASSERT(specs[i].tag == sdf::CapTag::MEM_CLIENT_CNODE);
        JARVIS_ASSERT(specs[i].kind == sdf::CapKind::CNODE);
        auto *client = Scheduler::find_task(specs[i].addr);
        JARVIS_ASSERT(client != nullptr &&
                      TaskControlBlock::is_valid(client) &&
                      client->state != TaskState::TERMINATED &&
                      client->state != TaskState::REAPED);
    }
    uint32_t pids[16] = {};
    JARVIS_ASSERT(mem_mgr_client_pids(pids, 16) >= 1);
#endif
    JARVIS_TEST_PASS();
}

void test_mm_usermgr_budget_deny() {
#if CONFIG_MEM_MGR_SRV
    uint32_t pids[16] = {};
    const uint64_t n = mem_mgr_client_pids(pids, 16);
    JARVIS_ASSERT(n >= 1);
    sdf::MemRpc before{};
    JARVIS_ASSERT(mem_stats(pids[0], before));
    JARVIS_ASSERT(before.phys > 65); // total handover pages
    sdf::MemRpc rep{};
    // 65 pages exceeds the 64-page client budget (PD MEM_MGR_CLIENT_
    // BUDGET_PAGES) while fitting a handed run: typed BUDGET deny.
    JARVIS_ASSERT(mem_call(sdf::MemRpcOp::ALLOC, pids[0], 65, 0, rep));
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sdf::MEM_ERR_BUDGET),
                     static_cast<int64_t>(rep.status));
    sdf::MemRpc after{};
    JARVIS_ASSERT(mem_stats(pids[0], after));
    JARVIS_ASSERT_EQ(before.handle, after.handle); // no grant recorded
#endif
    JARVIS_TEST_PASS();
}

void test_mm_usermgr_oom_typed() {
#if CONFIG_MEM_MGR_SRV
    uint32_t pids[16] = {};
    JARVIS_ASSERT(mem_mgr_client_pids(pids, 16) >= 1);
    sdf::MemRpc rep{};
    // Over-total request: region-fit checked before budget in the PD,
    // so the typed answer is EXHAUSTED or BUDGET — never OK, no crash.
    JARVIS_ASSERT(mem_call(sdf::MemRpcOp::ALLOC, pids[0], 0xFFFF, 0, rep));
    JARVIS_ASSERT(rep.status == sdf::MEM_ERR_EXHAUSTED ||
                  rep.status == sdf::MEM_ERR_BUDGET);
    sdf::MemRpc st{};
    JARVIS_ASSERT(mem_stats(pids[0], st)); // kernel + PD still serving
#endif
    JARVIS_TEST_PASS();
}

void test_mm_usermgr_partition_isolation() {
#if CONFIG_MEM_MGR_SRV
    uint32_t pids[16] = {};
    const uint64_t n = mem_mgr_client_pids(pids, 16);
    JARVIS_ASSERT(n >= 2);
    sdf::MemRpc rep{};
    JARVIS_ASSERT(mem_call(sdf::MemRpcOp::ALLOC, pids[0], 1, 0, rep));
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sdf::MEM_ERR_OK),
                     static_cast<int64_t>(rep.status));
    const uint64_t handle_a = rep.handle;
    JARVIS_ASSERT(handle_a != 0 && rep.phys != 0);
    // Client B cannot touch client A's grant (or any guessed handle).
    const uint64_t guesses[] = {handle_a, handle_a + 1, handle_a + 999,
                                0xDEADBEEFULL, 0};
    for (uint64_t g : guesses) {
        sdf::MemRpc denied{};
        JARVIS_ASSERT(
            mem_call(sdf::MemRpcOp::GRANT, pids[1], 0, g, denied));
        JARVIS_ASSERT_EQ(static_cast<int64_t>(sdf::MEM_ERR_NOT_YOURS),
                         static_cast<int64_t>(denied.status));
        JARVIS_ASSERT_EQ(0ULL, denied.phys);
    }
    // The owner itself gets the Stage-A unsupported arm, not the data.
    sdf::MemRpc own{};
    JARVIS_ASSERT(
        mem_call(sdf::MemRpcOp::GRANT, pids[0], 0, handle_a, own));
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sdf::MEM_ERR_UNSUPPORTED),
                     static_cast<int64_t>(own.status));
#endif
    JARVIS_TEST_PASS();
}

void test_mm_usermgr_rpc_bound() {
#if CONFIG_MEM_MGR_SRV
    JARVIS_ASSERT(sdf::mem_mgr_srv::alive());
    uint32_t pids[16] = {};
    JARVIS_ASSERT(mem_mgr_client_pids(pids, 16) >= 1);
    const uint64_t t0 = arch::Timer::ticks();
    sdf::MemRpc rep{};
    JARVIS_ASSERT(mem_stats(pids[0], rep));
    // Bounded call: the proxy guard is kRpcGuardTicks (5000); a live
    // STATS round trip lands orders of magnitude inside it.
    JARVIS_ASSERT(arch::Timer::ticks() - t0 < 5000);
    // Identity negative control: an unknown kernel-origin owner is
    // typed NO_TARGET (never a silent OK).
    sdf::MemRpc rogue{};
    JARVIS_ASSERT(mem_call(sdf::MemRpcOp::STATS, 999999, 0, 0, rogue));
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sdf::MEM_ERR_NO_TARGET),
                     static_cast<int64_t>(rogue.status));
#endif
    JARVIS_TEST_PASS();
}

void test_mm_usermgr_free_stage_a_deny() {
#if CONFIG_MEM_MGR_SRV
    uint32_t pids[16] = {};
    JARVIS_ASSERT(mem_mgr_client_pids(pids, 16) >= 1);
    sdf::MemRpc rep{};
    JARVIS_ASSERT(mem_call(sdf::MemRpcOp::FREE, pids[0], 1, 1, rep));
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sdf::MEM_ERR_UNSUPPORTED),
                     static_cast<int64_t>(rep.status));
    JARVIS_ASSERT(mem_call(sdf::MemRpcOp::BUDGET_SET, pids[0], 0, 0, rep));
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sdf::MEM_ERR_POLICY),
                     static_cast<int64_t>(rep.status));
#endif
    JARVIS_TEST_PASS();
}

void test_mm_usermgr_alloc_no_pmm_delta() {
#if CONFIG_MEM_MGR_SRV
    uint32_t pids[16] = {};
    const uint64_t n = mem_mgr_client_pids(pids, 16);
    JARVIS_ASSERT(n >= 1);
    const uint64_t before = PMM::free_pages_snapshot();
    uint64_t ok_count = 0;
    for (uint64_t i = 0; i < 64; ++i) {
        sdf::MemRpc rep{};
        JARVIS_ASSERT(mem_call(sdf::MemRpcOp::ALLOC, pids[i % n], 1, 0,
                               rep));
        // OK until the PD's global 64-grant table fills; then typed.
        JARVIS_ASSERT(rep.status == sdf::MEM_ERR_OK ||
                      rep.status == sdf::MEM_ERR_GRANTS_FULL);
        if (rep.status == sdf::MEM_ERR_OK) {
            ++ok_count;
            JARVIS_ASSERT(rep.handle != 0);
        }
    }
    JARVIS_ASSERT(ok_count > 0);
    // Stage-A accounting is PD-static-table only: zero PMM movement.
    JARVIS_ASSERT_EQ(before, PMM::free_pages_snapshot());
#endif
    JARVIS_TEST_PASS();
}

void test_mm_usermgr_no_brk() {
#if CONFIG_MEM_MGR_SRV
    // The PD's _sbrk always fails (userspace/mem-mgr-pd.c); kernel-side
    // observable: a STATS round trip moves no PMM pages (no hidden
    // heap growth backs the dispatch tables).
    uint32_t pids[16] = {};
    JARVIS_ASSERT(mem_mgr_client_pids(pids, 16) >= 1);
    const uint64_t before = PMM::free_pages_snapshot();
    sdf::MemRpc rep{};
    JARVIS_ASSERT(mem_stats(pids[0], rep));
    JARVIS_ASSERT_EQ(before, PMM::free_pages_snapshot());
#endif
    JARVIS_TEST_PASS();
}

} // namespace

void register_mm_usermgr_tests() {
    Logger::info("Registering mem-mgr tests (issue #803)");
    JARVIS_REGISTER_TEST_FLAGS(mm_usermgr_default_off_identity,
                               kernel::test::TF_RELEASE);
    JARVIS_REGISTER_TEST_FLAGS(mm_usermgr_arch_parity,
                               kernel::test::TF_RELEASE);
    JARVIS_REGISTER_TEST_FLAGS(mm_usermgr_row_shape,
                               kernel::test::TF_RELEASE);
    JARVIS_REGISTER_TEST_FLAGS(mm_usermgr_handover_inventory,
                               kernel::test::TF_RELEASE);
    JARVIS_REGISTER_TEST_FLAGS(mm_usermgr_bind_caps,
                               kernel::test::TF_RELEASE);
    JARVIS_REGISTER_TEST_FLAGS(mm_usermgr_budget_deny,
                               kernel::test::TF_RELEASE);
    JARVIS_REGISTER_TEST_FLAGS(mm_usermgr_oom_typed,
                               kernel::test::TF_RELEASE);
    JARVIS_REGISTER_TEST_FLAGS(mm_usermgr_partition_isolation,
                               kernel::test::TF_RELEASE);
    JARVIS_REGISTER_TEST_FLAGS(mm_usermgr_rpc_bound,
                               kernel::test::TF_RELEASE);
    JARVIS_REGISTER_TEST_FLAGS(mm_usermgr_free_stage_a_deny,
                               kernel::test::TF_RELEASE);
    JARVIS_REGISTER_TEST_FLAGS(mm_usermgr_alloc_no_pmm_delta,
                               kernel::test::TF_RELEASE);
    JARVIS_REGISTER_TEST_FLAGS(mm_usermgr_no_brk,
                               kernel::test::TF_RELEASE);
}
