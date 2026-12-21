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

/// @file console_tx.cpp
/// @brief Deferred console wire output (issue #718, INV-CONS-1/2/3/4) plus
///        the S1 serial/console/test-verdict clients (issue #476).

#include <kernel/log/console_tx.hpp>
#include <kernel/log/console_client.hpp>
#include <kernel/log/test_verdict.hpp>
#include <kernel/ipc/serial_client.hpp>
#include <kernel/ipc/pd_registry.hpp>
#include <kernel/ipc/shm_ring.hpp>
#include <kernel/arch/cpu_context.hpp>
#include <kernel/arch/hal/io.hpp>
#include <kernel/arch/hal/irq_guard.hpp>
#include <kernel/arch/qemu_debugcon.hpp>
#include <kernel/arch/serial.hpp>
#include <kernel/driver/driver_pds.hpp>
#include <kernel/memory/address.hpp>
#include <kernel/nexios_config.h>
#include <kernel/sync/spinlock_order.hpp>
#include <kernel/task/boot_sdf.hpp>
#include <kernel/task/scheduler.hpp>
#include <services/terminal/terminal.hpp>

namespace kernel::log {

namespace {

// ---------------------------------------------------------------------------
// Storage (INV-CONS-2): plain aligned zero-initialized POD, no volatile.
// EVERY access goes through __atomic_* builtins with explicit orderings.
// ---------------------------------------------------------------------------
uint64_t s_seq[kConsoleTxCapacity] = {};
char s_data[kConsoleTxCapacity] = {};
uint64_t s_write_pos = 0;
uint64_t s_read_pos = 0;
uint32_t s_drain_busy = 0;
bool s_direct_emergency[CONFIG_MAX_CPUS] = {};
uint64_t s_dropped = 0;
uint64_t s_wire = 0;

/// @brief The single wire sink (moved verbatim from Logger::putchar/puts).
///        x86_64 during an active test run: QemuDebugcon (lock-free, no UART
///        baud pacing that warps microsecond-scale timing); serial-pd TX
///        ring when live; raw UART emergency/boot/PD-dead.  Never re-enters
///        Logger or takes a lock.
void wire_putc(char c) noexcept {
#if defined(CONFIG_ARCH_X86_64)
#if CONFIG_DEADLINE_MONITOR_TASK
    if (Scheduler::is_test_active()) {
        arch::QemuDebugcon::putc(c);
        __atomic_fetch_add(&s_wire, 1ULL, __ATOMIC_RELAXED);
        serial_client::note_wire_bytes(1);
        return;
    }
#endif
#endif
    const uint64_t cpu = arch::cpu_index() % CONFIG_MAX_CPUS;
    if (__atomic_load_n(&s_direct_emergency[cpu], __ATOMIC_ACQUIRE)) {
        arch::Serial::putchar(c);
        __atomic_fetch_add(&s_wire, 1ULL, __ATOMIC_RELAXED);
        serial_client::note_wire_bytes(1);
        return;
    }
    if (serial_client::tx_write(&c, 1)) {
        __atomic_fetch_add(&s_wire, 1ULL, __ATOMIC_RELAXED);
        return;
    }
    arch::Serial::putchar(c);
    __atomic_fetch_add(&s_wire, 1ULL, __ATOMIC_RELAXED);
    serial_client::note_wire_bytes(1);
}

void wire_puts(const char *s) noexcept {
    if (!s) {
        return;
    }
    uint64_t len = 0;
    while (s[len] != '\0') {
        ++len;
    }
#if defined(CONFIG_ARCH_X86_64)
#if CONFIG_DEADLINE_MONITOR_TASK
    if (Scheduler::is_test_active()) {
        arch::QemuDebugcon::write(s);
        __atomic_fetch_add(&s_wire, len, __ATOMIC_RELAXED);
        serial_client::note_wire_bytes(len);
        return;
    }
#endif
#endif
    const uint64_t cpu = arch::cpu_index() % CONFIG_MAX_CPUS;
    if (__atomic_load_n(&s_direct_emergency[cpu], __ATOMIC_ACQUIRE)) {
        arch::Serial::puts(s);
        __atomic_fetch_add(&s_wire, len, __ATOMIC_RELAXED);
        serial_client::note_wire_bytes(len);
        return;
    }
    if (len != 0 && serial_client::tx_write(s, len)) {
        __atomic_fetch_add(&s_wire, len, __ATOMIC_RELAXED);
        return;
    }
    arch::Serial::puts(s);
    __atomic_fetch_add(&s_wire, len, __ATOMIC_RELAXED);
    serial_client::note_wire_bytes(len);
}

/// @brief Bounded lock-free push (INV-CONS-2).  At most kPushAttempts CAS
///        attempts, then a counted drop-newest.  Never spins or allocates.
bool ring_push(char c) noexcept {
    for (uint64_t attempt = 0; attempt < kConsoleTxPushAttempts; ++attempt) {
        const uint64_t w = __atomic_load_n(&s_write_pos, __ATOMIC_RELAXED);
        const uint64_t r = __atomic_load_n(&s_read_pos, __ATOMIC_ACQUIRE);
        if (w - r >= kConsoleTxCapacity) break; // full
        uint64_t expected = w;
        if (__atomic_compare_exchange_n(&s_write_pos, &expected, w + 1, false,
                                       __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            const uint64_t slot = w % kConsoleTxCapacity;
            __atomic_store_n(&s_data[slot], c, __ATOMIC_RELAXED);
            __atomic_store_n(&s_seq[slot], w + 1, __ATOMIC_RELEASE);
            return true;
        }
    }
    __atomic_fetch_add(&s_dropped, 1ULL, __ATOMIC_RELAXED);
    return false;
}

/// @brief Claim and emit one queued byte (shared by ordinary and emergency
///        drains).  Per-byte CAS on s_read_pos makes double-emit impossible
///        between concurrent drainers.  Returns false when no complete byte
///        is available or the bounded CAS attempts are exhausted.
bool drain_one() noexcept {
    for (uint64_t attempt = 0; attempt < kConsoleTxPushAttempts; ++attempt) {
        const uint64_t r = __atomic_load_n(&s_read_pos, __ATOMIC_RELAXED);
        const uint64_t seq =
            __atomic_load_n(&s_seq[r % kConsoleTxCapacity], __ATOMIC_ACQUIRE);
        if (seq != r + 1) return false; // producer claimed but not published
        const char c =
            __atomic_load_n(&s_data[r % kConsoleTxCapacity], __ATOMIC_RELAXED);
        uint64_t expected = r;
        if (__atomic_compare_exchange_n(&s_read_pos, &expected, r + 1, false,
                                       __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            wire_putc(c);
            return true;
        }
    }
    return false;
}

/// @brief Ordinary bounded drain; single drainer via s_drain_busy (losing
///        caller returns immediately, bytes stay for the next safe point).
void drain_bounded() noexcept {
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&s_drain_busy, &expected, 1u, false,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return;
    for (uint64_t n = 0; n < kConsoleTxDrainMaxBytes; ++n) {
        if (!drain_one()) break;
    }
    __atomic_store_n(&s_drain_busy, 0u, __ATOMIC_RELEASE);
}

/// @brief Emergency reclaim (INV-CONS-4): ignores s_drain_busy, bounded by
///        the ring capacity.  Every unclaimed queued byte is emitted once.
void emergency_drain_reclaim() noexcept {
    for (uint64_t n = 0; n < kConsoleTxCapacity; ++n) {
        if (!drain_one()) break;
    }
}

/// @brief Ring empty (both positions equal) - the only condition under
///        which new bytes may be written directly.
bool ring_empty() noexcept {
    return __atomic_load_n(&s_read_pos, __ATOMIC_ACQUIRE) ==
           __atomic_load_n(&s_write_pos, __ATOMIC_ACQUIRE);
}

} // namespace

bool defer_required() noexcept {
    if (!arch::interrupts_enabled()) return true;
    if (arch::irq_guard_depth_own() != 0) return true;
    if (kernel::isr_nesting_own() != 0) return true;
    if (sync::spinlock_held_depth_own() != 0) return true;
    if (kernel::scheduler_lock_depth_own() != 0) return true;
    if (kernel::Scheduler::scheduler_lock_held()) return true;
    return false;
}

void emit_char(char c) noexcept {
    const uint64_t cpu = arch::cpu_index() % CONFIG_MAX_CPUS;
    if (__atomic_load_n(&s_direct_emergency[cpu], __ATOMIC_ACQUIRE)) {
        wire_putc(c);
        return;
    }
    if (defer_required()) {
        (void)ring_push(c);
        return;
    }
    drain_bounded();
    if (ring_empty()) {
        wire_putc(c);
    } else {
        (void)ring_push(c); // never ahead of the pending backlog
    }
}

void emit_str(const char *s) noexcept {
    if (!s) return;
    const uint64_t cpu = arch::cpu_index() % CONFIG_MAX_CPUS;
    if (__atomic_load_n(&s_direct_emergency[cpu], __ATOMIC_ACQUIRE)) {
        wire_puts(s);
        return;
    }
    if (defer_required()) {
        for (const char *p = s; *p; ++p)
            (void)ring_push(*p);
        return;
    }
    drain_bounded();
    if (ring_empty()) {
        wire_puts(s);
    } else {
        for (const char *p = s; *p; ++p)
            (void)ring_push(*p);
    }
}

void console_flush_safe_point() noexcept {
    const uint64_t cpu = arch::cpu_index() % CONFIG_MAX_CPUS;
    if (__atomic_load_n(&s_direct_emergency[cpu], __ATOMIC_ACQUIRE)) return;
    if (defer_required()) return;
    if (pending_bytes() == 0) return;
    drain_bounded();
}

void begin_emergency() noexcept {
    const uint64_t cpu = arch::cpu_index() % CONFIG_MAX_CPUS;
    __atomic_store_n(&s_direct_emergency[cpu], true, __ATOMIC_RELEASE);
    emergency_drain_reclaim();
}

void console_flush_before_exit() noexcept {
    // #476 S1: task-context bounded flush/ack before qemu_debug_exit
    // (drains deferred ring; serial-pd ack via test_verdict sink below).
    console_flush_safe_point();
    test_verdict::flush_before_exit();
}

uint64_t pending_bytes() noexcept {
    const uint64_t w = __atomic_load_n(&s_write_pos, __ATOMIC_ACQUIRE);
    const uint64_t r = __atomic_load_n(&s_read_pos, __ATOMIC_ACQUIRE);
    return w - r;
}

uint64_t dropped_bytes() noexcept {
    return __atomic_load_n(&s_dropped, __ATOMIC_RELAXED);
}

uint64_t wire_bytes() noexcept {
    return __atomic_load_n(&s_wire, __ATOMIC_RELAXED);
}

bool emergency_direct() noexcept {
    const uint64_t cpu = arch::cpu_index() % CONFIG_MAX_CPUS;
    return __atomic_load_n(&s_direct_emergency[cpu], __ATOMIC_ACQUIRE);
}

void console_tx_test_reset() noexcept {
    __atomic_store_n(&s_write_pos, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&s_read_pos, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&s_drain_busy, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_dropped, 0ULL, __ATOMIC_RELEASE);
    for (uint64_t cpu = 0; cpu < CONFIG_MAX_CPUS; ++cpu)
        __atomic_store_n(&s_direct_emergency[cpu], false, __ATOMIC_RELEASE);
    for (uint64_t i = 0; i < kConsoleTxCapacity; ++i)
        __atomic_store_n(&s_seq[i], 0ULL, __ATOMIC_RELEASE);
}

} // namespace kernel::log

// ---------------------------------------------------------------------------
// Serial PD client (issue #476 S1).  Steady-state ring I/O is lock-free
// SPSC; binding/flush are task-context bounded RPCs.
// ---------------------------------------------------------------------------
namespace kernel::serial_client {

namespace {

uint64_t s_serial_tx_phys = 0;
uint64_t s_serial_tx_pages = 0;
uint32_t s_serial_tx_epoch = 0;
uint64_t s_serial_tx_bound_epoch = 0;
bool s_serial_tx_bound = false;
uint64_t s_serial_tx_dropped = 0;
uint64_t s_serial_epoch_rejects = 0;
uint64_t s_serial_tx_seq = 0;
bool s_serial_bound = false;
uint32_t s_serial_bind_epoch = 0;

uint64_t s_serial_rx_phys = 0;
uint64_t s_serial_rx_pages = 0;
uint32_t s_serial_rx_epoch = 0;
uint64_t s_serial_rx_bound_epoch = 0;
bool s_serial_rx_bound = false;
uint8_t s_serial_rx_pending[sdf::kSerialTxRingElemSize] = {};
uint8_t s_serial_rx_pending_len = 0;
uint8_t s_serial_rx_pending_idx = 0;

bool serial_isr_or_invalid_context() noexcept {
    if (Scheduler::current_task() == nullptr) {
        return true;
    }
    if (!arch::interrupts_enabled()) {
        return true;
    }
    if (kernel::isr_nesting_own() != 0) {
        return true;
    }
    if (Scheduler::scheduler_lock_held()) {
        return true;
    }
    if (sync::spinlock_held_by_current_count() != 0) {
        return true;
    }
    return false;
}

bool serial_resolve_tx() noexcept {
    const uint32_t epoch = pd_registry::epoch();
    if (s_serial_tx_phys != 0 && s_serial_tx_epoch == epoch) {
        return true;
    }
    s_serial_tx_phys = 0;
    s_serial_tx_pages = 0;
    s_serial_tx_bound = false;
    uint64_t phys = 0;
    uint64_t pages = 0;
    uint64_t size = 0;
    if (!pd_registry::get_role_shm_by_tag(sdf::PdRole::SERIAL,
                                          sdf::CapTag::SERIAL_TX, phys,
                                          pages, size)) {
        if (!pd_registry::get_role_shm(sdf::PdRole::SERIAL, phys, pages)) {
            return false;
        }
    }
    if (phys == 0 || pages == 0) {
        return false;
    }
    auto *hdr = reinterpret_cast<shm::SharedRingHeader *>(
        arch::HHDM_OFFSET + phys);
    if (!shm::shm_ring_valid(hdr)) {
        return false;
    }
    s_serial_tx_phys = phys;
    s_serial_tx_pages = pages;
    s_serial_tx_bound_epoch = shm::shm_ring_epoch(hdr);
    s_serial_tx_epoch = epoch;
    s_serial_tx_bound = true;
    return true;
}

bool serial_resolve_rx() noexcept {
    const uint32_t epoch = pd_registry::epoch();
    if (s_serial_rx_phys != 0 && s_serial_rx_epoch == epoch) {
        return true;
    }
    s_serial_rx_phys = 0;
    s_serial_rx_pages = 0;
    s_serial_rx_bound = false;
    s_serial_rx_pending_len = 0;
    s_serial_rx_pending_idx = 0;
    uint64_t phys = 0;
    uint64_t pages = 0;
    uint64_t size = 0;
    if (!pd_registry::get_role_shm_by_tag(sdf::PdRole::SERIAL,
                                          sdf::CapTag::SERIAL_RX, phys,
                                          pages, size)) {
        return false;
    }
    if (phys == 0 || pages == 0) {
        return false;
    }
    auto *hdr = reinterpret_cast<shm::SharedRingHeader *>(
        arch::HHDM_OFFSET + phys);
    if (!shm::shm_ring_valid(hdr)) {
        return false;
    }
    s_serial_rx_phys = phys;
    s_serial_rx_pages = pages;
    s_serial_rx_bound_epoch = shm::shm_ring_epoch(hdr);
    s_serial_rx_epoch = epoch;
    s_serial_rx_bound = true;
    return true;
}

void serial_tx_notify_pd() noexcept {
    const uint64_t pid = pd_registry::role_pid(sdf::PdRole::SERIAL);
    if (pid == 0) {
        return;
    }
    auto *srv = Scheduler::find_task(pid);
    if (srv != nullptr) {
        srv->notify.notify(driver_pds::kSerialTxNotify);
    }
}

bool serial_tx_push_bytes(const char *data, uint64_t len,
                          bool allow_notify) noexcept {
    if (len == 0 || data == nullptr) {
        return false;
    }
    if (!s_serial_bound || s_serial_bind_epoch != pd_registry::epoch()) {
        return false;
    }
    if (!serial_resolve_tx()) {
        return false;
    }
    auto *hdr = reinterpret_cast<shm::SharedRingHeader *>(
        arch::HHDM_OFFSET + s_serial_tx_phys);
    if (!shm::shm_ring_valid(hdr)) {
        return false;
    }
    if (!shm::shm_ring_epoch_ok(hdr, s_serial_tx_bound_epoch)) {
        __atomic_fetch_add(&s_serial_epoch_rejects, 1, __ATOMIC_RELAXED);
        s_serial_tx_epoch = 0;
        s_serial_tx_bound = false;
        return false;
    }
    uint8_t *data_base = reinterpret_cast<uint8_t *>(
        arch::HHDM_OFFSET + s_serial_tx_phys + arch::PAGE_SIZE);
    const bool was_empty = !shm::shm_ring_has_data(hdr);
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
            __atomic_fetch_add(&s_serial_tx_dropped, len - off,
                               __ATOMIC_RELAXED);
            break;
        }
        off += chunk;
    }
    if (off > 0) {
        __atomic_fetch_add(&s_serial_tx_seq, off, __ATOMIC_RELAXED);
        if (was_empty && allow_notify) {
            serial_tx_notify_pd();
        }
    }
    return true;
}

} // namespace

bool ensure_bound() noexcept {
    if (!sdf::pd_owns_device(sdf::PdRole::SERIAL)) {
        return false;
    }
    const uint32_t epoch = pd_registry::epoch();
    if (s_serial_bound && s_serial_bind_epoch == epoch) {
        return true;
    }
    if (serial_isr_or_invalid_context()) {
        return false;
    }
    if (!driver_pds::pd_bind_caps(sdf::PdRole::SERIAL)) {
        return false;
    }
    s_serial_bound = true;
    s_serial_bind_epoch = epoch;
    s_serial_tx_epoch = 0;
    s_serial_rx_epoch = 0;
    return true;
}

bool tx_write(const char *data, uint64_t len) noexcept {
    if (!sdf::pd_owns_device(sdf::PdRole::SERIAL)) {
        return false;
    }
    if (!ensure_bound()) {
        return false;
    }
    if (len == 0) {
        return serial_resolve_tx();
    }
    if (data == nullptr) {
        return false;
    }
    return serial_tx_push_bytes(data, len, true);
}

bool try_tx_putc(char c) noexcept {
    if (!sdf::pd_owns_device(sdf::PdRole::SERIAL)) {
        return false;
    }
    if (!s_serial_bound || s_serial_bind_epoch != pd_registry::epoch()) {
        return false;
    }
    // Lock-free debug/verdict push: no Notify here (PD polls 1-tick
    // latency backstop), safe from scheduler-lock/ISR contexts.
    return serial_tx_push_bytes(&c, 1, false);
}

bool rx_poll_byte(char &out) noexcept {
    if (!sdf::pd_owns_device(sdf::PdRole::SERIAL)) {
        return false;
    }
    if (!ensure_bound()) {
        return false;
    }
    if (!serial_resolve_rx()) {
        return false;
    }
    if (s_serial_rx_pending_idx < s_serial_rx_pending_len) {
        out = static_cast<char>(
            s_serial_rx_pending[s_serial_rx_pending_idx++]);
        return true;
    }
    auto *hdr = reinterpret_cast<shm::SharedRingHeader *>(
        arch::HHDM_OFFSET + s_serial_rx_phys);
    if (!shm::shm_ring_valid(hdr)) {
        return false;
    }
    if (!shm::shm_ring_epoch_ok(hdr, s_serial_rx_bound_epoch)) {
        __atomic_fetch_add(&s_serial_epoch_rejects, 1, __ATOMIC_RELAXED);
        s_serial_rx_epoch = 0;
        s_serial_rx_bound = false;
        return false;
    }
    uint8_t elem[sdf::kSerialTxRingElemSize] = {};
    uint8_t *data_base = reinterpret_cast<uint8_t *>(
        arch::HHDM_OFFSET + s_serial_rx_phys + arch::PAGE_SIZE);
    if (!shm::shm_ring_pop(hdr, data_base, elem)) {
        return false;
    }
    uint8_t n = elem[0];
    if (n == 0 || n > sdf::kSerialTxRingElemSize - 1) {
        return false; // malformed element: fail closed
    }
    for (uint8_t i = 0; i < n; ++i) {
        s_serial_rx_pending[i] = elem[1 + i];
    }
    s_serial_rx_pending_len = n;
    s_serial_rx_pending_idx = 0;
    out = static_cast<char>(s_serial_rx_pending[s_serial_rx_pending_idx++]);
    return true;
}

bool tx_live() noexcept {
    if (!sdf::pd_owns_device(sdf::PdRole::SERIAL)) {
        return false;
    }
    if (!s_serial_bound || s_serial_bind_epoch != pd_registry::epoch()) {
        return false;
    }
    return serial_resolve_tx();
}

bool rx_live() noexcept {
    if (!sdf::pd_owns_device(sdf::PdRole::SERIAL)) {
        return false;
    }
    if (!s_serial_bound || s_serial_bind_epoch != pd_registry::epoch()) {
        return false;
    }
    return serial_resolve_rx();
}

bool tx_flush_ack(uint64_t timeout_ticks) noexcept {
    (void)timeout_ticks;
    if (!sdf::pd_owns_device(sdf::PdRole::SERIAL)) {
        return true;
    }
    if (!pd_registry::role_alive(sdf::PdRole::SERIAL)) {
        return true; // PD dead: no ring owner, raw path already used
    }
    if (serial_isr_or_invalid_context()) {
        return false;
    }
    if (!ensure_bound()) {
        return false;
    }
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return false;
    }
    driver_pds::DriverRpc req{};
    req.op = static_cast<uint8_t>(driver_pds::DrvOp::FLUSH);
    req.owner_id = static_cast<uint32_t>(cur->id);
    req.owner_gen = cur->generation;
    req.epoch = pd_registry::epoch();
    driver_pds::DriverRpc reply{};
    return driver_pds::pd_rpc(sdf::PdRole::SERIAL, req, reply) &&
           reply.status == 0;
}

uint64_t tx_dropped() noexcept {
    return __atomic_load_n(&s_serial_tx_dropped, __ATOMIC_RELAXED);
}

uint64_t shm_epoch_rejects() noexcept {
    return __atomic_load_n(&s_serial_epoch_rejects, __ATOMIC_RELAXED);
}

uint64_t tx_sequence() noexcept {
    return __atomic_load_n(&s_serial_tx_seq, __ATOMIC_RELAXED);
}

void note_wire_bytes(uint64_t count) noexcept {
    __atomic_fetch_add(&s_serial_tx_seq, count, __ATOMIC_RELAXED);
}

bool tx_test_hold(bool hold) noexcept {
    if (!serial_resolve_tx()) {
        return false;
    }
    auto *hdr = reinterpret_cast<shm::SharedRingHeader *>(
        arch::HHDM_OFFSET + s_serial_tx_phys);
    if (!shm::shm_ring_valid(hdr)) {
        return false;
    }
    __atomic_store_n(&hdr->drain_hold, hold ? 1ULL : 0ULL, __ATOMIC_RELEASE);
    return true;
}

uint64_t tx_test_phys() noexcept {
    if (!serial_resolve_tx()) {
        return 0;
    }
    auto *hdr = reinterpret_cast<shm::SharedRingHeader *>(
        arch::HHDM_OFFSET + s_serial_tx_phys);
    if (!shm::shm_ring_valid(hdr)) {
        return 0;
    }
    return s_serial_tx_phys;
}

} // namespace kernel::serial_client

// ---------------------------------------------------------------------------
// Minimal console client sink (issue #476 S1; full console PD/client in S2).
// ---------------------------------------------------------------------------
namespace kernel::console_client {

bool available() noexcept {
    return true;
}

uint64_t write(const char *data, uint64_t len) noexcept {
    if (data == nullptr || len == 0) {
        return 0;
    }
    service::Terminal::write(data, len);
    return len;
}

void wire_write(const char *data, uint64_t len) noexcept {
    if (data == nullptr) {
        return;
    }
    for (uint64_t i = 0; i < len; ++i) {
        log::emit_char(data[i]);
    }
}

void wire_putc(char c) noexcept { log::emit_char(c); }

void debug_putc(char c) noexcept {
#if defined(CONFIG_ARCH_X86_64)
#if CONFIG_DEADLINE_MONITOR_TASK
    if (Scheduler::is_test_active()) {
        arch::QemuDebugcon::putc(c);
        return;
    }
#endif
#endif
    if (serial_client::try_tx_putc(c)) {
        return;
    }
    arch::Serial::putchar(c);
    serial_client::note_wire_bytes(1);
}

void debug_write(const char *s) noexcept {
    if (s == nullptr) {
        return;
    }
    while (*s != '\0') {
        debug_putc(*s++);
    }
}

void emergency_write(const char *data, uint64_t len) noexcept {
    if (data == nullptr) {
        return;
    }
    for (uint64_t i = 0; i < len; ++i) {
        arch::Serial::putchar(data[i]);
    }
    serial_client::note_wire_bytes(len);
}

uint64_t tx_sequence() noexcept { return serial_client::tx_sequence(); }

void flush_before_exit() noexcept { log::test_verdict::flush_before_exit(); }

bool status(Status &out) noexcept {
    out.tx_bytes = log::wire_bytes() + serial_client::tx_sequence();
    out.pending_bytes = log::pending_bytes();
    out.dropped_bytes = log::dropped_bytes();
    out.live = serial_client::tx_live() ||
               service::Terminal::instance() != nullptr;
    return true;
}

void capture_begin(char *buf, size_t size) noexcept {
    service::Terminal::capture_begin(buf, size);
}

void capture_end() noexcept { service::Terminal::capture_end(); }

} // namespace kernel::console_client

// ---------------------------------------------------------------------------
// Test-verdict sink (issue #476 S1): x86 debugcon sync / off-x86 serial-pd
// ring + bounded pre-exit flush/ack; preserves qemu_test serial.log verdict
// capture.
// ---------------------------------------------------------------------------
namespace kernel::log {
namespace test_verdict {

void putc(char c) noexcept {
#if defined(CONFIG_ARCH_X86_64)
    arch::QemuDebugcon::putc(c);
#else
    if (!arch::interrupts_enabled()) {
        // Post-cli shutdown/profile output cannot be drained by the PD:
        // emit synchronously on the raw UART (bounded).
        arch::Serial::putchar(c);
        serial_client::note_wire_bytes(1);
        return;
    }
    if (serial_client::try_tx_putc(c)) {
        return;
    }
    arch::Serial::putchar(c);
    serial_client::note_wire_bytes(1);
#endif
}

void write(const char *data, uint64_t len) noexcept {
    if (data == nullptr) {
        return;
    }
    for (uint64_t i = 0; i < len; ++i) {
        putc(data[i]);
    }
}

void puts(const char *s) noexcept {
    if (s == nullptr) {
        return;
    }
    while (*s != '\0') {
        putc(*s++);
    }
}

void flush_before_exit() noexcept {
    // Task context, interrupts enabled: drain deferred console bytes, then
    // bounded flush/ack the serial-pd ring before qemu_debug_exit.
    console_flush_safe_point();
    if (sdf::pd_owns_device(sdf::PdRole::SERIAL)) {
        (void)serial_client::tx_flush_ack(5000);
    }
}

} // namespace test_verdict
} // namespace kernel::log
