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

/// @file pd_registry.cpp
/// @brief PD/SDF role-state registry implementation (issue #476 S1).

#include <kernel/ipc/pd_registry.hpp>
#include <kernel/ipc/iocd_client.hpp>
#include <kernel/arch/hal/irq_guard.hpp>
#include <kernel/sync/irq_spinlock_guard.hpp>
#include <kernel/sync/spinlock.hpp>
#include <kernel/sync/spinlock_order.hpp>
#include <kernel/task/scheduler.hpp>

#if CONFIG_VFS_SRV
namespace kernel {
namespace vfs_srv {
void set_vfs_srv_pid(uint64_t pid);
uint64_t get_vfs_srv_pid();
} // namespace vfs_srv
} // namespace kernel
#endif

namespace kernel {
namespace pd_registry {

namespace {

/// @brief PD/SDF role-state lock (issue #476 S0 contract): LockRank::Leaf.
///        Critical sections are bounded field/table publication only —
///        never PMM/cap allocation, IPC, find_task, or reschedule.
sync::SpinLock g_pd_state_lock{sync::LockRank::Leaf};

uint64_t g_role_pids[sdf::kPdRoleCount] = {};
uint32_t g_epoch = 1;
Tombstone g_tombstones[kMaxTombstones] = {};
uint64_t g_tombstone_count = 0;
uint64_t g_iocd_pid = 0;
bool g_keyboard_owned = false;
uint64_t g_cap_counts[sdf::kPdRoleCount] = {};
CapRecord g_caps[sdf::kPdRoleCount][kMaxCapsPerRole] = {};

bool role_index_valid(sdf::PdRole role) noexcept {
    return static_cast<uint64_t>(role) < sdf::kPdRoleCount;
}

uint64_t role_index(sdf::PdRole role) noexcept {
    return static_cast<uint64_t>(role);
}

} // namespace

void set_role_pid(sdf::PdRole role, uint64_t pid) noexcept {
    if (!role_index_valid(role)) {
        return;
    }
#if CONFIG_VFS_SRV
    if (role == sdf::PdRole::VFS_SRV) {
        vfs_srv::set_vfs_srv_pid(pid);
        return;
    }
#endif
    sync::IrqSpinLockGuard guard(g_pd_state_lock);
    __atomic_store_n(&g_role_pids[role_index(role)], pid, __ATOMIC_RELAXED);
}

uint64_t role_pid(sdf::PdRole role) noexcept {
    if (!role_index_valid(role)) {
        return 0;
    }
#if CONFIG_VFS_SRV
    if (role == sdf::PdRole::VFS_SRV) {
        return vfs_srv::get_vfs_srv_pid();
    }
#endif
    sync::IrqSpinLockGuard guard(g_pd_state_lock);
    return __atomic_load_n(&g_role_pids[role_index(role)], __ATOMIC_RELAXED);
}

bool role_alive(sdf::PdRole role) noexcept {
    const uint64_t pid = role_pid(role);
    if (pid == 0) {
        return false;
    }
    auto *srv = Scheduler::find_task(pid);
    if (srv == nullptr) {
        return false;
    }
    return srv->state != TaskState::TERMINATED &&
           srv->state != TaskState::REAPED;
}

uint32_t epoch() noexcept {
    sync::IrqSpinLockGuard guard(g_pd_state_lock);
    return __atomic_load_n(&g_epoch, __ATOMIC_RELAXED);
}

void bump_epoch() noexcept {
    sync::IrqSpinLockGuard guard(g_pd_state_lock);
    __atomic_fetch_add(&g_epoch, 1U, __ATOMIC_RELAXED);
    __atomic_store_n(&g_tombstone_count, 0, __ATOMIC_RELAXED);
}

void note_dead_owner(uint32_t owner_id, uint32_t owner_gen) noexcept {
    sync::IrqSpinLockGuard guard(g_pd_state_lock);
    const uint64_t count =
        __atomic_load_n(&g_tombstone_count, __ATOMIC_RELAXED);
    if (count >= kMaxTombstones) {
        return; // bounded residual drop (documented, <= table size)
    }
    g_tombstones[count].owner_id = owner_id;
    g_tombstones[count].owner_gen = owner_gen;
    __atomic_store_n(&g_tombstone_count, count + 1, __ATOMIC_RELAXED);
}

uint64_t tombstone_count() noexcept {
    sync::IrqSpinLockGuard guard(g_pd_state_lock);
    return __atomic_load_n(&g_tombstone_count, __ATOMIC_RELAXED);
}

void set_iocd_pid(uint64_t pid) noexcept {
    sync::IrqSpinLockGuard guard(g_pd_state_lock);
    __atomic_store_n(&g_iocd_pid, pid, __ATOMIC_RELAXED);
}

uint64_t iocd_pid() noexcept {
    sync::IrqSpinLockGuard guard(g_pd_state_lock);
    return __atomic_load_n(&g_iocd_pid, __ATOMIC_RELAXED);
}

void set_keyboard_owned(bool owned) noexcept {
    sync::IrqSpinLockGuard guard(g_pd_state_lock);
    __atomic_store_n(&g_keyboard_owned, owned, __ATOMIC_RELEASE);
}

bool keyboard_owned() noexcept {
    sync::IrqSpinLockGuard guard(g_pd_state_lock);
    return __atomic_load_n(&g_keyboard_owned, __ATOMIC_ACQUIRE);
}

void clear_role_caps(sdf::PdRole role) noexcept {
    if (!role_index_valid(role)) {
        return;
    }
    sync::IrqSpinLockGuard guard(g_pd_state_lock);
    const uint64_t r = role_index(role);
    g_cap_counts[r] = 0;
    for (uint64_t i = 0; i < kMaxCapsPerRole; ++i) {
        g_caps[r][i] = CapRecord{};
    }
}

bool publish_role_caps(sdf::PdRole role, const CapRecord *caps,
                       uint64_t count) noexcept {
    if (!role_index_valid(role)) {
        return false;
    }
    if (count > kMaxCapsPerRole || (count != 0 && caps == nullptr)) {
        return false;
    }
    sync::IrqSpinLockGuard guard(g_pd_state_lock);
    const uint64_t r = role_index(role);
    for (uint64_t i = 0; i < kMaxCapsPerRole; ++i) {
        g_caps[r][i] = (i < count) ? caps[i] : CapRecord{};
    }
    g_cap_counts[r] = count;
    return true;
}

bool get_role_cap(sdf::PdRole role, uint64_t idx, CapRecord &out) noexcept {
    if (!role_index_valid(role) || idx >= kMaxCapsPerRole) {
        return false;
    }
    sync::IrqSpinLockGuard guard(g_pd_state_lock);
    const uint64_t r = role_index(role);
    if (idx >= g_cap_counts[r]) {
        return false;
    }
    if (g_caps[r][idx].slot < 0) {
        return false;
    }
    out = g_caps[r][idx];
    return true;
}

uint64_t role_cap_count(sdf::PdRole role) noexcept {
    if (!role_index_valid(role)) {
        return 0;
    }
    sync::IrqSpinLockGuard guard(g_pd_state_lock);
    return g_cap_counts[role_index(role)];
}

bool find_role_cap_by_tag(sdf::PdRole role, sdf::CapTag tag,
                          uint64_t &idx_out, CapRecord &out) noexcept {
    if (!role_index_valid(role)) {
        return false;
    }
    sync::IrqSpinLockGuard guard(g_pd_state_lock);
    const uint64_t r = role_index(role);
    const uint8_t want = static_cast<uint8_t>(tag);
    for (uint64_t i = 0; i < g_cap_counts[r] && i < kMaxCapsPerRole; ++i) {
        if (g_caps[r][i].slot >= 0 && g_caps[r][i].tag == want) {
            idx_out = i;
            out = g_caps[r][i];
            return true;
        }
    }
    return false;
}

bool get_role_shm(sdf::PdRole role, uint64_t &phys_out,
                  uint64_t &pages_out) noexcept {
    if (!role_index_valid(role)) {
        return false;
    }
    sync::IrqSpinLockGuard guard(g_pd_state_lock);
    const uint64_t r = role_index(role);
    for (uint64_t i = 0; i < g_cap_counts[r] && i < kMaxCapsPerRole; ++i) {
        const CapRecord &rec = g_caps[r][i];
        if (rec.slot >= 0 && rec.kind ==
                                 static_cast<uint8_t>(sdf::CapKind::SHM) &&
            rec.addr != 0 && rec.pages != 0) {
            phys_out = rec.addr;
            pages_out = rec.pages;
            return true;
        }
    }
    return false;
}

bool get_role_shm_by_tag(sdf::PdRole role, sdf::CapTag tag,
                         uint64_t &phys_out, uint64_t &pages_out,
                         uint64_t &size_out) noexcept {
    if (!role_index_valid(role)) {
        return false;
    }
    sync::IrqSpinLockGuard guard(g_pd_state_lock);
    const uint64_t r = role_index(role);
    const uint8_t want = static_cast<uint8_t>(tag);
    for (uint64_t i = 0; i < g_cap_counts[r] && i < kMaxCapsPerRole; ++i) {
        const CapRecord &rec = g_caps[r][i];
        if (rec.slot >= 0 &&
            rec.kind == static_cast<uint8_t>(sdf::CapKind::SHM) &&
            rec.tag == want && rec.addr != 0 && rec.pages != 0) {
            phys_out = rec.addr;
            pages_out = rec.pages;
            size_out = rec.size;
            return true;
        }
    }
    return false;
}

bool get_role_frame(sdf::PdRole role, uint64_t idx, uint64_t &phys_out,
                    uint64_t &pages_out) noexcept {
    if (!role_index_valid(role) || idx >= kMaxCapsPerRole) {
        return false;
    }
    sync::IrqSpinLockGuard guard(g_pd_state_lock);
    const uint64_t r = role_index(role);
    if (idx >= g_cap_counts[r]) {
        return false;
    }
    const CapRecord &rec = g_caps[r][idx];
    if (rec.slot < 0 ||
        rec.kind != static_cast<uint8_t>(sdf::CapKind::DMA_REGION) ||
        rec.addr == 0 || rec.pages == 0) {
        return false;
    }
    phys_out = rec.addr;
    pages_out = rec.pages;
    return true;
}

Snapshot capture_snapshot() noexcept {
    Snapshot snap{};
    sync::IrqSpinLockGuard guard(g_pd_state_lock);
    snap.epoch = __atomic_load_n(&g_epoch, __ATOMIC_RELAXED);
    snap.tombstone_count =
        __atomic_load_n(&g_tombstone_count, __ATOMIC_RELAXED);
    for (uint64_t i = 0; i < kMaxTombstones; ++i) {
        snap.tombstones[i] = g_tombstones[i];
    }
    snap.iocd_pid = __atomic_load_n(&g_iocd_pid, __ATOMIC_RELAXED);
    snap.keyboard_owned =
        __atomic_load_n(&g_keyboard_owned, __ATOMIC_ACQUIRE) ? 1 : 0;
    for (uint64_t r = 0; r < sdf::kPdRoleCount; ++r) {
        snap.role_pids[r] =
            __atomic_load_n(&g_role_pids[r], __ATOMIC_RELAXED);
        snap.cap_counts[r] = g_cap_counts[r];
        for (uint64_t i = 0; i < kMaxCapsPerRole; ++i) {
            snap.caps[r][i] = g_caps[r][i];
        }
    }
    // Issue #476 S4: always capture the VFS_SRV PID cell (ON forwards to
    // the #517 proxy cell; OFF reads the registry cell directly — never via
    // role_pid(), which would re-enter the non-recursive g_pd_state_lock).
#if CONFIG_VFS_SRV
    snap.vfs_srv_pid = vfs_srv::get_vfs_srv_pid();
#else
    snap.vfs_srv_pid =
        __atomic_load_n(&g_role_pids[role_index(sdf::PdRole::VFS_SRV)],
                        __ATOMIC_RELAXED);
#endif
    return snap;
}

void restore_snapshot(const Snapshot &snap) noexcept {
    {
        sync::IrqSpinLockGuard guard(g_pd_state_lock);
        __atomic_store_n(&g_epoch, snap.epoch, __ATOMIC_RELAXED);
        const uint64_t count =
            (snap.tombstone_count > kMaxTombstones)
                ? kMaxTombstones
                : snap.tombstone_count;
        __atomic_store_n(&g_tombstone_count, count, __ATOMIC_RELAXED);
        for (uint64_t i = 0; i < kMaxTombstones; ++i) {
            g_tombstones[i] = snap.tombstones[i];
        }
        __atomic_store_n(&g_iocd_pid, snap.iocd_pid, __ATOMIC_RELAXED);
        __atomic_store_n(&g_keyboard_owned, snap.keyboard_owned != 0,
                         __ATOMIC_RELEASE);
        for (uint64_t r = 0; r < sdf::kPdRoleCount; ++r) {
            __atomic_store_n(&g_role_pids[r], snap.role_pids[r],
                             __ATOMIC_RELAXED);
            const uint64_t cc =
                (snap.cap_counts[r] > kMaxCapsPerRole)
                    ? kMaxCapsPerRole
                    : snap.cap_counts[r];
            g_cap_counts[r] = cc;
            for (uint64_t i = 0; i < kMaxCapsPerRole; ++i) {
                g_caps[r][i] = snap.caps[r][i];
            }
        }
    }
    // Issue #476 S4: restore the VFS_SRV PID cell (ON via the #517
    // proxy setter; OFF via the registry role cell).
    set_role_pid(sdf::PdRole::VFS_SRV, snap.vfs_srv_pid);
}

void reset_for_test() noexcept {
    Snapshot snap{};
    snap.epoch = 1;
    restore_snapshot(snap);
}

} // namespace pd_registry

namespace iocd {

void set_iocd_pid(uint64_t pid) { pd_registry::set_iocd_pid(pid); }

uint64_t get_iocd_pid() { return pd_registry::iocd_pid(); }

bool is_iocd_task() {
    auto *cur = Scheduler::current_task();
    return cur != nullptr && cur->id == pd_registry::iocd_pid();
}

bool is_keyboard_owned() { return pd_registry::keyboard_owned(); }

void set_keyboard_owned(bool owned) {
    pd_registry::set_keyboard_owned(owned);
}

} // namespace iocd
} // namespace kernel
