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

/// @file driver_pds.cpp
/// @brief Driver PD role client (issue #48 / #476 S1): role state lives
///        in pd_registry; BIND_CAP conveys tagged multi-cap descriptors;
///        RPC helpers/legacy exports preserved for existing callers.

#include <kernel/ipc/driver_client.hpp>
#include <kernel/ipc/ipc.hpp>
#include <kernel/ipc/pd_registry.hpp>
#include <kernel/ipc/serial_client.hpp>
#include <kernel/log/console_client.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/task/boot_sdf.hpp>
#include <kernel/time/timer_srv.hpp>
#include <kernel/cap/cap.hpp>
#include <kernel/cap/cap_types.hpp>
#include <logger.hpp>

namespace kernel {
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
    if (count == 0 || count > sdf::kMaxCapsPerRole) {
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
