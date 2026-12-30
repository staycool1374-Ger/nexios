#pragma once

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

/// @file pd_registry.hpp
/// @brief PD/SDF role-state registry (issue #476 S1): PID/epoch/tombstone/
///        service table + generalized per-role/per-cap SDF publication
///        records (slot/generation/tag/kind/phys/size/pages/vector/bdf/
///        msix) + test snapshot/reset helpers.
///
/// Locking contract: all mutation/publication and multi-field reads run
/// under a short IrqGuard + LockRank::Leaf section (g_pd_state_lock).  The
/// lock never spans PMM/cap allocation, IPC, Scheduler::find_task, or
/// reschedule: callers snapshot records under the lock and release before
/// performing any such work.

#include <types.hpp>
#include <kernel/nexios_config.h>
#include <kernel/task/boot_sdf.hpp>

namespace kernel {
namespace pd_registry {

/// @brief One published cap record for a role slot.
struct CapRecord {
    int slot = -1;            ///< CNode slot (or -1 when unpublished)
    uint32_t gen = 0;         ///< CNode generation for BIND conveyance
    uint8_t tag = 0;          ///< sdf::CapTag value
    uint8_t kind = 0;         ///< sdf::CapKind value
    uint16_t rsvd = 0;        ///< reserved (zero)
    uint64_t addr = 0;        ///< MMIO/FRAME base or SHM/DMA_REGION phys
    uint64_t size = 0;        ///< byte size (MMIO/FRAME/SHM/DMA_REGION)
    uint64_t pages = 0;       ///< minted page count (SHM/DMA_REGION)
    uint32_t vector = 0;      ///< IRQ vector / MSI-X entry
    uint32_t pci_bdf = 0;     ///< packed PCI BDF for MSIX caps
    uint32_t msix_entry = 0;  ///< MSI-X table entry index
};

/// @brief Row cap bound (== CONFIG_DRIVER_PD_MAX_CAPS) / storage bound.
inline constexpr uint64_t kMaxCapsPerRole = sdf::kMaxCapsPerRole;
inline constexpr uint64_t kMaxStoredCapsPerRole = sdf::kMaxStoredCapsPerRole;
/// @brief Tombstone table capacity (dead-owner records per epoch).
inline constexpr uint64_t kMaxTombstones = 16;

/// @brief Dead-owner tombstone record.
struct Tombstone {
    uint32_t owner_id = 0;
    uint32_t owner_gen = 0;
};

/// @brief Test-isolation snapshot of all role/service state.
struct Snapshot {
    uint64_t role_pids[sdf::kPdRoleCount] = {};
    uint64_t vfs_srv_pid = 0;
    uint64_t iocd_pid = 0;
    uint32_t epoch = 1;
    uint64_t tombstone_count = 0;
    Tombstone tombstones[kMaxTombstones] = {};
    uint8_t keyboard_owned = 0;
    uint64_t cap_counts[sdf::kPdRoleCount] = {};
    CapRecord caps[sdf::kPdRoleCount][kMaxStoredCapsPerRole] = {};
};

/// @name Role PID cells
/// @{
/// @brief Record the PID of a PD role (all PdRole values are tracked).
void set_role_pid(sdf::PdRole role, uint64_t pid) noexcept;
/// @brief Read the recorded PID (0 when unset/out of range).
uint64_t role_pid(sdf::PdRole role) noexcept;
/// @brief True when the role's PD resolves to a live (non-TERMINATED/
///        non-REAPED) task.  Resolves Scheduler::find_task outside the
///        registry lock.
bool role_alive(sdf::PdRole role) noexcept;
/// @}

/// @name Epoch and tombstone state
/// @{
/// @brief Proxy epoch (bumped on restart / snapshot reset / boot table).
uint32_t epoch() noexcept;
/// @brief Bump the epoch and purge tombstones (restart path).
void bump_epoch() noexcept;
/// @brief Teardown hook: latch a dead owner's id+generation (lock-free).
void note_dead_owner(uint32_t owner_id, uint32_t owner_gen) noexcept;
/// @brief Number of live tombstone records (diagnostic).
uint64_t tombstone_count() noexcept;
/// @}

/// @name Service table (iocd compatibility cell + keyboard routing flag)
/// @{
/// @brief Record the IOCD daemon PID.
void set_iocd_pid(uint64_t pid) noexcept;
/// @brief Read the IOCD PID (0 when unset).
uint64_t iocd_pid() noexcept;
/// @brief Keyboard ownership routing flag (legacy iocd compatibility).
void set_keyboard_owned(bool owned) noexcept;
/// @brief Read the keyboard ownership routing flag.
bool keyboard_owned() noexcept;
/// @}

/// @name SDF per-role/per-cap publication records
/// @{
/// @brief Clear every published record for @p role (compose/rebind start).
void clear_role_caps(sdf::PdRole role) noexcept;
/// @brief Publish the fully-composed record set for @p role (all-or-
///        nothing: called only after every cap minted/installed).
/// @return true when published; false on invalid args (fail closed).
bool publish_role_caps(sdf::PdRole role, const CapRecord *caps,
                       uint64_t count) noexcept;
/// @brief Snapshot cap @p idx of @p role.
bool get_role_cap(sdf::PdRole role, uint64_t idx, CapRecord &out) noexcept;
/// @brief Published cap count for @p role (0 when cleared/unpublished).
uint64_t role_cap_count(sdf::PdRole role) noexcept;
/// @brief Find the first published cap of @p role carrying @p tag.
bool find_role_cap_by_tag(sdf::PdRole role, sdf::CapTag tag,
                          uint64_t &idx_out, CapRecord &out) noexcept;
/// @brief First published SHM cap backing store for @p role (compat
///        sdf_shm_tx_phys surface: generalized over all roles).
bool get_role_shm(sdf::PdRole role, uint64_t &phys_out,
                  uint64_t &pages_out) noexcept;
/// @brief Published SHM cap matching @p tag for @p role.
bool get_role_shm_by_tag(sdf::PdRole role, sdf::CapTag tag,
                         uint64_t &phys_out, uint64_t &pages_out,
                         uint64_t &size_out) noexcept;
/// @brief Published DMA_REGION/frame record at slot @p idx for @p role
///        (compat sdf_role_frame surface).
bool get_role_frame(sdf::PdRole role, uint64_t idx, uint64_t &phys_out,
                    uint64_t &pages_out) noexcept;
/// @}

/// @name Test-isolation snapshot/reset helpers
/// @{
/// @brief Capture all role/service/cap state under IrqGuard+Leaf lock.
Snapshot capture_snapshot() noexcept;
/// @brief Restore a captured snapshot (including VFS_SRV/iocd PID cells,
///        keyboard ownership, epoch/tombstones and cap records).
void restore_snapshot(const Snapshot &snap) noexcept;
/// @brief Reset all role/service/cap state to boot defaults.
void reset_for_test() noexcept;
/// @}

} // namespace pd_registry
} // namespace kernel
