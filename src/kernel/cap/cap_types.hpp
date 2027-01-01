/*
 * NexIOS RTOS — Capability-Based Access Control (CSpace)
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

/// @file cap_types.hpp
/// @brief CSpace capability type, rights and slot definitions (ROADMAP 0.4.1).

#pragma once

#include <types.hpp>
#include <kernel/nexios_config.h>
#include <kernel/memory/kernel_object.hpp>

namespace kernel::cap {

/// @brief Capability target types (F1 object model, issue #554).
///        Null = empty slot; Task/Endpoint/Frame/CNode are live targets.
///        TCB is the schedulable object split from Task as the join/thread
///        authority (spec §4.1).  Carvable fixed-size kinds: Frame, TCB,
///        VSpace, PageTable, Notification, SchedContext.  Endpoint, CNode,
///        Mmio, Irq, IoMmuDma, Msix, Wdog, Untyped, Task and Null are NOT
///        retype targets (MemPool-resident or authority-only).
enum class CapType : uint8_t {
    Null = 0,
    Task = 1,
    Endpoint = 2,
    Frame = 3,
    CNode = 4,
    Untyped = 5, ///< retype target (ROADMAP 0.4.1 item 3)
    Mmio = 6,    ///< MMIO BAR range (v0.4.2, issue #3)
    Irq = 7,     ///< hardware IRQ vector (v0.4.2, issue #2)
    IoMmuDma = 8, ///< IOMMU DMA protection domain (v0.4.2, issue #4)
    Msix = 9,     ///< per-vector MSI-X entry on a PCI device (v0.4.2, issue #10)
    Wdog = 10,    ///< cross-task watchdog arm/kick authority (issue #277)
    TCB = 11,     ///< schedulable object (F1 #554; split from Task)
    VSpace = 12,  ///< address-space root (F1 #554; wired at F5 as VSPACE_MAP, syscall 102)
    PageTable = 13, ///< page-table page (F1 #554; wired at F5 as VSPACE_MAP, syscall 102)
    Notification = 14, ///< sync notification object (F1 #554; §8.1/§5 work)
    SchedContext = 15, ///< scheduling context (F1 #554; M13 #190)
};

/// @brief Last valid capability type (F1 append point for CapType).
constexpr CapType kCapTypeLast = CapType::SchedContext;

/// @brief True when @p raw_value names a live CapType (syscall boundary
///        gate: rejects truncated out-of-range values before the enum
///        cast, issue #554).
constexpr bool cap_type_valid(uint64_t raw_value) noexcept {
    return raw_value <= kernel::to_underlying(kCapTypeLast);
}

static_assert(kernel::to_underlying(CapType::TCB) == 11,
              "CapType::TCB ABI value moved");
static_assert(kernel::to_underlying(CapType::VSpace) == 12,
              "CapType::VSpace ABI value moved");
static_assert(kernel::to_underlying(CapType::PageTable) == 13,
              "CapType::PageTable ABI value moved");
static_assert(kernel::to_underlying(CapType::Notification) == 14,
              "CapType::Notification ABI value moved");
static_assert(kernel::to_underlying(CapType::SchedContext) == 15,
              "CapType::SchedContext ABI value moved");

/// @brief Rights bitmap, checked by the operation that consumes the cap.
///        Scoped enum (issue #348-D): combine with |  test with &, strip
///        with & ~.  Convert at u32 boundaries via kernel::to_underlying.
enum class CapRights : uint32_t {
    NONE = 0,         ///< no rights.
    READ = 1u << 0,   ///< endpoint recv / frame read-mapping
    WRITE = 1u << 1,  ///< endpoint send / frame write-mapping
    GRANT = 1u << 2,  ///< may grant (copy into another CSpace)
    COPY = 1u << 3,   ///< may copy (duplicate into own CSpace)
    SHARE = 1u << 4,  ///< may spawn a thread sharing the target's address
                      ///< space (issue #52; Task caps only — checked by
                      ///< SYS_THREAD_CREATE, never implied by WRITE)
};

/// @brief Bitwise-or for capability rights.
[[nodiscard]] constexpr CapRights operator|(CapRights lhs,
                                            CapRights rhs) noexcept {
    return static_cast<CapRights>(kernel::to_underlying(lhs) |
                                  kernel::to_underlying(rhs));
}
/// @brief Bitwise-and for capability rights (test/mask).
[[nodiscard]] constexpr CapRights operator&(CapRights lhs,
                                            CapRights rhs) noexcept {
    return static_cast<CapRights>(kernel::to_underlying(lhs) &
                                  kernel::to_underlying(rhs));
}
/// @brief Bitwise-not for capability rights (mask-out).
[[nodiscard]] constexpr CapRights operator~(CapRights rhs) noexcept {
    return static_cast<CapRights>(~kernel::to_underlying(rhs));
}
/// @brief Or-assign for capability rights.
inline constexpr CapRights &operator|=(CapRights &lhs, CapRights rhs) noexcept {
    lhs = lhs | rhs;
    return lhs;
}
/// @brief And-assign for capability rights.
inline constexpr CapRights &operator&=(CapRights &lhs, CapRights rhs) noexcept {
    lhs = lhs & rhs;
    return lhs;
}

static_assert(kernel::to_underlying(CapRights::READ) == 1u,
              "rights bit positions are ABI");
static_assert(kernel::to_underlying(CapRights::COPY) == 8u,
              "rights bit positions are ABI");
static_assert(kernel::to_underlying(CapRights::SHARE) == 16u,
              "rights bit positions are ABI");

/// @brief Bits allocated to the cspace id in a capability handle.
constexpr uint32_t CAP_HANDLE_IDBITS = 8;

/// @brief Bits allocated to the slot index in a capability handle.
///        Derived from CONFIG_CSLOT_COUNT (power of two preferred).
constexpr uint32_t cap_slot_bits() noexcept {
    uint32_t bits = 0;
    uint32_t slots = static_cast<uint32_t>(CONFIG_CSLOT_COUNT);
    while ((1u << bits) < slots)
        ++bits;
    return bits;
}

constexpr uint32_t CAP_SLOT_BITS = cap_slot_bits();
constexpr uint32_t CAP_SLOT_MASK = (1u << CAP_SLOT_BITS) - 1u;

/// @brief One slot in a CNode: a strong reference (acquire()) to the target.
struct CSlot {
    KernelObject *obj = nullptr; ///< target; null when unoccupied
    CapType type = CapType::Null;
    CapRights rights = CapRights::NONE;
    uint32_t gen = 0; ///< slot generation; stale-handle detection
    bool occupied = false;
};

/// @brief Encodes a capability handle from its fields.
///        Layout: [gen : (IDBITS+SLOTBITS)] [cspace_id : IDBITS]
///                [slot_index : SLOTBITS]
constexpr uint64_t encode_handle(uint32_t cspace_id, uint32_t slot_index,
                                 uint32_t gen) noexcept {
    constexpr uint32_t shift = CAP_HANDLE_IDBITS + CAP_SLOT_BITS;
    return (static_cast<uint64_t>(gen) << shift) |
           (static_cast<uint64_t>(cspace_id & 0xFFu) << CAP_SLOT_BITS) |
           (static_cast<uint64_t>(slot_index) & CAP_SLOT_MASK);
}

/// @brief Extracts the slot index from a capability handle.
constexpr uint32_t handle_slot(uint64_t handle) noexcept {
    return static_cast<uint32_t>(handle & CAP_SLOT_MASK);
}

/// @brief Extracts the cspace id from a capability handle.
constexpr uint32_t handle_cspace(uint64_t handle) noexcept {
    return static_cast<uint32_t>((handle >> CAP_SLOT_BITS) & 0xFFu);
}

/// @brief Extracts the generation from a capability handle.
constexpr uint32_t handle_gen(uint64_t handle) noexcept {
    return static_cast<uint32_t>(handle >> (CAP_HANDLE_IDBITS + CAP_SLOT_BITS));
}

/// @brief Builds the user-facing handle for a freshly installed slot
///        (issue #266): an opaque 64-bit value directly usable with lookup/
///        revoke, never a raw slot index.  Centralizes the -1 failure
///        encoding so all syscall producers share one rule.  An inline
///        function (not a macro): the failure path stays visible and typed,
///        with no double evaluation of arguments.
inline uint64_t encode_user_handle(uint32_t cspace_id, int idx,
                                   uint32_t gen) noexcept {
    if (idx < 0)
        return static_cast<uint64_t>(-1);
    return encode_handle(cspace_id, static_cast<uint32_t>(idx), gen);
}

/// @brief True if the slot index fits this CNode's table.
constexpr bool slot_index_valid(uint32_t idx) noexcept {
    return idx < static_cast<uint32_t>(CONFIG_CSLOT_COUNT);
}
enum MemReturnError : uint64_t { // #811 UNTYPED_RETURN sentinels (§8.3 gate 5)
    MEM_RETURN_OK = 0, MEM_RETURN_NOT_OWNED = ~1ULL,
    MEM_RETURN_BAD_HANDLE = ~2ULL, MEM_RETURN_SLOT_FULL = ~3ULL,
};

} // namespace kernel::cap
