/// @file kernel/memory/mem_mgr_return.hpp
/// @brief Mem-mgr reclaim transport (#811, Q-4=B): static receipt slot
///        registry, packed receipts, provenance walk and `MemMapPage` v2
///        gift-ring writes.  Static storage only; no heap, ever.
#pragma once

#include <kernel/task/boot_sdf.hpp>
#include <types.hpp>

namespace kernel {

struct TaskControlBlock;
namespace cap {
class CNode;
class UntypedMem;
} // namespace cap

namespace mem_mgr_return {

/// @brief Typed reclaim result (design §3.3 / §8.3 gate 5).
enum class Status : uint8_t {
    OK = 0,
    NOT_OWNED = 1,
    BAD_HANDLE = 2,
    SLOT_FULL = 3,
    STALE = 4,
};

/// @brief Pack a receipt as `slot:8 | seq:40 | gen:16` (design §3.3).
constexpr uint64_t pack_receipt(uint32_t slot, uint64_t seq,
                                uint16_t gen) noexcept {
    return (static_cast<uint64_t>(slot & 0xFFu)) |
           ((seq & 0xFFFFFFFFFFULL) << 8) |
           (static_cast<uint64_t>(gen) << 48);
}

/// @brief Unpack a receipt into its three bounded fields.
inline void unpack_receipt(uint64_t receipt, uint32_t &slot, uint64_t &seq,
                           uint16_t &gen) noexcept {
    slot = static_cast<uint32_t>(receipt & 0xFFu);
    seq = (receipt >> 8) & 0xFFFFFFFFFFULL;
    gen = static_cast<uint16_t>(receipt >> 48);
}

/// @brief Bind the v2 map page and manager CSpace inside composition's
///        IrqGuard; idempotent, no allocation.
void init(sdf::MemMapPage *page, cap::CNode *manager_cspace) noexcept;

/// @brief Install one handover-origin gift from @p obj into the v2 ring,
///        publish with RELEASE on gift_tail and arm the doorbell.
/// @return OK, BAD_HANDLE, NOT_OWNED or SLOT_FULL (frames retained).
Status install_gift(cap::CNode &cspace, uint64_t handle, cap::UntypedMem &obj,
                    uint32_t origin, uint32_t client_id,
                    uint64_t &receipt_out) noexcept;

/// @brief Pulse the armed doorbell via the manager TCB's sync::Notify
///        (safe in task and IRQ-off contexts; no IPC queue item).
void flush_doorbell() noexcept;

/// @brief Self-claiming death donation for @p dead (one hook in
///        latch_task_death); ring-full retains frames with SLOT_FULL.
Status donate_on_death(TaskControlBlock &dead) noexcept;

/// @brief Count of undrained descriptors in the v2 ring.
uint32_t pending_count() noexcept;

/// @brief PD drain-ack (composed SYS_NOTIFY badge, reason 9): release
///        receipt slots and strong refs for all descriptors below @p cursor,
///        and advance the drained head clamped to gift_tail. Fail-closed.
void release_through(uint32_t cursor) noexcept;

/// @brief Release all strong refs and reset ring counters (test isolate).
///        Bumps gift_head by exactly one as the monotonic ring epoch.
void snapshot_reset() noexcept;

} // namespace mem_mgr_return
} // namespace kernel
