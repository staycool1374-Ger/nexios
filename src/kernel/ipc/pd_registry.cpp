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
#include <kernel/ipc/driver_client.hpp>
#include <kernel/ipc/ipc.hpp>
#include <kernel/ipc/serial_client.hpp>
#include <kernel/log/console_client.hpp>
#include <kernel/task/boot_sdf.hpp>
#include <kernel/task/task.hpp>
#include <kernel/time/timer_srv.hpp>
#include <kernel/cap/cap.hpp>
#include <kernel/cap/cap_types.hpp>
#include <kernel/arch/hal/irq_guard.hpp>
#include <kernel/arch/hal/io.hpp>
#include <kernel/arch/cpu_context.hpp>
#include <kernel/sync/irq_spinlock_guard.hpp>
#include <kernel/sync/spinlock.hpp>
#include <kernel/sync/spinlock_order.hpp>
#include <kernel/task/scheduler.hpp>
#include <logger.hpp>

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
CapRecord g_caps[sdf::kPdRoleCount][kMaxStoredCapsPerRole] = {};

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
    sync::IrqSpinLockGuard guard(g_pd_state_lock);
    __atomic_store_n(&g_role_pids[role_index(role)], pid, __ATOMIC_RELAXED);
}

uint64_t role_pid(sdf::PdRole role) noexcept {
    if (!role_index_valid(role)) {
        return 0;
    }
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
    for (uint64_t i = 0; i < kMaxStoredCapsPerRole; ++i) {
        g_caps[r][i] = CapRecord{};
    }
}

bool publish_role_caps(sdf::PdRole role, const CapRecord *caps,
                       uint64_t count) noexcept {
    if (!role_index_valid(role)) {
        return false;
    }
    if (count > kMaxStoredCapsPerRole || (count != 0 && caps == nullptr)) {
        return false;
    }
    sync::IrqSpinLockGuard guard(g_pd_state_lock);
    const uint64_t r = role_index(role);
    for (uint64_t i = 0; i < kMaxStoredCapsPerRole; ++i) {
        g_caps[r][i] = (i < count) ? caps[i] : CapRecord{};
    }
    g_cap_counts[r] = count;
    return true;
}

bool get_role_cap(sdf::PdRole role, uint64_t idx, CapRecord &out) noexcept {
    if (!role_index_valid(role) || idx >= kMaxStoredCapsPerRole) {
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
    for (uint64_t i = 0; i < g_cap_counts[r] &&
                        i < kMaxStoredCapsPerRole;
         ++i) {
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
    for (uint64_t i = 0; i < g_cap_counts[r] &&
                        i < kMaxStoredCapsPerRole;
         ++i) {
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
    for (uint64_t i = 0; i < g_cap_counts[r] &&
                        i < kMaxStoredCapsPerRole;
         ++i) {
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
    if (!role_index_valid(role) || idx >= kMaxStoredCapsPerRole) {
        return false;
    }
    sync::IrqSpinLockGuard guard(g_pd_state_lock);
    const uint64_t r = role_index(role);
    if (idx >= g_cap_counts[r]) {
        return false;
    }
    const CapRecord &rec = g_caps[r][idx];
    const bool frame_ok =
        rec.kind == static_cast<uint8_t>(sdf::CapKind::DMA_REGION) ||
        rec.kind == static_cast<uint8_t>(sdf::CapKind::FRAME);
    if (rec.slot < 0 || !frame_ok || rec.addr == 0 || rec.pages == 0) {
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
        for (uint64_t i = 0; i < kMaxStoredCapsPerRole; ++i) {
            snap.caps[r][i] = g_caps[r][i];
        }
    }
    // #476 S5-A: VFS_SRV lives directly in g_role_pids (no proxy forward).
    snap.vfs_srv_pid =
        __atomic_load_n(&g_role_pids[role_index(sdf::PdRole::VFS_SRV)],
                        __ATOMIC_RELAXED);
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
                (snap.cap_counts[r] > kMaxStoredCapsPerRole)
                    ? kMaxStoredCapsPerRole
                    : snap.cap_counts[r];
            g_cap_counts[r] = cc;
            for (uint64_t i = 0; i < kMaxStoredCapsPerRole; ++i) {
                g_caps[r][i] = snap.caps[r][i];
            }
        }
    }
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
namespace driver_client {
namespace {

bool send_rpc_desc(sdf::PdRole role, uint64_t pid, const DriverCapDesc &desc,
                   uint32_t owner_id, uint32_t owner_gen) {
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return false;
    }
    Message msg{};
    msg.type = static_cast<uint64_t>(DrvOp::BIND_CAP);
    msg.priority = cur->priority;
    __builtin_memcpy(msg.data, &desc, sizeof(desc));
    msg.data_size = sizeof(desc);
    Message raw{};
    if (!IPC::send_sync_bounded(pid, msg, raw, kRpcGuardTicks)) {
        return false;
    }
    if (raw.data_size < sizeof(DriverRpc)) {
        return false;
    }
    DriverRpc reply{};
    __builtin_memcpy(&reply, raw.data, sizeof(reply));
    if (raw.sender_id != pid || reply.epoch != pd_registry::epoch() ||
        reply.owner_id != owner_id || reply.owner_gen != owner_gen ||
        reply.status != 0) {
        return false;
    }
    (void)role;
    return true;
}

} // namespace

void set_pd_pid(sdf::PdRole role, uint64_t pid) {
    pd_registry::set_role_pid(role, pid);
}

uint64_t get_pd_pid(sdf::PdRole role) {
    return pd_registry::role_pid(role);
}

bool pd_alive(sdf::PdRole role) {
    return pd_registry::role_alive(role);
}

namespace {
uint64_t s_pd_wake_sent = 0;
uint64_t s_pd_wake_failed = 0;
} // namespace

bool wake_allowed() noexcept {
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return false;
    }
    if (!arch::interrupts_enabled()) {
        return false;
    }
    if (kernel::isr_nesting_own() != 0) {
        return false;
    }
    if (Scheduler::scheduler_lock_held()) {
        return false;
    }
    if (sync::spinlock_held_by_current_count() != 0) {
        return false;
    }
    return true;
}

bool pd_wake(sdf::PdRole role) noexcept {
    if (!wake_allowed()) {
        __atomic_fetch_add(&s_pd_wake_failed, 1ULL, __ATOMIC_RELAXED);
        return false;
    }
    const uint64_t pid = get_pd_pid(role);
    if (pid == 0 || !pd_alive(role)) {
        __atomic_fetch_add(&s_pd_wake_failed, 1ULL, __ATOMIC_RELAXED);
        return false;
    }
    auto *srv = Scheduler::find_task(pid);
    if (srv == nullptr || !TaskControlBlock::is_valid(srv) ||
        srv->state == TaskState::TERMINATED ||
        srv->state == TaskState::REAPED) {
        __atomic_fetch_add(&s_pd_wake_failed, 1ULL, __ATOMIC_RELAXED);
        return false;
    }
    auto *cur = Scheduler::current_task();
    Message msg{};
    msg.type = driver_client::kPdWakeMessage;
    uint64_t prio = cur != nullptr ? cur->priority : 0;
    if (prio >= IPC_PRIORITY_LEVELS) {
        prio = IPC_PRIORITY_LEVELS - 1;
    }
    msg.priority = prio;
    msg.data_size = 0;
    if (!IPC::send(pid, msg, IpcFlags::NONBLOCK)) {
        __atomic_fetch_add(&s_pd_wake_failed, 1ULL, __ATOMIC_RELAXED);
        return false;
    }
    __atomic_fetch_add(&s_pd_wake_sent, 1ULL, __ATOMIC_RELAXED);
    return true;
}

uint64_t wake_sent() noexcept {
    return __atomic_load_n(&s_pd_wake_sent, __ATOMIC_RELAXED);
}

uint64_t wake_failed() noexcept {
    return __atomic_load_n(&s_pd_wake_failed, __ATOMIC_RELAXED);
}

uint32_t pd_epoch() { return pd_registry::epoch(); }

void pd_bump_epoch() { pd_registry::bump_epoch(); }

void pd_on_restart(sdf::PdRole role, uint64_t pid) {
    pd_registry::set_role_pid(role, pid);
    pd_registry::bump_epoch();
}

void pd_note_dead_owner(uint32_t owner_id, uint32_t owner_gen) {
    pd_registry::note_dead_owner(owner_id, owner_gen);
}

bool pd_rpc(sdf::PdRole role, const DriverRpc &req, DriverRpc &reply) {
    const uint64_t pid = get_pd_pid(role);
    if (pid == 0 || !pd_alive(role)) {
        return false;
    }
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return false;
    }
    Message msg{};
    msg.type = static_cast<uint64_t>(req.op);
    msg.priority = cur->priority;
    __builtin_memcpy(msg.data, &req, sizeof(req));
    msg.data_size = sizeof(req);
    Message raw{};
    if (!IPC::send_sync_bounded(pid, msg, raw, kRpcGuardTicks)) {
        return false;
    }
    if (raw.data_size != sizeof(reply)) {
        return false;
    }
    __builtin_memcpy(&reply, raw.data, sizeof(reply));
    if (raw.sender_id != pid || reply.epoch != pd_registry::epoch() ||
        reply.owner_id != req.owner_id ||
        reply.owner_gen != req.owner_gen) {
        return false;
    }
    return true;
}

bool pd_bind_caps(sdf::PdRole role) {
    const uint64_t pid = get_pd_pid(role);
    if (pid == 0 || !pd_alive(role)) {
        return false;
    }
    auto *srv = Scheduler::find_task(pid);
    if (srv == nullptr) {
        return false;
    }
    auto *space = srv->get_cspace();
    if (space == nullptr) {
        return false;
    }
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return false;
    }
    const uint64_t count = pd_registry::role_cap_count(role);
    if (count == 0 || count > sdf::kMaxStoredCapsPerRole) {
        return false;
    }
    const uint32_t epoch = pd_registry::epoch();
    for (uint64_t i = 0; i < count; ++i) {
        pd_registry::CapRecord rec{};
        if (!pd_registry::get_role_cap(role, i, rec) || rec.slot < 0) {
            return false;
        }
        DriverCapDesc desc{};
        desc.op = static_cast<uint8_t>(DrvOp::BIND_CAP);
        desc.index = static_cast<uint8_t>(i);
        desc.tag = rec.tag;
        desc.kind = rec.kind;
        desc.vector = static_cast<uint16_t>(
            rec.vector > 0xFFFFUL ? 0xFFFFUL : rec.vector);
        desc.rsvd = 0;
        desc.epoch = epoch;
        desc.owner_id = static_cast<uint32_t>(cur->id);
        desc.owner_gen = cur->generation;
        desc.pci_bdf = rec.pci_bdf;
        desc.msix_entry = static_cast<uint16_t>(
            rec.msix_entry > 0xFFFFUL ? 0xFFFFUL : rec.msix_entry);
        desc.rsvd2 = 0;
        desc.handle = cap::encode_user_handle(space->cspace_id, rec.slot,
                                              rec.gen);
        desc.phys = rec.addr;
        desc.size = rec.size;
        if (!send_rpc_desc(role, pid, desc, desc.owner_id, desc.owner_gen)) {
            return false;
        }
    }
    return true;
}

bool pd_bind(sdf::PdRole role) { return pd_bind_caps(role); }

bool pd_bind_rtc() {
    const uint64_t pid = get_pd_pid(sdf::PdRole::RTC);
    if (pid == 0 || !pd_alive(sdf::PdRole::RTC)) {
        return false;
    }
    auto *srv = Scheduler::find_task(pid);
    if (srv == nullptr) {
        return false;
    }
    auto *space = srv->get_cspace();
    if (space == nullptr) {
        return false;
    }
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return false;
    }
    if (!pd_bind_caps(sdf::PdRole::RTC)) {
        return false;
    }
    sdf::CapSpec specs[sdf::kMaxCapsPerRole] = {};
    const uint64_t count = sdf::sdf_row(sdf::PdRole::RTC, specs);
    if (count < 1) {
        return false;
    }
    (void)specs;
    int slot = -1;
    uint32_t cap_gen = 0;
    if (!sdf::sdf_role_cap(sdf::PdRole::RTC, 0, slot, cap_gen)) {
        return false;
    }
    uint64_t server_pid = 0;
#if CONFIG_TIMER_SRV
    server_pid = kernel::time::timer_srv::get_timer_srv_pid();
#endif
    DriverRpc req{};
    req.op = static_cast<uint8_t>(DrvOp::BIND);
    req.owner_id = static_cast<uint32_t>(cur->id);
    req.owner_gen = cur->generation;
    req.epoch = pd_registry::epoch();
    req.flags = static_cast<uint8_t>(count);
    req.arg0 = cap::encode_user_handle(space->cspace_id, slot, cap_gen);
    req.arg1 = server_pid;
    req.arg2 = 2; // timer wire version (mirrors kSrvWireVersion)
    DriverRpc reply{};
    return pd_rpc(sdf::PdRole::RTC, req, reply) && reply.status == 0;
}

bool pd_rtc_push_epoch() {
#if CONFIG_DRIVER_PD_RTC
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return false;
    }
    DriverRpc req{};
    req.op = static_cast<uint8_t>(DrvOp::RTC_EPOCH);
    req.owner_id = static_cast<uint32_t>(cur->id);
    req.owner_gen = cur->generation;
    req.epoch = pd_registry::epoch();
    DriverRpc reply{};
    return pd_rpc(sdf::PdRole::RTC, req, reply) && reply.status == 0;
#else
    return false;
#endif
}

bool pd_bind_shm(sdf::PdRole role) {
    const uint64_t pid = get_pd_pid(role);
    if (pid == 0 || !pd_alive(role)) {
        return false;
    }
    auto *srv = Scheduler::find_task(pid);
    if (srv == nullptr) {
        return false;
    }
    auto *space = srv->get_cspace();
    if (space == nullptr) {
        return false;
    }
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return false;
    }
    sdf::CapSpec specs[sdf::kMaxCapsPerRole] = {};
    const uint64_t count = sdf::sdf_row(role, specs);
    if (count < 2 || specs[1].kind != sdf::CapKind::SHM) {
        return false;
    }
    uint64_t pages = 0;
    uint64_t phys = 0;
    if (!sdf::sdf_shm_tx_phys(role, phys, pages) || phys == 0 ||
        pages == 0) {
        return false;
    }
    int slot = -1;
    uint32_t cap_gen = 0;
    if (!sdf::sdf_role_cap(role, 1, slot, cap_gen)) {
        return false;
    }
    DriverRpc req{};
    req.op = static_cast<uint8_t>(DrvOp::MAP_SHM);
    req.owner_id = static_cast<uint32_t>(cur->id);
    req.owner_gen = cur->generation;
    req.epoch = pd_registry::epoch();
    req.arg0 = cap::encode_user_handle(space->cspace_id, slot, cap_gen);
    req.arg1 = pages;
    req.arg2 = sdf::kSerialTxRingElemSize;
    DriverRpc reply{};
    if (!pd_rpc(role, req, reply)) {
        return false;
    }
    return reply.status == 0 && reply.arg0 == 1;
}

#if CONFIG_SERIAL_TX_SHM
bool serial_tx_write(const char *data, uint64_t len) {
    return serial_client::tx_write(data, len);
}

uint64_t serial_tx_dropped() { return serial_client::tx_dropped(); }

uint64_t shm_epoch_rejects() {
    return serial_client::shm_epoch_rejects() +
           console_client::shm_epoch_rejects();
}

bool serial_tx_test_hold(bool hold) {
    return serial_client::tx_test_hold(hold);
}

uint64_t serial_tx_test_phys() { return serial_client::tx_test_phys(); }
#endif // CONFIG_SERIAL_TX_SHM

#if CONFIG_DRIVER_PD_FB
// Console PD compatibility surface (#476 S2): the full tagged BIND_CAP /
// ring / status / capture client lives in kernel::console_client
// (console_tx.cpp); these exports preserve the kernel test / driver
// wrappers without any fixed-index or Framebuffer assumption.
bool pd_bind_console() {
    return kernel::console_client::ensure_bound();
}

uint64_t console_write(const char *data, uint64_t len) {
    if (data == nullptr || len == 0) {
        return 0;
    }
    return kernel::console_client::ring_write(data, len);
}

bool console_status(ConsoleStatus &out) {
    kernel::console_client::Status st{};
    if (!kernel::console_client::status(st)) {
        return false;
    }
    out.rendered_cells = st.rendered_cells;
    out.pass_max_cells = st.pass_max_cells;
    out.passes = st.passes;
    out.rejected = st.rejected;
    out.dropped_full = st.dropped_full;
    out.mode_w = st.mode_w;
    out.mode_h = st.mode_h;
    out.pitch = st.pitch;
    out.bpp = st.bpp;
    out.cols = st.cols;
    out.rows = st.rows;
    out.cursor_row = st.cursor_row;
    out.scanout_mapped = st.scanout_mapped ? 1 : 0;
    out.status_mapped = st.status_mapped ? 1 : 0;
    out.ring_mapped = st.ring_mapped ? 1 : 0;
    return true;
}

bool console_test_hold(bool hold) {
    return kernel::console_client::test_hold(hold);
}

uint64_t console_test_ring_phys() {
    return kernel::console_client::test_ring_phys();
}

bool console_test_pump() {
    return kernel::console_client::test_pump();
}
#endif // CONFIG_DRIVER_PD_FB

} // namespace driver_client

} // namespace kernel
