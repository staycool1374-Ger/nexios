/// @file kernel/memory/mem_mgr_return.cpp
/// @brief Mem-mgr reclaim transport (#811, Q-4=B): static return-slot
///        registry, handover-origin provenance, and kernel writes to the
///        `MemMapPage` v2 gift tail.  Every operation is reclaim-path safe:
///        no allocation, no PMM call, no logging, no blocking.
#include <kernel/memory/mem_mgr_return.hpp>

#include <kernel/cap/cap.hpp>
#include <kernel/cap/untyped.hpp>
#include <kernel/memory/untyped_handover.hpp>
#include <kernel/sync/spinlock.hpp>
#include <kernel/sync/spinlock_guard.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>

namespace kernel::mem_mgr_return {
namespace {

/// @brief Unranked leaf lock: taken only under the caller's IrqGuard or
///        syscall task context, never holds another lock while acquired
///        (INV-811-1/2 order).  Invisible to the rank-order diagnostic.
sync::SpinLock g_ring_lock{};
sdf::MemMapPage *g_map_page = nullptr;
uint64_t g_seq = 0;
uint32_t g_drained_tail = 0;
bool g_doorbell_pending = false;

struct SlotRec {
    uint64_t receipt = 0;
    uint64_t handle = 0;
    uint32_t origin = 0;
    uint32_t gift_index = 0;
};
SlotRec g_slots[CONFIG_MEM_MGR_RETURN_SLOTS] = {};

/// @brief Strong reference to a donated Untyped until PD drain (INV-811-1).
struct DonationRef {
    cap::UntypedMem *obj = nullptr;
    uint64_t handle = 0;
    uint16_t gen = 0;
    uint32_t gift_index = 0;
};
DonationRef g_donations[CONFIG_MEM_MGR_DONATION_RING] = {};

/// @brief Self-claim cell keyed by (TCB pointer, generation) so a split
///        removal path donates at most once per TCB generation.  Bounded
///        16-entry ring: generations are monotonic, so evicting the oldest
///        cell can never revive an older generation (INV-811-2(b)).
struct ClaimRec {
    TaskControlBlock *task = nullptr;
    uint32_t generation = 0;
};
constexpr uint32_t kClaimRing = 16;
ClaimRec g_claims[kClaimRing] = {};
uint32_t g_claim_cursor = 0;

/// @brief Bounded ancestor walk: true iff @p obj's physical range lies
///        inside a boot-handover region (design §3.3 provenance).
bool is_handover_origin(const cap::UntypedMem &obj) noexcept {
    if (obj.phys == 0 || obj.size == 0 ||
        obj.size > static_cast<size_t>(~static_cast<uint64_t>(0) - obj.phys)) {
        return false;
    }
    const uint64_t end = obj.phys + static_cast<uint64_t>(obj.size);
    const uint32_t runs = untyped_handover::status().runs_total;
    const uint32_t limit =
        runs < CONFIG_MEM_HANDOVER_MAX_RUNS ? runs : CONFIG_MEM_HANDOVER_MAX_RUNS;
    for (uint32_t i = 0; i < limit; ++i) {
        const auto *run = untyped_handover::region(i);
        if (run == nullptr || run->pages == 0) {
            continue;
        }
        const uint64_t base = run->phys;
        const uint64_t top = base + run->pages * arch::PAGE_SIZE;
        if (obj.phys >= base && end <= top) {
            return true;
        }
    }
    return false;
}

/// @brief True iff @p handle is already present in an active receipt slot,
///        strong-ref donation or published (undrained) v2 descriptor.
bool is_duplicate_handle(uint64_t handle) noexcept {
    for (const auto &slot : g_slots) {
        if (slot.receipt != 0 && slot.handle == handle) {
            return true;
        }
    }
    for (const auto &ref : g_donations) {
        if (ref.obj != nullptr && ref.handle == handle) {
            return true;
        }
    }
    sdf::MemMapPage *page = g_map_page;
    if (page != nullptr) {
        const uint32_t count =
            __atomic_load_n(&page->gift_count, __ATOMIC_ACQUIRE);
        if (count > sdf::kMemMapPageGiftCap) {
            return true;
        }
        const uint32_t tail =
            __atomic_load_n(&page->gift_tail, __ATOMIC_ACQUIRE);
        const uint32_t base = tail >= count ? tail - count : 0;
        for (uint32_t i = 0; i < count; ++i) {
            if (page->gifts[(base + i) %
                            sdf::kMemMapPageGiftCap]
                    .handle == handle) {
                return true;
            }
        }
    }
    return false;
}

/// @brief Reserve one receipt slot and publish one v2 descriptor (lock held).
Status install_gift_locked(uint64_t handle, cap::CNode &cspace,
                           cap::UntypedMem &obj, uint32_t origin,
                           uint32_t client_id, uint64_t &receipt_out) noexcept {
    sdf::MemMapPage *page = g_map_page;
    if (page == nullptr) {
        return Status::STALE;
    }
    const uint32_t count =
        __atomic_load_n(&page->gift_count, __ATOMIC_ACQUIRE);
    if (count >= sdf::kMemMapPageGiftCap) {
        return Status::SLOT_FULL;
    }
    uint32_t idx = CONFIG_MEM_MGR_RETURN_SLOTS;
    for (uint32_t i = 0; i < CONFIG_MEM_MGR_RETURN_SLOTS; ++i) {
        if (g_slots[i].receipt == 0) {
            idx = i;
            break;
        }
    }
    if (idx >= CONFIG_MEM_MGR_RETURN_SLOTS) {
        return Status::SLOT_FULL;
    }
    if (!is_handover_origin(obj) || is_duplicate_handle(handle)) {
        return Status::NOT_OWNED;
    }
    const uint16_t gen =
        static_cast<uint16_t>(cspace.slot_gen(cap::handle_slot(handle)));
    const uint64_t receipt = pack_receipt(idx, ++g_seq, gen);
    const uint32_t gift_index = page->gift_tail;
    g_slots[idx].receipt = receipt;
    g_slots[idx].handle = handle;
    g_slots[idx].origin = origin;
    g_slots[idx].gift_index = gift_index;
    sdf::MemGiftDesc &desc =
        page->gifts[gift_index % sdf::kMemMapPageGiftCap];
    desc.receipt = receipt;
    desc.handle = handle;
    desc.origin = origin;
    desc.client_id = client_id;
    __atomic_store_n(&page->gift_tail, gift_index + 1U,
                     __ATOMIC_RELEASE);
    __atomic_store_n(&page->gift_count, count + 1U, __ATOMIC_RELEASE);
    __atomic_store_n(&g_doorbell_pending, true, __ATOMIC_RELEASE);
    receipt_out = receipt;
    return Status::OK;
}

/// @brief Self-claim per TCB generation under g_ring_lock (lock held).
bool claim_death_locked(TaskControlBlock &dead) noexcept {
    for (const auto &cell : g_claims) {
        if (cell.task == &dead && cell.generation == dead.generation) {
            return false;
        }
    }
    ClaimRec &cell = g_claims[g_claim_cursor % kClaimRing];
    cell.task = &dead;
    cell.generation = dead.generation;
    ++g_claim_cursor;
    return true;
}

} // namespace

void init(sdf::MemMapPage *page, cap::CNode *manager_cspace) noexcept {
    (void)manager_cspace; // B2 uses the manager CSpace for receipt folding.
    SpinLockGuard guard(g_ring_lock);
    g_map_page = page;
}

Status install_gift(cap::CNode &cspace, uint64_t handle, cap::UntypedMem &obj,
                    uint32_t origin, uint32_t client_id,
                    uint64_t &receipt_out) noexcept {
    KernelObject *found = cap::lookup(&cspace, handle, cap::CapType::Untyped,
                                      cap::CapRights::WRITE);
    if (found == nullptr || found != static_cast<KernelObject *>(&obj)) {
        return Status::BAD_HANDLE;
    }
    SpinLockGuard guard(g_ring_lock);
    const Status st = install_gift_locked(handle, cspace, obj, origin,
                                          client_id, receipt_out);
    if (st == Status::OK && origin == 1U) {
        for (auto &ref : g_donations) {
            if (ref.obj == nullptr && obj.acquire()) {
                ref.obj = &obj;
                ref.handle = handle;
                ref.gen = static_cast<uint16_t>(
                    cspace.slot_gen(cap::handle_slot(handle)));
                ref.gift_index = g_map_page != nullptr
                                     ? __atomic_load_n(
                                           &g_map_page->gift_tail,
                                           __ATOMIC_ACQUIRE) - 1U
                                     : 0U;
                break;
            }
        }
    }
    return st;
}

void flush_doorbell() noexcept {
    if (!__atomic_load_n(&g_doorbell_pending, __ATOMIC_ACQUIRE)) {
        return;
    }
    auto *mem_mgr = Scheduler::find_task(sdf::mem_mgr_srv::get_pid());
    if (mem_mgr == nullptr || mem_mgr->magic != TaskControlBlock::TCB_MAGIC ||
        mem_mgr->state == TaskState::TERMINATED ||
        mem_mgr->state == TaskState::REAPED) {
        return;
    }
    __atomic_store_n(&g_doorbell_pending, false, __ATOMIC_RELEASE);
    mem_mgr->notify.notify(sdf::kMemMgrDoorbellPulse);
}

Status donate_on_death(TaskControlBlock &dead) noexcept {
    cap::CNode *space = dead.get_cspace();
    if (space == nullptr) {
        return Status::OK;
    }
    Status worst = Status::OK;
    {
        SpinLockGuard guard(g_ring_lock);
        if (!claim_death_locked(dead)) {
            return Status::OK;
        }
        for (uint32_t i = 0; i < CONFIG_CSLOT_COUNT; ++i) {
            auto *obj = space->peek(i, cap::CapType::Untyped);
            if (obj == nullptr) {
                continue;
            }
            auto *ut = static_cast<cap::UntypedMem *>(obj);
            const uint64_t handle = cap::encode_user_handle(
                space->cspace_id, static_cast<int>(i), space->slot_gen(i));
            if (!is_handover_origin(*ut) || is_duplicate_handle(handle)) {
                continue;
            }
            uint64_t receipt = 0;
            Status st = install_gift_locked(
                handle, *space, *ut, 1U, static_cast<uint32_t>(dead.id),
                receipt);
            if (st == Status::SLOT_FULL) {
                worst = Status::SLOT_FULL;
                break;
            }
            if (st == Status::OK) {
                for (auto &ref : g_donations) {
                    if (ref.obj == nullptr && ut->acquire()) {
                        ref.obj = ut;
                        ref.handle = handle;
                        ref.gen =
                            static_cast<uint16_t>(space->slot_gen(i));
                        ref.gift_index = g_map_page != nullptr
                                             ? __atomic_load_n(
                                                   &g_map_page->gift_tail,
                                                   __ATOMIC_ACQUIRE) - 1U
                                             : 0U;
                        break;
                    }
                }
            }
        }
    }
    flush_doorbell();
    return worst;
}

uint32_t pending_count() noexcept {
    SpinLockGuard guard(g_ring_lock);
    sdf::MemMapPage *page = g_map_page;
    if (page == nullptr) {
        return 0;
    }
    return __atomic_load_n(&page->gift_count, __ATOMIC_ACQUIRE);
}

void release_through(uint32_t cursor) noexcept {
    SpinLockGuard guard(g_ring_lock);
    sdf::MemMapPage *page = g_map_page;
    if (page == nullptr) {
        return;
    }
    const uint32_t tail =
        __atomic_load_n(&page->gift_tail, __ATOMIC_ACQUIRE);
    const uint32_t upto = cursor < tail ? cursor : tail;
    if (upto <= g_drained_tail) {
        return;
    }
    const uint32_t acked = upto - g_drained_tail;
    g_drained_tail = upto;
    for (auto &slot : g_slots) {
        if (slot.receipt != 0 && slot.gift_index < upto) {
            slot = SlotRec{};
        }
    }
    for (auto &ref : g_donations) {
        if (ref.obj != nullptr && ref.gift_index < upto) {
            ref.obj->release();
            ref = DonationRef{};
        }
    }
    const uint32_t count =
        __atomic_load_n(&page->gift_count, __ATOMIC_ACQUIRE);
    __atomic_store_n(&page->gift_count,
                     count > acked ? count - acked : 0U,
                     __ATOMIC_RELEASE);
}

void snapshot_reset() noexcept {
    SpinLockGuard guard(g_ring_lock);
    for (auto &slot : g_slots) {
        slot = SlotRec{};
    }
    for (auto &ref : g_donations) {
        if (ref.obj != nullptr) {
            ref.obj->release();
        }
        ref = DonationRef{};
    }
    g_seq = 0;
    g_drained_tail = 0;
    g_claim_cursor = 0;
    for (auto &cell : g_claims) {
        cell = ClaimRec{};
    }
    __atomic_store_n(&g_doorbell_pending, false, __ATOMIC_RELEASE);
    if (g_map_page != nullptr) {
        // gift_head is the monotonic ring epoch: the PD detects a rewind
        // behind its cursor by an epoch change, including 0->1.
        const uint32_t epoch =
            __atomic_load_n(&g_map_page->gift_head, __ATOMIC_ACQUIRE);
        __atomic_store_n(&g_map_page->gift_head, epoch + 1U,
                         __ATOMIC_RELEASE);
        __atomic_store_n(&g_map_page->gift_tail, 0U, __ATOMIC_RELEASE);
        __atomic_store_n(&g_map_page->gift_count, 0U, __ATOMIC_RELEASE);
    }
}

} // namespace kernel::mem_mgr_return
