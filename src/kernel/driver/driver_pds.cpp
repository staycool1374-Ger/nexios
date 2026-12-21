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

#include <kernel/driver/driver_pds.hpp>
#include <kernel/ipc/ipc.hpp>
#include <kernel/ipc/pd_registry.hpp>
#include <kernel/ipc/serial_client.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/task/boot_sdf.hpp>
#include <kernel/time/timer_srv.hpp>
#include <kernel/cap/cap.hpp>
#include <kernel/cap/cap_types.hpp>
#include <kernel/memory/address.hpp>
#include <kernel/ipc/shm_ring.hpp>
#include <logger.hpp>
#include <services/terminal/framebuffer.hpp>

namespace kernel {
namespace driver_pds {
namespace {

[[maybe_unused]] uint64_t g_console_epoch_rejects = 0;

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
           __atomic_load_n(&g_console_epoch_rejects, __ATOMIC_RELAXED);
}

bool serial_tx_test_hold(bool hold) {
    return serial_client::tx_test_hold(hold);
}

uint64_t serial_tx_test_phys() { return serial_client::tx_test_phys(); }
#endif // CONFIG_SERIAL_TX_SHM

#if CONFIG_DRIVER_PD_FB
namespace {

uint64_t g_con_ring_phys = 0;
uint64_t g_con_ring_pages = 0;
uint64_t g_con_status_phys = 0;
uint64_t g_con_status_pages = 0;
uint32_t g_con_epoch = 0;
bool g_con_bound = false;
uint64_t g_con_dropped = 0;
uint64_t g_con_bound_epoch = 0;

bool console_resolve() {
    if (g_con_bound && g_con_epoch == pd_epoch()) {
        return true;
    }
    g_con_bound = false;
    g_con_ring_phys = 0;
    g_con_status_phys = 0;
    uint64_t rphys = 0;
    uint64_t rpages = 0;
    if (!sdf::sdf_shm_tx_phys(sdf::PdRole::FB, rphys, rpages) ||
        rphys == 0 || rpages == 0) {
        return false;
    }
    g_con_ring_phys = rphys;
    g_con_ring_pages = rpages;
    auto *hdr = reinterpret_cast<shm::SharedRingHeader *>(
        kernel::HHDM_OFFSET + rphys);
    if (!shm::shm_ring_valid(hdr)) {
        g_con_ring_phys = 0;
        return false;
    }
    g_con_epoch = pd_epoch();
    g_con_bound_epoch = shm::shm_ring_epoch(hdr);
    g_con_bound = true;
    return true;
}

} // namespace

bool pd_bind_console() {
    if (!sdf::pd_owns_device(sdf::PdRole::FB)) {
        return false;
    }
    const uint64_t pid = get_pd_pid(sdf::PdRole::FB);
    if (pid == 0 || !pd_alive(sdf::PdRole::FB)) {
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
    const uint64_t count = sdf::sdf_row(sdf::PdRole::FB, specs);
    if (count < 3 || specs[0].kind != sdf::CapKind::SHM ||
        specs[1].kind != sdf::CapKind::DMA_REGION) {
        return false;
    }
    const bool ram = service::Framebuffer::scanout_ram_backed();
    const sdf::CapKind chunk_kind =
        ram ? sdf::CapKind::FRAME : sdf::CapKind::MMIO;
    if (!service::Framebuffer::available() ||
        service::Framebuffer::scanout_phys() == 0) {
        return false;
    }
    const uint32_t epoch = pd_epoch();
    {
        const uint64_t phys0 = service::Framebuffer::scanout_phys();
        const uint64_t chunk =
            ram ? sdf::kConsoleFrameChunk : sdf::kConsoleMmioChunk;
        for (uint64_t i = 2; i < count; ++i) {
            const bool shape_ok =
                specs[i].kind == chunk_kind &&
                specs[i].addr == phys0 + (i - 2) * chunk &&
                specs[i].size != 0 && specs[i].size <= chunk;
            if (!shape_ok) {
                return false;
            }
        }
        for (uint64_t i = 2; i < count; ++i) {
            int slot = -1;
            uint32_t gen = 0;
            if (!sdf::sdf_role_cap(sdf::PdRole::FB, i, slot, gen)) {
                Logger::warn("console bind: role_cap(%lu) failed",
                             (unsigned long)i);
                return false;
            }
            DriverRpc req{};
            req.op = static_cast<uint8_t>(ram ? DrvOp::BIND_FRAME
                                              : DrvOp::BIND);
            req.flags = static_cast<uint8_t>(i - 2);
            req.owner_id = static_cast<uint32_t>(cur->id);
            req.owner_gen = cur->generation;
            req.epoch = epoch;
            req.arg0 = cap::encode_user_handle(space->cspace_id, slot, gen);
            req.arg1 = specs[i].addr;
            req.arg2 = specs[i].size;
            DriverRpc reply{};
            if (!pd_rpc(sdf::PdRole::FB, req, reply) || reply.status != 0 ||
                reply.arg0 != 1) {
                Logger::warn("console bind: BIND[%lu] st=%d",
                             (unsigned long)i, (int)reply.status);
                return false;
            }
        }
        service::FramebufferInfo info = service::Framebuffer::info();
        DriverRpc mode{};
        mode.op = static_cast<uint8_t>(DrvOp::CONSOLE_MODE);
        mode.flags = info.bpp;
        mode.owner_id = static_cast<uint32_t>(cur->id);
        mode.owner_gen = cur->generation;
        mode.epoch = epoch;
        mode.arg0 = info.pitch;
        mode.arg1 = info.width;
        mode.arg2 = info.height;
        DriverRpc mreply{};
        if (!pd_rpc(sdf::PdRole::FB, mode, mreply) || mreply.status != 0 ||
            mreply.arg0 != 1) {
            Logger::warn("console bind: MODE st=%d arg0=%lu",
                         (int)mreply.status,
                         (unsigned long)mreply.arg0);
            return false;
        }
    }
    uint64_t rphys = 0;
    uint64_t rpages = 0;
    if (!sdf::sdf_shm_tx_phys(sdf::PdRole::FB, rphys, rpages) || rphys == 0 ||
        rpages < 2) {
        return false;
    }
    int slot0 = -1;
    uint32_t gen0 = 0;
    if (!sdf::sdf_role_cap(sdf::PdRole::FB, 0, slot0, gen0)) {
        return false;
    }
    DriverRpc shm{};
    shm.op = static_cast<uint8_t>(DrvOp::MAP_SHM);
    shm.owner_id = static_cast<uint32_t>(cur->id);
    shm.owner_gen = cur->generation;
    shm.epoch = epoch;
    shm.arg0 = cap::encode_user_handle(space->cspace_id, slot0, gen0);
    shm.arg1 = rpages;
    shm.arg2 = sdf::kSerialTxRingElemSize;
    DriverRpc shm_reply{};
    if (!pd_rpc(sdf::PdRole::FB, shm, shm_reply) || shm_reply.status != 0 ||
        shm_reply.arg0 != 1) {
        Logger::warn("console bind: MAP_SHM st=%d",
                     (int)shm_reply.status);
        return false;
    }
    uint64_t sphys = 0;
    uint64_t spages = 0;
    if (!sdf::sdf_role_frame(sdf::PdRole::FB, 1, sphys, spages) ||
        sphys == 0 || spages == 0) {
        return false;
    }
    int slot1 = -1;
    uint32_t gen1 = 0;
    if (!sdf::sdf_role_cap(sdf::PdRole::FB, 1, slot1, gen1)) {
        return false;
    }
    DriverRpc st{};
    st.op = static_cast<uint8_t>(DrvOp::MAP_STATUS);
    st.owner_id = static_cast<uint32_t>(cur->id);
    st.owner_gen = cur->generation;
    st.epoch = epoch;
    st.arg0 = cap::encode_user_handle(space->cspace_id, slot1, gen1);
    st.arg1 = spages;
    DriverRpc st_reply{};
    if (!pd_rpc(sdf::PdRole::FB, st, st_reply) || st_reply.status != 0 ||
        st_reply.arg0 != 1) {
        Logger::warn("console bind: MAP_STATUS st=%d",
                     (int)st_reply.status);
        return false;
    }
    g_con_ring_phys = rphys;
    g_con_ring_pages = rpages;
    g_con_status_phys = sphys;
    g_con_status_pages = spages;
    g_con_epoch = epoch;
    g_con_bound = true;
    return true;
}

uint64_t console_write(const char *data, uint64_t len) {
    if (!console_resolve()) {
        return 0;
    }
    if (len == 0 || data == nullptr) {
        return 0;
    }
    auto *hdr = reinterpret_cast<shm::SharedRingHeader *>(
        kernel::HHDM_OFFSET + g_con_ring_phys);
    if (!shm::shm_ring_valid(hdr)) {
        return 0;
    }
    if (!shm::shm_ring_epoch_ok(hdr, g_con_bound_epoch)) {
        __atomic_fetch_add(&g_console_epoch_rejects, 1, __ATOMIC_RELAXED);
        g_con_bound = false;
        return 0;
    }
    uint8_t *data_base = reinterpret_cast<uint8_t *>(
        kernel::HHDM_OFFSET + g_con_ring_phys + arch::PAGE_SIZE);
    uint64_t off = 0;
    while (off < len) {
        uint8_t elem[sdf::kSerialTxRingElemSize] = {};
        uint64_t chunk = len - off;
        if (chunk > sdf::kSerialTxRingElemSize - 1) {
            chunk = sdf::kSerialTxRingElemSize - 1;
        }
        elem[0] = static_cast<uint8_t>(chunk);
        for (uint64_t i = 0; i < chunk; ++i) {
            elem[1 + i] = static_cast<uint8_t>(data[off + i]);
        }
        if (!shm::shm_ring_push(hdr, data_base, elem)) {
            __atomic_fetch_add(&g_con_dropped, len - off, __ATOMIC_RELAXED);
            break;
        }
        off += chunk;
    }
    return off;
}

bool console_status(ConsoleStatus &out) {
    if (!console_resolve() || g_con_status_phys == 0) {
        return false;
    }
    auto *st = reinterpret_cast<volatile ConsoleStatus *>(
        kernel::HHDM_OFFSET + g_con_status_phys);
    out.rendered_cells =
        __atomic_load_n(&st->rendered_cells, __ATOMIC_ACQUIRE);
    out.pass_max_cells =
        __atomic_load_n(&st->pass_max_cells, __ATOMIC_ACQUIRE);
    out.passes = __atomic_load_n(&st->passes, __ATOMIC_ACQUIRE);
    out.rejected = __atomic_load_n(&st->rejected, __ATOMIC_ACQUIRE);
    out.dropped_full = __atomic_load_n(&st->dropped_full, __ATOMIC_ACQUIRE);
    out.mode_w = __atomic_load_n(&st->mode_w, __ATOMIC_ACQUIRE);
    out.mode_h = __atomic_load_n(&st->mode_h, __ATOMIC_ACQUIRE);
    out.pitch = __atomic_load_n(&st->pitch, __ATOMIC_ACQUIRE);
    out.bpp = __atomic_load_n(&st->bpp, __ATOMIC_ACQUIRE);
    out.cols = __atomic_load_n(&st->cols, __ATOMIC_ACQUIRE);
    out.rows = __atomic_load_n(&st->rows, __ATOMIC_ACQUIRE);
    out.cursor_row = __atomic_load_n(&st->cursor_row, __ATOMIC_ACQUIRE);
    out.scanout_mapped =
        __atomic_load_n(&st->scanout_mapped, __ATOMIC_ACQUIRE);
    out.status_mapped =
        __atomic_load_n(&st->status_mapped, __ATOMIC_ACQUIRE);
    out.ring_mapped = __atomic_load_n(&st->ring_mapped, __ATOMIC_ACQUIRE);
    return true;
}

bool console_test_hold(bool hold) {
    if (!console_resolve()) {
        return false;
    }
    auto *hdr = reinterpret_cast<shm::SharedRingHeader *>(
        kernel::HHDM_OFFSET + g_con_ring_phys);
    if (!shm::shm_ring_valid(hdr)) {
        return false;
    }
    __atomic_store_n(&hdr->drain_hold, hold ? 1ULL : 0ULL, __ATOMIC_RELEASE);
    return true;
}

uint64_t console_test_ring_phys() {
    if (!console_resolve()) {
        return 0;
    }
    return g_con_ring_phys;
}

bool console_test_pump() {
    if (!console_resolve()) {
        return false;
    }
    const uint64_t pid = get_pd_pid(sdf::PdRole::FB);
    if (pid == 0 || !pd_alive(sdf::PdRole::FB)) {
        return false;
    }
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return false;
    }
    DriverRpc req{};
    req.op = static_cast<uint8_t>(DrvOp::PRESENT);
    req.owner_id = static_cast<uint32_t>(cur->id);
    req.owner_gen = cur->generation;
    req.epoch = pd_epoch();
    DriverRpc reply{};
    return pd_rpc(sdf::PdRole::FB, req, reply) && reply.status == 0 &&
           reply.arg0 == 1;
}
#endif // CONFIG_DRIVER_PD_FB

} // namespace driver_pds
} // namespace kernel
