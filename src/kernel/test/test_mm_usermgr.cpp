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
#include <kernel/memory/mem_mgr_return.hpp>
#include <kernel/cap/cap.hpp>
#include <kernel/cap/cap_types.hpp>
#include <kernel/cap/untyped.hpp>
#include <kernel/syscall/syscall.hpp>
#include <kernel/syscall/syscall_errors.hpp>
#include <kernel/task/boot_sdf.hpp>
#include <kernel/task/task.hpp>
#include <kernel/arch/hal/timer.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/test/test_isolate.hpp>
#include <kernel/test/test_sched_helpers.hpp>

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

bool mem_call_flags(sdf::MemRpcOp op, uint32_t owner, uint16_t pages,
                    uint64_t handle, uint64_t arg, uint8_t flags,
                    sdf::MemRpc &rep);
#if CONFIG_MEM_MGR_SRV
uint64_t b2_push_gift(uint32_t client_id, uint32_t origin);
void b2_clear_slots_keep_ring();
int64_t b2_used_pages(uint32_t pid);
#endif

/// @brief One typed mem-mgr RPC; false carries the transport error only.
bool mem_call(sdf::MemRpcOp op, uint32_t owner, uint16_t pages,
              uint64_t handle, sdf::MemRpc &rep) {
    return mem_call_flags(op, owner, pages, handle, 0, 0, rep);
}

/// @brief Full RPC form: B2 FREE passes the packed receipt in `arg`,
///        pinned ALLOC sets MEM_FLAG_PINNED (=2) in `flags`.
bool mem_call_flags(sdf::MemRpcOp op, uint32_t owner, uint16_t pages,
                    uint64_t handle, uint64_t arg, uint8_t flags,
                    sdf::MemRpc &rep) {
    sdf::MemRpc req{};
    req.op = static_cast<uint8_t>(op);
    req.flags = flags;
    req.epoch = sdf::mem_mgr_srv::epoch();
    req.owner_id = owner;
    req.pages = pages;
    req.handle = handle;
    req.arg = arg;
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
    // #811 B1 Q-4=B v2 gift-ring wire invariants (identical on every arch).
    static_assert(sdf::kMemMapMagic == 0x4D454D52u, "v2 map magic");
    static_assert(sizeof(sdf::MemGiftDesc) == 24, "MemGiftDesc must be 24 B");
    static_assert(sizeof(sdf::MemMapPage) == 2408, "MemMapPage v2 wire size");
    static_assert(__builtin_offsetof(sdf::MemMapPage, gift_head) == 2104,
                  "v2 gift_head offset");
    static_assert(__builtin_offsetof(sdf::MemMapPage, gift_tail) == 2108,
                  "v2 gift_tail offset");
    static_assert(__builtin_offsetof(sdf::MemMapPage, gift_count) == 2112,
                  "v2 gift_count offset");
    static_assert(__builtin_offsetof(sdf::MemMapPage, gifts) == 2120,
                  "v2 gifts offset");
    static_assert(sdf::kMemMapPageGiftCap == 12, "4 return + 8 donation");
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

/// @brief #811 B2 §3.3 wire-state pins: FREE is enabled; identity, live
///        grant, and receipt checks return typed errors in precedence order.
void test_mm_usermgr_free_stage_a_deny() {
#if CONFIG_MEM_MGR_SRV
    uint32_t pids[16] = {};
    JARVIS_ASSERT(mem_mgr_client_pids(pids, 16) >= 1);
    b2_clear_slots_keep_ring();
    sdf::MemRpc rep{};
    JARVIS_ASSERT(mem_call(sdf::MemRpcOp::ALLOC, pids[0], 1, 0, rep));
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sdf::MEM_ERR_OK),
                     static_cast<int64_t>(rep.status));
    const uint64_t h = rep.handle;
    JARVIS_ASSERT(h != 0);
    // No receipt on a live grant.
    JARVIS_ASSERT(mem_call_flags(sdf::MemRpcOp::FREE, pids[0], 1, h, 0, 0,
                                 rep));
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sdf::MEM_ERR_NO_RECEIPT),
                     static_cast<int64_t>(rep.status));
    // #811 C1 item 3 (audit N1): receipt/unclaimed match precedes the live
    // grant check, so FREE with no live grant + unmatched receipt returns
    // STALE_RECEIPT (was NOT_YOURS in Stage B).
    JARVIS_ASSERT(mem_call_flags(sdf::MemRpcOp::FREE, pids[0], 1, 0,
                                 0xDEADBEEF0001ULL, 0, rep));
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sdf::MEM_ERR_STALE_RECEIPT),
                     static_cast<int64_t>(rep.status));
    // Unmatched receipt on a live grant (unclaimed table empty).
    JARVIS_ASSERT(mem_call_flags(sdf::MemRpcOp::FREE, pids[0], 1, h,
                                 0xDEADBEEF0001ULL, 0, rep));
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sdf::MEM_ERR_STALE_RECEIPT),
                     static_cast<int64_t>(rep.status));
    // BUDGET_SET stays POLICY until B4/C1.
    JARVIS_ASSERT(mem_call(sdf::MemRpcOp::BUDGET_SET, pids[0], 0, 0, rep));
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sdf::MEM_ERR_POLICY),
                     static_cast<int64_t>(rep.status));
    // Grant h stays live (1 page of client budget); no B1 receipt slot is
    // consumed here so the 12-descriptor v2 ring covers all B2 legs.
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

// ---- #811 B1 (Q-4=B): UNTYPED_RETURN 111 + v2 gift ring ----

TaskControlBlock *b1_syscall_task(void (*entry)()) {
    // ON builds with mem-mgr bootstrap take a large contiguous PMM reserve,
    // so snapshot_create() can fail (isolation disabled): make each B1 leg
    // self-quiescing instead of relying on snapshot_restore() between legs.
    mem_mgr_return::snapshot_reset();
    auto *t = TaskControlBlock::create(entry, 11, 10);
    if (t == nullptr)
        return nullptr;
    Scheduler::add_task(*t);
    Scheduler::reschedule();
    kernel::test::wait_for_termination_safe(t);
    return t;
}

void b1_release_task(TaskControlBlock *t) {
    if (t == nullptr)
        return;
    kernel::test::terminate_if_live(t);
    Scheduler::drain_zombie_list();
}

struct B1Result {
    uint64_t ret = 0;
    uint64_t handle = 0;
    uint64_t client_id = 0;
    uint32_t slot = 0xFFFFFFFFu;
    uint32_t gen = 0;
    uint32_t pending = 0;
    bool cap_intact = false;
    bool ran = false;
    bool deny_ran = false;
};
B1Result g_b1;
uint64_t g_b1_flags_ret = 0;

#if CONFIG_MEM_MGR_SRV
const untyped_handover::HandoverRun *b1_handover_run() {
    if (untyped_handover::status().runs_total == 0)
        return nullptr;
    const auto *run = untyped_handover::region(0);
    if (run == nullptr || run->obj == nullptr || run->pages == 0)
        return nullptr;
    return run;
}

sdf::MemMapPage *b1_map_page() {
    uint64_t phys = 0;
    uint64_t pages = 0;
    if (!sdf::sdf_role_frame(sdf::PdRole::MEM_MGR, 0, phys, pages) ||
        phys == 0 || pages != 1)
        return nullptr;
    return reinterpret_cast<sdf::MemMapPage *>(arch::HHDM_OFFSET + phys);
}

/// @brief B2 fixture: install one handover-origin gift in the v2 ring with
///        the given origin and client_id (must follow snapshot_reset()).
uint64_t b2_push_gift(uint32_t client_id, uint32_t origin) {
    auto *harness = Scheduler::get_harness_task();
    const auto *run = b1_handover_run();
    if (harness == nullptr || run == nullptr || b1_map_page() == nullptr)
        return 0;
    harness->ensure_cspace();
    cap::CNode *cs = harness->get_cspace();
    if (cs == nullptr)
        return 0;
    uint32_t gen = 0;
    const int idx = cs->install(
        run->obj, cap::CapType::Untyped,
        cap::CapRights::READ | cap::CapRights::WRITE, &gen);
    if (idx < 0)
        return 0;
    const uint64_t h = cap::encode_user_handle(cs->cspace_id, idx, gen);
    uint64_t receipt = 0;
    const auto st = mem_mgr_return::install_gift(
        *cs, h, *run->obj, origin, client_id, receipt);
    cs->remove(static_cast<uint32_t>(idx));
    if (st != mem_mgr_return::Status::OK)
        return 0;
    mem_mgr_return::flush_doorbell();
    return receipt;
}

/// @brief B2 fixture: release B1 receipt slots / strong refs / claim cells
///        while keeping the v2 ring tail monotonic (the real boot flow never
///        rewinds gift_tail behind the PD's monotonic g_gift_cursor).
void b2_clear_slots_keep_ring() {
    sdf::MemMapPage *page = b1_map_page();
    const uint32_t tail =
        page ? __atomic_load_n(&page->gift_tail, __ATOMIC_ACQUIRE) : 0U;
    const uint32_t count =
        page ? __atomic_load_n(&page->gift_count, __ATOMIC_ACQUIRE) : 0U;
    mem_mgr_return::snapshot_reset();
    if (page != nullptr) {
        __atomic_store_n(&page->gift_tail, tail, __ATOMIC_RELEASE);
        __atomic_store_n(&page->gift_count, count, __ATOMIC_RELEASE);
    }
}

/// @brief B2 fixture: publish one additional raw client descriptor beyond
///        B1's 4 receipt slots, to drive PD unclaimed overflow (5th gift).
uint64_t b2_push_raw_client_gift(uint32_t client_id, uint64_t handle) {
    sdf::MemMapPage *page = b1_map_page();
    if (page == nullptr)
        return 0;
    const uint64_t receipt = 0xF000000000000001ULL |
                             (static_cast<uint64_t>(client_id) << 48);
    sdf::MemGiftDesc &desc =
        page->gifts[page->gift_tail % sdf::kMemMapPageGiftCap];
    desc.receipt = receipt;
    desc.handle = handle;
    desc.origin = 0;
    desc.client_id = client_id;
    __atomic_store_n(&page->gift_tail, page->gift_tail + 1U,
                     __ATOMIC_RELEASE);
    __atomic_store_n(&page->gift_count, page->gift_count + 1U,
                     __ATOMIC_RELEASE);
    return receipt;
}

/// @brief Install @p n distinct handles to the same handover-origin Untyped
///        into the task's CSpace, then call UNTYPED_RETURN on each.
void b1_gift_n(uint32_t n) {
    auto *cur = Scheduler::current_task();
    cur->ensure_cspace();
    cap::CNode *cs = cur->get_cspace();
    const auto *run = b1_handover_run();
    g_b1.client_id = cur->id;
    if (cs == nullptr || run == nullptr)
        return;
    uint64_t handles[CONFIG_MEM_MGR_RETURN_SLOTS + 1] = {};
    uint32_t slots[CONFIG_MEM_MGR_RETURN_SLOTS + 1] = {};
    uint32_t gens[CONFIG_MEM_MGR_RETURN_SLOTS + 1] = {};
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t gen = 0;
        const int idx = cs->install(
            run->obj, cap::CapType::Untyped,
            cap::CapRights::READ | cap::CapRights::WRITE, &gen);
        if (idx < 0)
            break;
        slots[i] = static_cast<uint32_t>(idx);
        gens[i] = gen;
        handles[i] = cap::encode_user_handle(cs->cspace_id, idx, gen);
    }
    for (uint32_t i = 0; i < n && handles[i] != 0; ++i) {
        g_b1.slot = slots[i];
        g_b1.gen = gens[i];
        g_b1.handle = handles[i];
        g_b1.ret = Syscall::handle(
            static_cast<uint64_t>(SyscallNumber::UNTYPED_RETURN),
            handles[i], 0, 0, 0, nullptr);
        g_b1.cap_intact =
            (cs->peek(slots[i], cap::CapType::Untyped) == run->obj);
        g_b1.ran = true;
    }
    g_b1.pending = mem_mgr_return::pending_count();
    for (uint32_t i = 0; i < n; ++i) {
        if (handles[i] != 0)
            cs->remove(slots[i]);
    }
}
#endif // CONFIG_MEM_MGR_SRV

void test_mm_usermgr_untyped_return_install() {
    g_b1 = B1Result{};
#if CONFIG_MEM_MGR_SRV
    auto *t = b1_syscall_task([]() { b1_gift_n(1); });
    JARVIS_ASSERT(t != nullptr);
    if (b1_handover_run() != nullptr && b1_map_page() != nullptr) {
        JARVIS_ASSERT(g_b1.ran);
        uint32_t slot = 0;
        uint64_t seq = 0;
        uint16_t gen = 0;
        mem_mgr_return::unpack_receipt(g_b1.ret, slot, seq, gen);
        JARVIS_ASSERT(slot < CONFIG_MEM_MGR_RETURN_SLOTS);
        JARVIS_ASSERT_EQ(1ULL, seq);
        JARVIS_ASSERT_EQ(static_cast<uint64_t>(g_b1.gen),
                         static_cast<uint64_t>(gen));
        JARVIS_ASSERT_EQ(mem_mgr_return::pack_receipt(slot, seq, gen),
                         g_b1.ret);
        JARVIS_ASSERT(g_b1.cap_intact);
        JARVIS_ASSERT_EQ(1U, g_b1.pending);
        const sdf::MemMapPage *page = b1_map_page();
        const sdf::MemGiftDesc &desc =
            page->gifts[(page->gift_tail - 1U) % sdf::kMemMapPageGiftCap];
        JARVIS_ASSERT_EQ(1U, page->gift_count);
        JARVIS_ASSERT_EQ(g_b1.ret, desc.receipt);
        JARVIS_ASSERT_EQ(g_b1.handle, desc.handle);
        JARVIS_ASSERT_EQ(0U, desc.origin);
        JARVIS_ASSERT_EQ(g_b1.client_id, desc.client_id);
    }
    b1_release_task(t);
#else
    // OFF build: the syscall handler is live, but no handover ring exists.
    auto *t = b1_syscall_task([]() {
        g_b1.ret = Syscall::handle(
            static_cast<uint64_t>(SyscallNumber::UNTYPED_RETURN), ~0ULL, 0, 0,
            0, nullptr);
        g_b1.ran = true;
    });
    JARVIS_ASSERT(t != nullptr);
    JARVIS_ASSERT(g_b1.ran);
    JARVIS_ASSERT_EQ(cap::MEM_RETURN_BAD_HANDLE, g_b1.ret);
    JARVIS_ASSERT_EQ(0U, mem_mgr_return::pending_count());
    b1_release_task(t);
#endif
    JARVIS_TEST_PASS();
}

void test_mm_usermgr_untyped_return_deny() {
    g_b1 = B1Result{};
    g_b1_flags_ret = 0;
    mem_mgr_return::snapshot_reset();
    auto *t = b1_syscall_task([]() {
        g_b1.ret = Syscall::handle(
            static_cast<uint64_t>(SyscallNumber::UNTYPED_RETURN), ~0ULL, 0, 0,
            0, nullptr);
        g_b1_flags_ret = Syscall::handle(
            static_cast<uint64_t>(SyscallNumber::UNTYPED_RETURN), ~0ULL, 1, 0,
            0, nullptr);
        g_b1.ran = true;
#if CONFIG_MEM_MGR_SRV
        // Handover-origin provenance is address-based (is_handover_origin):
        // a duplicate handle already named by an active receipt slot must be
        // denied with NOT_OWNED while the caller's cap stays intact.
        auto *cur = Scheduler::current_task();
        cur->ensure_cspace();
        cap::CNode *cs = cur->get_cspace();
        const auto *run = b1_handover_run();
        if (cs != nullptr && run != nullptr) {
            uint32_t gen = 0;
            const int idx = cs->install(
                run->obj, cap::CapType::Untyped,
                cap::CapRights::READ | cap::CapRights::WRITE, &gen);
            if (idx >= 0) {
                const uint64_t h = cap::encode_user_handle(
                    cs->cspace_id, idx, gen);
                g_b1.ret = Syscall::handle(
                    static_cast<uint64_t>(SyscallNumber::UNTYPED_RETURN), h,
                    0, 0, 0, nullptr);
                g_b1.handle = Syscall::handle(
                    static_cast<uint64_t>(SyscallNumber::UNTYPED_RETURN), h,
                    0, 0, 0, nullptr);
                g_b1.cap_intact =
                    (cs->peek(static_cast<uint32_t>(idx),
                              cap::CapType::Untyped) == run->obj);
                g_b1.pending = mem_mgr_return::pending_count();
                g_b1.deny_ran = true;
                cs->remove(static_cast<uint32_t>(idx));
            }
        }
#endif
    });
    JARVIS_ASSERT(t != nullptr);
    JARVIS_ASSERT(g_b1.ran);
#if CONFIG_MEM_MGR_SRV
    JARVIS_ASSERT(g_b1.deny_ran);
    JARVIS_ASSERT(g_b1.deny_ran);
    // First call installed one gift; the duplicate-handle call was denied
    // with NOT_OWNED, the cap intact and no second gift published.
    uint32_t rslot = 0;
    uint64_t rseq = 0;
    uint16_t rgen = 0;
    mem_mgr_return::unpack_receipt(g_b1.ret, rslot, rseq, rgen);
    JARVIS_ASSERT(rslot < CONFIG_MEM_MGR_RETURN_SLOTS && rseq >= 1);
    JARVIS_ASSERT_EQ(cap::MEM_RETURN_NOT_OWNED, g_b1.handle);
    JARVIS_ASSERT(g_b1.cap_intact);
    JARVIS_ASSERT_FMT(g_b1.pending == 1U,
                      "pending gifts after double-handle deny = %u",
                      g_b1.pending);
#else
    JARVIS_ASSERT_EQ(cap::MEM_RETURN_BAD_HANDLE, g_b1.ret);
    JARVIS_ASSERT_EQ(0U, mem_mgr_return::pending_count());
#endif
    JARVIS_ASSERT_EQ(errors::SYS_ERR_GENERIC_FAIL, g_b1_flags_ret);
    b1_release_task(t);
    JARVIS_TEST_PASS();
}

void test_mm_usermgr_return_slot_full() {
#if CONFIG_MEM_MGR_SRV
    const uint64_t pages_before = untyped_handover::status().pages_handed;
    g_b1 = B1Result{};
    auto *t = b1_syscall_task([]() { b1_gift_n(CONFIG_MEM_MGR_RETURN_SLOTS + 1); });
    JARVIS_ASSERT(t != nullptr);
    if (b1_handover_run() != nullptr && b1_map_page() != nullptr) {
        JARVIS_ASSERT(g_b1.ran);
        // First CONFIG_MEM_MGR_RETURN_SLOTS gifts succeed; the (N+1)-th
        // hits receipt-slot exhaustion without moving any frame.
        JARVIS_ASSERT_EQ(cap::MEM_RETURN_SLOT_FULL, g_b1.ret);
        JARVIS_ASSERT(g_b1.cap_intact);
        JARVIS_ASSERT_EQ(CONFIG_MEM_MGR_RETURN_SLOTS, g_b1.pending);
        const sdf::MemMapPage *page = b1_map_page();
        JARVIS_ASSERT_EQ(static_cast<uint32_t>(CONFIG_MEM_MGR_RETURN_SLOTS),
                         page->gift_count);
        JARVIS_ASSERT_EQ(pages_before,
                         untyped_handover::status().pages_handed);
        JARVIS_ASSERT_EQ(b1_handover_run()->phys, b1_handover_run()->obj->phys);
    }
    b1_release_task(t);
#endif
    JARVIS_TEST_PASS();
}

/// @brief Mandatory QE wiring check: snapshot_restore() drains the v2 ring,
///        releases strong donation refs and clears claim cells (rt delta 0).
void test_mm_usermgr_snapshot_quiesce() {
#if CONFIG_MEM_MGR_SRV
    const auto *run = b1_handover_run();
    if (run != nullptr && b1_map_page() != nullptr) {
        g_b1 = B1Result{};
        auto *t = b1_syscall_task([]() {
            auto *cur = Scheduler::current_task();
            cur->ensure_cspace();
            cap::CNode *cs = cur->get_cspace();
            const auto *r = b1_handover_run();
            if (cs == nullptr || r == nullptr)
                return;
            uint32_t gen = 0;
            const int idx = cs->install(
                r->obj, cap::CapType::Untyped,
                cap::CapRights::READ | cap::CapRights::WRITE, &gen);
            if (idx < 0)
                return;
            const uint64_t h = cap::encode_user_handle(cs->cspace_id, idx, gen);
            uint64_t receipt = 0;
            // origin=1 exercises the strong-ref donation ring.
            g_b1.ret = static_cast<uint64_t>(mem_mgr_return::install_gift(
                *cs, h, *r->obj, 1U, cur->id, receipt));
            g_b1.ran = true;
            g_b1.pending = mem_mgr_return::pending_count();
            cs->remove(static_cast<uint32_t>(idx));
        });
        JARVIS_ASSERT(t != nullptr);
        JARVIS_ASSERT(g_b1.ran);
        JARVIS_ASSERT_FMT(g_b1.ret == 0ULL,
                          "install_gift(origin=1) status = %lx", g_b1.ret);
        JARVIS_ASSERT_EQ(1U, g_b1.pending);
        // #811 C1 item 1: snapshot_reset() bumps gift_head as a monotonic
        // ring epoch (zero wire-layout change) so the PD can detect a rewind
        // even when its cursor equals the post-reset tail (cur == tail).
        const sdf::MemMapPage *page = b1_map_page();
        const uint32_t epoch0 = page->gift_head;
        mem_mgr_return::snapshot_reset();
        const uint32_t pending_after = mem_mgr_return::pending_count();
        const uint32_t epoch1 = page->gift_head;
        const uint32_t tail_after = page->gift_tail;
        const uint32_t count_after = page->gift_count;
        // Release the harness task before asserting target pins so a Stage-B
        // failure never cascades into a [LEAK] on the following leg.
        b1_release_task(t);
        JARVIS_ASSERT_EQ(0U, pending_after);
        JARVIS_ASSERT_EQ(epoch0 + 1U, epoch1);
        JARVIS_ASSERT(epoch1 >= 1U);
        JARVIS_ASSERT_EQ(0U, tail_after);
        JARVIS_ASSERT_EQ(0U, count_after);
    }
#endif
    mem_mgr_return::snapshot_reset();
    JARVIS_ASSERT_EQ(0U, mem_mgr_return::pending_count());
    JARVIS_TEST_PASS();
}

/// @brief #811 C1 item 1: deterministic reproduction of the `cur == tail`
///        ring-resync hole. The PD drains one gift (cursor=1), the kernel
///        rewinds the ring to 0, and exactly one new gift is published before
///        the next RPC. Without a monotonic gift_head epoch the PD sees
///        cur == tail == 1 and ignores the descriptor (FREE -> STALE_RECEIPT).
void test_mm_usermgr_ring_epoch_resync() {
#if CONFIG_MEM_MGR_SRV
    uint32_t pids[16] = {};
    JARVIS_ASSERT(mem_mgr_client_pids(pids, 16) >= 1);
    const uint32_t owner = pids[0];
    mem_mgr_return::snapshot_reset();
    const uint64_t r0 = b2_push_gift(owner, 0);
    JARVIS_ASSERT(r0 != 0);
    sdf::MemRpc rep{};
    // Drain r0 so PD's g_gift_cursor advances to 1.
    JARVIS_ASSERT(mem_call(sdf::MemRpcOp::STATS, owner, 0, 0, rep));

    // Kernel rewinds tail/head/count to 0 (epoch must advance); publish
    // exactly one new gift before the PD runs another drain.
    mem_mgr_return::snapshot_reset();
    const uint64_t r1 = b2_push_gift(owner, 0);
    JARVIS_ASSERT(r1 != 0 && r1 != r0);
    JARVIS_ASSERT(mem_call(sdf::MemRpcOp::STATS, owner, 0, 0, rep));

    JARVIS_ASSERT(mem_call(sdf::MemRpcOp::ALLOC, owner, 1, 0, rep));
    JARVIS_ASSERT_FMT(static_cast<int64_t>(sdf::MEM_ERR_OK) ==
                          static_cast<int64_t>(rep.status),
                      "C1 epoch-resync ALLOC status = %lx",
                      static_cast<uint64_t>(rep.status));
    const uint64_t h = rep.handle;
    JARVIS_ASSERT(mem_call_flags(sdf::MemRpcOp::FREE, owner, 1, h, r1, 0,
                                 rep));
    JARVIS_ASSERT_FMT(static_cast<int64_t>(sdf::MEM_ERR_OK) ==
                          static_cast<int64_t>(rep.status),
                      "C1 epoch-resync FREE status = %lx",
                      static_cast<uint64_t>(rep.status));
#endif
    JARVIS_TEST_PASS();
}

/// @brief #811 C1 item 2 (drain-ack option A): released receipt slots must be
///        reusable across more than CONFIG_MEM_MGR_RETURN_SLOTS install/drain
///        cycles without snapshot_reset() and with PMM delta 0. On Stage B
///        the 5th install hits MEM_RETURN_SLOT_FULL regardless of PD drain.
void test_mm_usermgr_drain_ack_slot_reuse() {
#if CONFIG_MEM_MGR_SRV
    uint32_t pids[16] = {};
    JARVIS_ASSERT(mem_mgr_client_pids(pids, 16) >= 1);
    const uint32_t owner = pids[0];
    const uint64_t pages_before = untyped_handover::status().pages_handed;
    b2_clear_slots_keep_ring();
    const int64_t used0 = b2_used_pages(owner);
    JARVIS_ASSERT(used0 >= 0);
    const uint32_t cycles = CONFIG_MEM_MGR_RETURN_SLOTS + 2U;
    for (uint32_t i = 0; i < cycles; ++i) {
        const uint64_t receipt = b2_push_gift(owner, 0);
        JARVIS_ASSERT_FMT(receipt != 0,
                          "drain-ack cycle %u gift failed (pending=%u)", i,
                          mem_mgr_return::pending_count());
        sdf::MemRpc rep{};
        JARVIS_ASSERT(mem_call(sdf::MemRpcOp::ALLOC, owner, 1, 0, rep));
        JARVIS_ASSERT_EQ(static_cast<int64_t>(sdf::MEM_ERR_OK),
                         static_cast<int64_t>(rep.status));
        JARVIS_ASSERT(mem_call_flags(sdf::MemRpcOp::FREE, owner, 1,
                                     rep.handle, receipt, 0, rep));
        JARVIS_ASSERT_EQ(static_cast<int64_t>(sdf::MEM_ERR_OK),
                         static_cast<int64_t>(rep.status));
    }
    JARVIS_ASSERT_EQ(used0, b2_used_pages(owner));
    JARVIS_ASSERT_EQ(pages_before, untyped_handover::status().pages_handed);
#endif
    JARVIS_TEST_PASS();
}

void test_mm_usermgr_abi_surface() {
    static_assert(static_cast<uint64_t>(SyscallNumber::FRAME_CREATE) == 63ULL,
                  "slot 63 FRAME_CREATE (retires at C1, #811)");
    static_assert(static_cast<uint64_t>(SyscallNumber::UNTYPED_RETURN) ==
                      111ULL,
                  "slot 111 UNTYPED_RETURN (#811)");
    static_assert(static_cast<uint64_t>(SyscallNumber::MAX_SYSCALL) == 112ULL,
                  "NEXIOS_ABI 1.1 surface bound");
    static_assert(sdf::kMemMapMagic == 0x4D454D52u, "Q-4=B v2 magic");
    static_assert(sizeof(sdf::MemGiftDesc) == 24, "v2 descriptor size");
    static_assert(sizeof(sdf::MemMapPage) == 2408, "v2 map page size");
    static_assert(CONFIG_MEM_MGR_RETURN_SLOTS == 4 &&
                      CONFIG_MEM_MGR_DONATION_RING == 8,
                  "v2 gift ring capacity 4+8");
    g_b1 = B1Result{};
    auto *t = b1_syscall_task([]() {
        g_b1.ret = Syscall::handle(
            static_cast<uint64_t>(SyscallNumber::ABI_VERSION), 0, 0, 0, 0,
            nullptr);
        g_b1.handle = Syscall::handle(
            static_cast<uint64_t>(SyscallNumber::UNTYPED_RETURN), ~0ULL, 0, 0,
            0, nullptr);
        g_b1.ran = true;
    });
    JARVIS_ASSERT(t != nullptr);
    JARVIS_ASSERT(g_b1.ran);
    JARVIS_ASSERT_FMT(g_b1.ret == 0x10001ULL,
                      "ABI_VERSION returned %lx, want 0x10001", g_b1.ret);
    // Typed MEM_RETURN_BAD_HANDLE proves slot 111 is sys_untyped_return,
    // not the fail-closed sys_unimplemented handler.
    JARVIS_ASSERT_EQ(cap::MEM_RETURN_BAD_HANDLE, g_b1.handle);
    b1_release_task(t);
    JARVIS_TEST_PASS();
}

// ---- #811 B2: userspace PD gift drain + FREE fold ----

#if CONFIG_MEM_MGR_SRV
/// @brief STATS used_pages for @p pid (or -1 on transport failure).
int64_t b2_used_pages(uint32_t pid) {
    sdf::MemRpc rep{};
    if (!mem_stats(pid, rep))
        return -1;
    return static_cast<int64_t>(rep.arg);
}
#endif

void test_mm_usermgr_b2_client_gift_fold() {
#if CONFIG_MEM_MGR_SRV
    uint32_t pids[16] = {};
    JARVIS_ASSERT(mem_mgr_client_pids(pids, 16) >= 1);
    const uint32_t owner = pids[0];
    b2_clear_slots_keep_ring();
    const int64_t used0 = b2_used_pages(owner);
    JARVIS_ASSERT(used0 >= 0);
    const uint32_t pending0 = mem_mgr_return::pending_count();
    const uint64_t receipt = b2_push_gift(owner, 0);
    JARVIS_ASSERT(receipt != 0);
    JARVIS_ASSERT_EQ(pending0 + 1U, mem_mgr_return::pending_count());

    sdf::MemRpc rep{};
    JARVIS_ASSERT(mem_call(sdf::MemRpcOp::ALLOC, owner, 1, 0, rep));
    JARVIS_ASSERT_FMT(rep.status == sdf::MEM_ERR_OK,
                      "ALLOC status=%ld cursor_pending=%u",
                      static_cast<long>(rep.status),
                      mem_mgr_return::pending_count());
    const uint64_t h = rep.handle;
    const uint64_t phys = rep.phys;
    JARVIS_ASSERT(h != 0 && phys != 0 && rep.pages == 1);
    JARVIS_ASSERT_EQ(used0 + 1, b2_used_pages(owner));

    const uint64_t pmm_before = PMM::free_pages_snapshot();
    JARVIS_ASSERT(mem_call_flags(sdf::MemRpcOp::FREE, owner, 1, h, receipt,
                                 0, rep));
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sdf::MEM_ERR_OK),
                     static_cast<int64_t>(rep.status));
    JARVIS_ASSERT_EQ(phys, rep.phys);
    JARVIS_ASSERT_EQ(1ULL, static_cast<uint64_t>(rep.pages));
    JARVIS_ASSERT(rep.arg != 0); // fold_gen
    // Watermark/hole fold: no PMM page movement, budget released.
    JARVIS_ASSERT_EQ(pmm_before, PMM::free_pages_snapshot());
    JARVIS_ASSERT_EQ(used0, b2_used_pages(owner));

    // ALLOC recycles the folded hole/watermark first.
    JARVIS_ASSERT(mem_call(sdf::MemRpcOp::ALLOC, owner, 1, 0, rep));
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sdf::MEM_ERR_OK),
                     static_cast<int64_t>(rep.status));
    const uint64_t h2 = rep.handle;
    JARVIS_ASSERT_EQ(phys, rep.phys);
    // Reusing an already-folded receipt with a live grant is typed stale.
    JARVIS_ASSERT(mem_call_flags(sdf::MemRpcOp::FREE, owner, 1, h2, receipt,
                                 0, rep));
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sdf::MEM_ERR_STALE_RECEIPT),
                     static_cast<int64_t>(rep.status));
    // Grant h2 stays live (1 page of client budget); no extra descriptor
    // is published so the 12-descriptor v2 ring covers all B2 legs.
#endif
    JARVIS_TEST_PASS();
}

void test_mm_usermgr_b2_death_donation_fold() {
#if CONFIG_MEM_MGR_SRV
    uint32_t pids[16] = {};
    JARVIS_ASSERT(mem_mgr_client_pids(pids, 16) >= 1);
    const uint32_t owner = pids[0];
    b2_clear_slots_keep_ring();
    const int64_t used0 = b2_used_pages(owner);
    sdf::MemRpc rep{};

    // Baseline client gift fold gives the current fold_gen.
    uint64_t r1 = b2_push_gift(owner, 0);
    JARVIS_ASSERT(r1 != 0);
    JARVIS_ASSERT(mem_call(sdf::MemRpcOp::ALLOC, owner, 1, 0, rep));
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sdf::MEM_ERR_OK),
                     static_cast<int64_t>(rep.status));
    const uint64_t h1 = rep.handle;
    JARVIS_ASSERT(mem_call_flags(sdf::MemRpcOp::FREE, owner, 1, h1, r1, 0,
                                 rep));
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sdf::MEM_ERR_OK),
                     static_cast<int64_t>(rep.status));
    const uint64_t gen1 = rep.arg;
    JARVIS_ASSERT(gen1 >= 1);

    // origin=1 death donation folds on provenance alone (no receipt):
    // drain_gifts() consumes it and bumps fold_gen once.
    const uint64_t dr = b2_push_gift(owner, 1);
    JARVIS_ASSERT(dr != 0);
    JARVIS_ASSERT(mem_call(sdf::MemRpcOp::ALLOC, owner, 1, 0, rep));
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sdf::MEM_ERR_OK),
                     static_cast<int64_t>(rep.status));
    const uint64_t h2 = rep.handle;
    JARVIS_ASSERT(mem_call_flags(sdf::MemRpcOp::FREE, owner, 1, h2, 0, 0,
                                 rep));
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sdf::MEM_ERR_NO_RECEIPT),
                     static_cast<int64_t>(rep.status));
    const uint64_t r2 = b2_push_gift(owner, 0);
    JARVIS_ASSERT(r2 != 0);
    JARVIS_ASSERT(mem_call_flags(sdf::MemRpcOp::FREE, owner, 1, h2, r2, 0,
                                 rep));
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sdf::MEM_ERR_OK),
                     static_cast<int64_t>(rep.status));
    // +1 for the provenance death donation, +1 for this client fold.
    JARVIS_ASSERT(rep.arg >= gen1 + 2);
    JARVIS_ASSERT_EQ(used0, b2_used_pages(owner));
#endif
    JARVIS_TEST_PASS();
}

void test_mm_usermgr_b2_pinned_no_state_change() {
#if CONFIG_MEM_MGR_SRV
    uint32_t pids[16] = {};
    JARVIS_ASSERT(mem_mgr_client_pids(pids, 16) >= 1);
    const uint32_t owner = pids[0];
    b2_clear_slots_keep_ring();
    const int64_t used0 = b2_used_pages(owner);
    sdf::MemRpc rep{};
    // MEM_FLAG_PINNED (2) -> pinned grant; FREE must deny with no state
    // change (grant, budget and gift remain live until UNPIN in B4).
    JARVIS_ASSERT(mem_call_flags(sdf::MemRpcOp::ALLOC, owner, 1, 0, 0, 2,
                                 rep));
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sdf::MEM_ERR_OK),
                     static_cast<int64_t>(rep.status));
    const uint64_t h = rep.handle;
    JARVIS_ASSERT(h != 0);
    const uint64_t receipt = b2_push_gift(owner, 0);
    JARVIS_ASSERT(receipt != 0);
    JARVIS_ASSERT(mem_call_flags(sdf::MemRpcOp::FREE, owner, 1, h, receipt,
                                 0, rep));
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sdf::MEM_ERR_PINNED),
                     static_cast<int64_t>(rep.status));
    JARVIS_ASSERT_EQ(used0 + 1, b2_used_pages(owner));
    // Repeat: still pinned, receipt and grant still live.
    JARVIS_ASSERT(mem_call_flags(sdf::MemRpcOp::FREE, owner, 1, h, receipt,
                                 0, rep));
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sdf::MEM_ERR_PINNED),
                     static_cast<int64_t>(rep.status));
    JARVIS_ASSERT_EQ(used0 + 1, b2_used_pages(owner));
#endif
    JARVIS_TEST_PASS();
}

void test_mm_usermgr_b2_snapshot_quiesce() {
#if CONFIG_MEM_MGR_SRV
    uint32_t pids[16] = {};
    JARVIS_ASSERT(mem_mgr_client_pids(pids, 16) >= 1);
    const uint32_t owner = pids[0];
    b2_clear_slots_keep_ring();
    sdf::MemRpc rep{};
    uint64_t r1 = b2_push_gift(owner, 0);
    JARVIS_ASSERT(r1 != 0);
    JARVIS_ASSERT(mem_call(sdf::MemRpcOp::ALLOC, owner, 1, 0, rep));
    const uint64_t h1 = rep.handle;
    JARVIS_ASSERT(mem_call_flags(sdf::MemRpcOp::FREE, owner, 1, h1, r1, 0,
                                 rep));
    JARVIS_ASSERT_FMT(rep.status == sdf::MEM_ERR_OK,
                      "snap_quiesce first fold status=%ld r1=%lx pending=%u",
                      static_cast<long>(rep.status), r1,
                      mem_mgr_return::pending_count());
    const uint64_t gen1 = rep.arg;

    // Mirror snapshot_restore()'s mandatory kernel quiesce (wired in
    // test_isolate.cpp): strong refs released and claim cells cleared while
    // the ring tail stays monotonic; a fresh gift is never ignored.
    b2_clear_slots_keep_ring();
    const uint32_t pending0 = mem_mgr_return::pending_count();
    const uint64_t r2 = b2_push_gift(owner, 0);
    JARVIS_ASSERT(r2 != 0 && r2 != r1);
    JARVIS_ASSERT_EQ(pending0 + 1U, mem_mgr_return::pending_count());
    JARVIS_ASSERT(mem_call(sdf::MemRpcOp::ALLOC, owner, 1, 0, rep));
    const uint64_t h2 = rep.handle;
    JARVIS_ASSERT(mem_call_flags(sdf::MemRpcOp::FREE, owner, 1, h2, r2, 0,
                                 rep));
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sdf::MEM_ERR_OK),
                     static_cast<int64_t>(rep.status));
    JARVIS_ASSERT(rep.arg > gen1);
#endif
    JARVIS_TEST_PASS();
}

/// @brief 4 unclaimed client gifts fill the PD table; the 5th descriptor
///        stalls the drain with one supervisor dry pulse and typed BUSY.
///        Self-cleaning: folds all 5 receipts afterwards so no parked
///        unclaimed entry or latched dry pulse leaks into later legs.
void test_mm_usermgr_b2_unclaimed_overflow_busy() {
#if CONFIG_MEM_MGR_SRV
    uint32_t pids[16] = {};
    JARVIS_ASSERT(mem_mgr_client_pids(pids, 16) >= 1);
    const uint32_t owner = pids[0];
    b2_clear_slots_keep_ring();
    uint64_t receipts[CONFIG_MEM_MGR_UNCLAIMED] = {};
    for (uint32_t i = 0; i < CONFIG_MEM_MGR_UNCLAIMED; ++i) {
        receipts[i] = b2_push_gift(owner, 0);
        JARVIS_ASSERT_FMT(receipts[i] != 0,
                          "overflow gift %u failed (pending=%u)", i,
                          mem_mgr_return::pending_count());
    }
    sdf::MemRpc rep{};
    JARVIS_ASSERT(mem_call(sdf::MemRpcOp::ALLOC, owner, 1, 0, rep));
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sdf::MEM_ERR_OK),
                     static_cast<int64_t>(rep.status));
    const uint64_t h = rep.handle;
    const uint64_t raw = b2_push_raw_client_gift(owner, h);
    JARVIS_ASSERT(raw != 0);
    // Next RPC drains the 5th descriptor -> dry pulse, cursor stalls.
    JARVIS_ASSERT(mem_call_flags(sdf::MemRpcOp::FREE, owner, 1, h,
                                 0xDEADBEEF0002ULL, 0, rep));
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sdf::MEM_ERR_BUSY),
                     static_cast<int64_t>(rep.status));
    // The stalled 5th receipt also yields BUSY (never parked).
    JARVIS_ASSERT(mem_call_flags(sdf::MemRpcOp::FREE, owner, 1, h, raw, 0,
                                 rep));
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sdf::MEM_ERR_BUSY),
                     static_cast<int64_t>(rep.status));
    // Cleanup: fold the 4 parked receipts (clears unclaimed + dry latch),
    // then fold the stalled 5th descriptor once the cursor resumes.
    for (uint32_t i = 0; i < CONFIG_MEM_MGR_UNCLAIMED; ++i) {
        JARVIS_ASSERT(mem_call(sdf::MemRpcOp::ALLOC, owner, 1, 0, rep));
        JARVIS_ASSERT_EQ(static_cast<int64_t>(sdf::MEM_ERR_OK),
                         static_cast<int64_t>(rep.status));
        JARVIS_ASSERT(mem_call_flags(sdf::MemRpcOp::FREE, owner, 1,
                                     rep.handle, receipts[i], 0, rep));
        JARVIS_ASSERT_FMT(rep.status == sdf::MEM_ERR_OK,
                          "overflow cleanup fold %u status=%ld receipt=%lx",
                          i, static_cast<long>(rep.status), receipts[i]);
    }
    JARVIS_ASSERT(mem_call(sdf::MemRpcOp::ALLOC, owner, 1, 0, rep));
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sdf::MEM_ERR_OK),
                     static_cast<int64_t>(rep.status));
    JARVIS_ASSERT(mem_call_flags(sdf::MemRpcOp::FREE, owner, 1, rep.handle,
                                 raw, 0, rep));
    JARVIS_ASSERT_EQ(static_cast<int64_t>(sdf::MEM_ERR_OK),
                     static_cast<int64_t>(rep.status));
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
    // #811 B2 legs run BEFORE Stage-A's 64-ALLOC grant-table drill.
    JARVIS_REGISTER_TEST_FLAGS(mm_usermgr_free_stage_a_deny,
                               kernel::test::TF_RELEASE);
    JARVIS_REGISTER_TEST_FLAGS(mm_usermgr_b2_client_gift_fold,
                               kernel::test::TF_RELEASE);
    JARVIS_REGISTER_TEST_FLAGS(mm_usermgr_b2_death_donation_fold,
                               kernel::test::TF_RELEASE);
    JARVIS_REGISTER_TEST_FLAGS(mm_usermgr_b2_pinned_no_state_change,
                               kernel::test::TF_RELEASE);
    JARVIS_REGISTER_TEST_FLAGS(mm_usermgr_b2_snapshot_quiesce,
                               kernel::test::TF_RELEASE);
    JARVIS_REGISTER_TEST_FLAGS(mm_usermgr_b2_unclaimed_overflow_busy,
                               kernel::test::TF_RELEASE);
    // #811 C1 coordinated production-prerequisite pins (before Stage-A's
    // 64-ALLOC grant-table drill so the grant table has headroom).
    JARVIS_REGISTER_TEST_FLAGS(mm_usermgr_ring_epoch_resync,
                               kernel::test::TF_RELEASE);
    JARVIS_REGISTER_TEST_FLAGS(mm_usermgr_drain_ack_slot_reuse,
                               kernel::test::TF_RELEASE);
    // Stage-A legs (issue #803).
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
    JARVIS_REGISTER_TEST_FLAGS(mm_usermgr_alloc_no_pmm_delta,
                               kernel::test::TF_RELEASE);
    JARVIS_REGISTER_TEST_FLAGS(mm_usermgr_no_brk,
                               kernel::test::TF_RELEASE);
    // #811 B1 (Q-4=B) kernel reclaim transport legs.
    JARVIS_REGISTER_TEST_FLAGS(mm_usermgr_untyped_return_install,
                               kernel::test::TF_RELEASE);
    JARVIS_REGISTER_TEST_FLAGS(mm_usermgr_untyped_return_deny,
                               kernel::test::TF_RELEASE);
    JARVIS_REGISTER_TEST_FLAGS(mm_usermgr_return_slot_full,
                               kernel::test::TF_RELEASE);
    JARVIS_REGISTER_TEST_FLAGS(mm_usermgr_snapshot_quiesce,
                               kernel::test::TF_RELEASE);
    JARVIS_REGISTER_TEST_FLAGS(mm_usermgr_abi_surface,
                               kernel::test::TF_RELEASE);
}
