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
#include <kernel/arch/timer.hpp>
#include <kernel/arch/hal/io.hpp>
#include <kernel/arch/hal/irq_guard.hpp>
#include <kernel/arch/qemu_debugcon.hpp>
#include <kernel/arch/serial.hpp>
#include <kernel/arch/hal/display_topology.hpp>
#include <kernel/ipc/driver_client.hpp>
#include <kernel/memory/address.hpp>
#include <kernel/nexios_config.h>
#include <kernel/sync/spinlock.hpp>
#include <kernel/sync/irq_spinlock_guard.hpp>
#include <kernel/sync/spinlock_order.hpp>
#include <kernel/task/boot_sdf.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <string.hpp>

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
/// @brief Ordinary drain owner token (#768): 0 = free; a task owner encodes
///        ((id << 32) | generation); non-task contexts use a sentinel that is
///        never reclaimed.  A dead owner is reclaimable so a drainer killed
///        or self-terminated mid-drain cannot latch the console silent.
uint64_t s_drain_owner = 0;
inline constexpr uint64_t kDrainOwnerNonTask = 0xFFFFFFFFFFFFFFFFULL;
bool s_direct_emergency[CONFIG_MAX_CPUS] = {};
uint64_t s_dropped = 0;
uint64_t s_wire = 0;

/// @brief The single wire sink (moved verbatim from Logger::putchar/puts).
///        x86_64 during an active test run: QemuDebugcon (lock-free, no UART
///        baud pacing that warps microsecond-scale timing); serial-pd TX
///        ring when live; raw UART emergency/boot/PD-dead.  Never re-enters
///        Logger or takes a lock.
void wire_putc(char c) noexcept {
#if CONFIG_DEADLINE_MONITOR_TASK
    if (Scheduler::is_test_active()) {
#if defined(CONFIG_ARCH_X86_64)
        arch::QemuDebugcon::putc(c);
#else
        arch::Serial::putchar(c);
#endif
        __atomic_fetch_add(&s_wire, 1ULL, __ATOMIC_RELAXED);
        serial_client::note_wire_bytes(1);
        return;
    }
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
#if CONFIG_DEADLINE_MONITOR_TASK
    if (Scheduler::is_test_active()) {
#if defined(CONFIG_ARCH_X86_64)
        arch::QemuDebugcon::write(s);
#else
        arch::Serial::puts(s);
#endif
        __atomic_fetch_add(&s_wire, len, __ATOMIC_RELAXED);
        serial_client::note_wire_bytes(len);
        return;
    }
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

/// @brief True when the calling context may own a drain or write the wire
///        directly: an absent current task (early boot) or a live TCB.  A
///        TERMINATED/REAPED current task (self-termination funnel) never
///        drains directly: it can be switched away and never resumed (#768).
bool drain_context_safe() noexcept {
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) return true;
    if (__atomic_load_n(&cur->magic, __ATOMIC_ACQUIRE) !=
        TaskControlBlock::TCB_MAGIC)
        return false;
    const auto st = __atomic_load_n(&cur->state, __ATOMIC_ACQUIRE);
    return st != TaskState::TERMINATED && st != TaskState::REAPED;
}

/// @brief Ownership token for the calling context (#768).
uint64_t drain_owner_token() noexcept {
    auto *cur = Scheduler::current_task();
    if (cur == nullptr || cur->id == 0) return kDrainOwnerNonTask;
    const uint64_t token =
        (cur->id << 32) | static_cast<uint64_t>(cur->generation);
    return token == 0 ? kDrainOwnerNonTask : token;
}

/// @brief True while the owner token still has a live task that can resume
///        and release it.  Removed/terminal non-current owners are dead;
///        a terminal task still current on a CPU finishes its bounded loop.
bool drain_owner_live(uint64_t token) noexcept {
    if (token == 0) return false;
    if (token == kDrainOwnerNonTask) return true;
    const uint64_t id = token >> 32;
    const uint32_t gen = static_cast<uint32_t>(token & 0xFFFFFFFFULL);
    // Lock-free table read (precedent: wait_collect_spared/kill_declined);
    // identity is revalidated below, and a raced stale miss only delays a
    // drain until the next safe point (per-byte CAS on s_read_pos keeps
    // drain_one duplicate-free).
    auto *t = Scheduler::find_task(id);
    if (t == nullptr) return false;
    if (__atomic_load_n(&t->magic, __ATOMIC_ACQUIRE) !=
            TaskControlBlock::TCB_MAGIC ||
        t->id != id || t->generation != gen) {
        return false;
    }
    const auto st = __atomic_load_n(&t->state, __ATOMIC_ACQUIRE);
    if (st != TaskState::TERMINATED && st != TaskState::REAPED) return true;
    return Scheduler::is_current_on_any_cpu(t);
}

/// @brief Ordinary bounded drain; single drainer via s_drain_owner (losing
///        caller returns immediately, bytes stay for the next safe point).
///        A dead owner token is reclaimed by one CAS winner (#768).
void drain_bounded() noexcept {
    if (!drain_context_safe()) return;
    const uint64_t me = drain_owner_token();
    uint64_t expected = 0;
    if (!__atomic_compare_exchange_n(&s_drain_owner, &expected, me, false,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        if (expected == 0 || drain_owner_live(expected)) return;
        if (!__atomic_compare_exchange_n(&s_drain_owner, &expected, me, false,
                                         __ATOMIC_ACQUIRE,
                                         __ATOMIC_RELAXED))
            return;
    }
    for (uint64_t n = 0; n < kConsoleTxDrainMaxBytes; ++n) {
        if (!drain_one()) break;
    }
    uint64_t expected_owner = me;
    (void)__atomic_compare_exchange_n(&s_drain_owner, &expected_owner, 0ULL,
                                      false, __ATOMIC_RELEASE,
                                      __ATOMIC_RELAXED);
}

/// @brief Emergency reclaim (INV-CONS-4): ignores s_drain_owner, bounded by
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
    // Cross-build held-lock census (#771/#778 r6): owner-matched; DEBUG
    // g_held stack (8-entry ceiling), release global owner table.
    if (sync::spinlock_held_by_current_count() != 0) return true;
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
    if (defer_required() || !drain_context_safe()) {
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
    if (defer_required() || !drain_context_safe()) {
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

void console_flush_safe_point(bool skip_if_arm_pending) noexcept {
    const uint64_t cpu = arch::cpu_index() % CONFIG_MAX_CPUS;
    if (__atomic_load_n(&s_direct_emergency[cpu], __ATOMIC_ACQUIRE)) return;
    if (defer_required() || !drain_context_safe()) return;
    if (pending_bytes() == 0) return;
    // Release-hook callers must not drain while a deferred switch arm is
    // pending: the context may be a BLOCKED zombie and a slow wire sink
    // would stretch switch/wake latency (#771).  Explicit flushes and the
    // dmesg task pass false and always drain even with a stale arm.
    if (skip_if_arm_pending &&
        __atomic_load_n(&kernel::Scheduler::SwSlots::save_rsp_to(),
                        __ATOMIC_ACQUIRE) != 0)
        return;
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
    __atomic_store_n(&s_drain_owner, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&s_dropped, 0ULL, __ATOMIC_RELEASE);
    for (uint64_t cpu = 0; cpu < CONFIG_MAX_CPUS; ++cpu)
        __atomic_store_n(&s_direct_emergency[cpu], false, __ATOMIC_RELEASE);
    for (uint64_t i = 0; i < kConsoleTxCapacity; ++i)
        __atomic_store_n(&s_seq[i], 0ULL, __ATOMIC_RELEASE);
}

/// @brief Test-isolate restore seam (#768): snapshot restore rewinds live
///        tasks' kernel stacks, so a token captured mid-drain can no longer
///        release it.  Call ONLY at the quiescent snapshot boundary.
void console_drain_owner_reset() noexcept {
    __atomic_store_n(&s_drain_owner, 0ULL, __ATOMIC_RELEASE);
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
uint32_t s_rx_wake_epoch = 0;
uint64_t s_rx_wake_tick = 0;
bool s_rx_wake_valid = false;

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
        srv->notify.notify(driver_client::kSerialTxNotify);
    }
    // #750: task-context wake message (bounded idle wait is the backstop).
    (void)driver_client::pd_wake(sdf::PdRole::SERIAL);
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
        // #750: arm the wake latch only from allowed task context; a
        // 0->1 transition posts the wake message (bounded idle wait is
        // the liveness backstop if posting fails).
        if (allow_notify && driver_client::wake_allowed()) {
            if (shm::shm_ring_wake_arm(hdr) == 0ULL) {
                serial_tx_notify_pd();
            }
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
    // #777: BIND_CAP is tick-bounded; fail closed when no tick can expire it.
    if (!arch::Timer::system_tick_armed()) {
        return false;
    }
    if (!driver_client::pd_bind_caps(sdf::PdRole::SERIAL)) {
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
    // Lock-free debug/verdict push: no Notify here (PD wakes via ring
    // wake message, bounded 99/100-tick recv backstop), safe from
    // scheduler-lock/ISR contexts.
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

void request_rx_poll() noexcept {
    if (!sdf::pd_owns_device(sdf::PdRole::SERIAL)) {
        return;
    }
    // #750: task-context only; leave state untouched in ISR/lock contexts.
    if (!driver_client::wake_allowed()) {
        return;
    }
    constexpr uint64_t kRxPollWindowTicks = 10;
    const uint32_t epoch = pd_registry::epoch();
    if (!s_rx_wake_valid || s_rx_wake_epoch != epoch) {
        s_rx_wake_epoch = epoch;
        s_rx_wake_valid = true;
        s_rx_wake_tick = 0;
    }
    const uint64_t now = arch::Timer::ticks();
    if (s_rx_wake_tick != 0 && now - s_rx_wake_tick < kRxPollWindowTicks) {
        return;
    }
    s_rx_wake_tick = now;
    (void)driver_client::pd_wake(sdf::PdRole::SERIAL);
}

void snapshot_reset() noexcept {
    auto reset_ring = [](uint64_t phys) {
        if (phys == 0) {
            return;
        }
        auto *hdr = reinterpret_cast<shm::SharedRingHeader *>(
            arch::HHDM_OFFSET + phys);
        if (!shm::shm_ring_valid(hdr)) {
            return;
        }
        __atomic_store_n(&hdr->head, 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&hdr->tail, 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&hdr->wake_flag, 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&hdr->drain_hold, 0ULL, __ATOMIC_RELEASE);
    };
    reset_ring(s_serial_tx_phys);
    reset_ring(s_serial_rx_phys);
    s_serial_tx_phys = 0;
    s_serial_tx_pages = 0;
    s_serial_tx_epoch = 0;
    s_serial_tx_bound_epoch = 0;
    s_serial_tx_bound = false;
    s_serial_rx_phys = 0;
    s_serial_rx_pages = 0;
    s_serial_rx_epoch = 0;
    s_serial_rx_bound_epoch = 0;
    s_serial_rx_bound = false;
    s_serial_rx_pending_len = 0;
    s_serial_rx_pending_idx = 0;
    s_serial_bound = false;
    s_serial_bind_epoch = 0;
    s_rx_wake_epoch = 0;
    s_rx_wake_tick = 0;
    s_rx_wake_valid = false;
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
    // #777: the flush bound is tick-driven (TimerWheel expiry from timer IRQ);
    // fail closed while the system tick is disarmed (raw UART fallback).
    if (!arch::Timer::system_tick_armed()) {
        return false;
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
    driver_client::DriverRpc req{};
    req.op = static_cast<uint8_t>(driver_client::DrvOp::FLUSH);
    req.owner_id = static_cast<uint32_t>(cur->id);
    req.owner_gen = cur->generation;
    req.epoch = pd_registry::epoch();
    driver_client::DriverRpc reply{};
    return driver_client::pd_rpc(sdf::PdRole::SERIAL, req, reply) &&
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
// Console client (issue #476 S1 minimal sink + S2 full console-PD
// client): tagged BIND_CAP ring/status/capture/geometry.  Under
// CONFIG_DRIVER_PD_FB ownership all display rendering/device programming
// lives in userspace/console.c; with the knob off the API forwards to the
// in-kernel Terminal/Framebuffer (default-off behavior unchanged).
// ---------------------------------------------------------------------------
namespace kernel::console_client {

namespace {

char *s_capture_buf = nullptr;
size_t s_capture_size = 0;
size_t s_capture_pos = 0;

void capture_append(const char *data, uint64_t len) noexcept {
    if (s_capture_buf == nullptr || s_capture_size == 0) {
        return;
    }
    for (uint64_t i = 0; i < len && s_capture_pos < s_capture_size - 1; ++i) {
        s_capture_buf[s_capture_pos++] = data[i];
    }
    s_capture_buf[s_capture_pos] = '\0';
}

uint64_t s_ring_phys = 0;
uint64_t s_ring_pages = 0;
uint64_t s_status_phys = 0;
uint64_t s_status_pages = 0;
uint64_t s_ring_bound_epoch = 0;
uint32_t s_bind_epoch = 0;
uint32_t s_failed_epoch = 0;
uint64_t s_failed_pid = 0;
uint64_t s_epoch_rejects = 0;
bool s_bound = false;
bool s_ring_ok = false;
uint64_t s_dropped = 0;
uint64_t s_wake_sent = 0;
uint64_t s_wake_failed = 0;
uint32_t s_fg = 0xC0C0C0;
uint32_t s_bg = 0x000000;
bool s_fb_enabled = true;
bool s_cursor_visible = false;
bool s_at_line_start = true;
uint32_t s_cursor_col = 0;

bool console_isr_or_invalid_context() noexcept {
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

bool resolve_ring_cache() noexcept {
    if (s_ring_phys == 0 || s_status_phys == 0) {
        return false;
    }
    auto *hdr = reinterpret_cast<shm::SharedRingHeader *>(
        arch::HHDM_OFFSET + s_ring_phys);
    if (!shm::shm_ring_valid(hdr)) {
        s_ring_ok = false;
        s_bound = false;
        s_ring_phys = 0;
        s_status_phys = 0;
        return false;
    }
    if (!shm::shm_ring_epoch_ok(hdr, s_ring_bound_epoch)) {
        __atomic_fetch_add(&s_epoch_rejects, 1, __ATOMIC_RELAXED);
        s_ring_ok = false;
        s_bound = false;
        s_ring_phys = 0;
        s_status_phys = 0;
        return false;
    }
    s_ring_ok = true;
    return true;
}

bool bind_now() noexcept {
    if (!sdf::pd_owns_device(sdf::PdRole::FB)) {
        return false;
    }
    if (console_isr_or_invalid_context()) {
        return false;
    }
    const uint32_t epoch = pd_registry::epoch();
    const uint64_t pid = pd_registry::role_pid(sdf::PdRole::FB);
    if (pid == 0 || !pd_registry::role_alive(sdf::PdRole::FB)) {
        return false;
    }
    // Validate tagged FB caps before any RPC: ring + status + at least
    // one scanout cap (a blind console sink is never bound).
    uint64_t ring_idx = 0;
    uint64_t status_idx = 0;
    pd_registry::CapRecord ring{};
    pd_registry::CapRecord status{};
    if (!pd_registry::find_role_cap_by_tag(sdf::PdRole::FB,
                                           sdf::CapTag::CONSOLE_RING,
                                           ring_idx, ring) ||
        ring.kind != static_cast<uint8_t>(sdf::CapKind::SHM) ||
        ring.addr == 0 || ring.pages == 0) {
        return false;
    }
    if (!pd_registry::find_role_cap_by_tag(sdf::PdRole::FB,
                                           sdf::CapTag::CONSOLE_STATUS,
                                           status_idx, status) ||
        status.kind != static_cast<uint8_t>(sdf::CapKind::DMA_REGION) ||
        status.addr == 0 || status.pages == 0) {
        return false;
    }
    const uint64_t count = pd_registry::role_cap_count(sdf::PdRole::FB);
    uint64_t scanout_count = 0;
    bool any_bad = false;
    for (uint64_t i = 0; i < count; ++i) {
        pd_registry::CapRecord rec{};
        if (!pd_registry::get_role_cap(sdf::PdRole::FB, i, rec)) {
            any_bad = true;
            break;
        }
        if (rec.tag != static_cast<uint8_t>(sdf::CapTag::SCANOUT)) {
            continue;
        }
#if defined(CONFIG_ARCH_X86_64)
        const bool kind_ok =
            rec.kind == static_cast<uint8_t>(sdf::CapKind::MMIO);
#else
        const bool kind_ok =
            rec.kind == static_cast<uint8_t>(sdf::CapKind::FRAME);
#endif
        if (!kind_ok || rec.addr == 0 || rec.size == 0) {
            any_bad = true;
            break;
        }
        ++scanout_count;
    }
    if (any_bad || scanout_count == 0 || scanout_count > 4) {
        return false;
    }
    if (!driver_client::pd_bind_caps(sdf::PdRole::FB)) {
        return false;
    }
    // CONSOLE_MODE finalizes the bind after all BIND_CAP descriptors:
    // known topology geometry for x86 LFB / ramfb, zeros for virtio-gpu
    // (the PD probes the device display mode itself).
    const auto &topo = display_topology::get();
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return false;
    }
    driver_client::DriverRpc mode{};
    mode.op = static_cast<uint8_t>(driver_client::DrvOp::CONSOLE_MODE);
    mode.flags = (topo.width != 0 && topo.height != 0)
                     ? static_cast<uint8_t>(topo.bpp)
                     : 0;
    mode.owner_id = static_cast<uint32_t>(cur->id);
    mode.owner_gen = cur->generation;
    mode.epoch = epoch;
    mode.arg0 = (topo.width != 0 && topo.height != 0) ? topo.pitch : 0;
    mode.arg1 = (topo.width != 0 && topo.height != 0) ? topo.width : 0;
    mode.arg2 = (topo.width != 0 && topo.height != 0) ? topo.height : 0;
    driver_client::DriverRpc reply{};
    if (!driver_client::pd_rpc(sdf::PdRole::FB, mode, reply) ||
        reply.status != 0 || reply.arg0 != 1) {
        return false;
    }
    auto *hdr = reinterpret_cast<shm::SharedRingHeader *>(
        arch::HHDM_OFFSET + ring.addr);
    if (!shm::shm_ring_valid(hdr)) {
        return false;
    }
    s_ring_phys = ring.addr;
    s_ring_pages = ring.pages;
    s_status_phys = status.addr;
    s_status_pages = status.pages;
    s_ring_bound_epoch = shm::shm_ring_epoch(hdr);
    s_bind_epoch = epoch;
    s_failed_epoch = 0;
    s_failed_pid = 0;
    s_bound = true;
    s_ring_ok = true;
    return true;
}

bool resolve_console() noexcept {
    if (!sdf::pd_owns_device(sdf::PdRole::FB)) {
        return false;
    }
    const uint32_t epoch = pd_registry::epoch();
    if (s_bound && s_bind_epoch == epoch) {
        return resolve_ring_cache();
    }
    const uint64_t pid = pd_registry::role_pid(sdf::PdRole::FB);
    // Transient failures (pre-spawn boot, ISR/locked context, dead role)
    // must not poison the per-epoch bind latch: the boot set_fb_enabled()
    // calls before reboot_from_table() spawns drv-fb would otherwise
    // keep the console unbound for the whole epoch.
    if (console_isr_or_invalid_context() || pid == 0 ||
        !pd_registry::role_alive(sdf::PdRole::FB)) {
        return false;
    }
    if (s_failed_epoch == epoch && s_failed_pid == pid) {
        return false;
    }
    if (!bind_now()) {
        s_bound = false;
        s_ring_ok = false;
        s_ring_phys = 0;
        s_status_phys = 0;
        s_failed_epoch = epoch;
        s_failed_pid = pid;
        return false;
    }
    return true;
}

bool ring_push_elem(const uint8_t elem[kRingElemSize]) noexcept {
    if (!resolve_console()) {
        return false;
    }
    auto *hdr = reinterpret_cast<shm::SharedRingHeader *>(
        arch::HHDM_OFFSET + s_ring_phys);
    if (!shm::shm_ring_valid(hdr)) {
        s_ring_ok = false;
        s_bound = false;
        s_ring_phys = 0;
        s_status_phys = 0;
        return false;
    }
    if (!shm::shm_ring_epoch_ok(hdr, s_ring_bound_epoch)) {
        __atomic_fetch_add(&s_epoch_rejects, 1, __ATOMIC_RELAXED);
        s_ring_ok = false;
        s_bound = false;
        s_ring_phys = 0;
        s_status_phys = 0;
        return false;
    }
    uint8_t *data_base = reinterpret_cast<uint8_t *>(
        arch::HHDM_OFFSET + s_ring_phys + arch::PAGE_SIZE);
    return shm::shm_ring_push(hdr, data_base, elem);
}

void arm_console_wake() noexcept;

bool push_control(uint8_t cmd, uint8_t a = 0, uint8_t b = 0,
                  uint8_t c = 0, uint8_t d = 0, uint8_t e = 0) noexcept {
    uint8_t elem[kRingElemSize] = {0, cmd, a, b, c, d, e, 0};
    const bool pushed = ring_push_elem(elem);
    if (pushed) {
        arm_console_wake();
    }
    return pushed;
}

void arm_console_wake() noexcept {
    if (s_ring_phys == 0) {
        return;
    }
    if (!driver_client::wake_allowed()) {
        return;
    }
    auto *hdr = reinterpret_cast<shm::SharedRingHeader *>(
        arch::HHDM_OFFSET + s_ring_phys);
    if (!shm::shm_ring_valid(hdr)) {
        return;
    }
    if (shm::shm_ring_wake_arm(hdr) == 0ULL) {
        if (driver_client::pd_wake(sdf::PdRole::FB)) {
            __atomic_fetch_add(&s_wake_sent, 1ULL, __ATOMIC_RELAXED);
        } else {
            __atomic_fetch_add(&s_wake_failed, 1ULL, __ATOMIC_RELAXED);
        }
    }
}

uint64_t push_text(const char *data, uint64_t len) noexcept {
    if (data == nullptr || len == 0) {
        return 0;
    }
    if (!resolve_console()) {
        __atomic_fetch_add(&s_dropped, len, __ATOMIC_RELAXED);
        return 0;
    }
    uint64_t off = 0;
    while (off < len) {
        uint8_t elem[kRingElemSize] = {};
        uint64_t chunk = len - off;
        if (chunk > kRingElemSize - 1) {
            chunk = kRingElemSize - 1;
        }
        elem[0] = static_cast<uint8_t>(chunk);
        for (uint64_t i = 0; i < chunk; ++i) {
            elem[1 + i] = static_cast<uint8_t>(data[off + i]);
        }
        if (!ring_push_elem(elem)) {
            __atomic_fetch_add(&s_dropped, len - off, __ATOMIC_RELAXED);
            break;
        }
        off += chunk;
    }
    if (off > 0) {
        arm_console_wake();
    }
    return off;
}

void track_text(const char *data, uint64_t len) noexcept {
    for (uint64_t i = 0; i < len; ++i) {
        const char c = data[i];
        if (c == '\n') {
            s_cursor_col = 0;
            s_at_line_start = true;
        } else if (c == '\r') {
            s_cursor_col = 0;
            s_at_line_start = true;
        } else if (c == '\b') {
            if (s_cursor_col > 0) {
                --s_cursor_col;
            }
            s_at_line_start = (s_cursor_col == 0);
        } else {
            ++s_cursor_col;
            s_at_line_start = false;
        }
    }
}

void serial_wire_write(const char *data, uint64_t len) noexcept {
    if (data == nullptr || len == 0) {
        return;
    }
    if (serial_client::tx_write(data, len)) {
        return;
    }
    for (uint64_t i = 0; i < len; ++i) {
        arch::Serial::putchar(data[i]);
    }
    serial_client::note_wire_bytes(len);
}

uint32_t color_byte(uint32_t color, unsigned shift) noexcept {
    return (color >> shift) & 0xFFU;
}

} // namespace

void init() noexcept {
    (void)display_topology::capture();
#if !defined(CONFIG_ARCH_X86_64)
    // #774: keep off-x86 FB push disabled until the post-daemon-wait
    // warm bind/set_fb_enabled(true); lazy bind during early boot logs
    // would otherwise run GPU setup inside the daemon-wait window.
    s_fb_enabled = false;
#endif
}

bool available() noexcept { return true; }

bool display_available() noexcept {
#if !CONFIG_DRIVER_PD_FB
    // #476 S5-A: with the console PD off there is no kernel display sink;
    // the serial wire/capture/async paths stay fully functional.
    return false;
#else
    const auto &topo = display_topology::get();
    if (topo.backend == display_topology::Backend::None) {
        return false;
    }
#if defined(CONFIG_ARCH_X86_64)
    return true;
#else
    return topo.ram_backed && display_topology::dma_allowed();
#endif
#endif
}

const char *backend_name() noexcept {
#if !CONFIG_DRIVER_PD_FB
    return "none";
#else
    return display_topology::get().name;
#endif
}

uint64_t write(const char *data, uint64_t len) noexcept {
    if (data == nullptr || len == 0) {
        return 0;
    }
    capture_append(data, len);
    serial_wire_write(data, len);
    if (s_fb_enabled) {
        track_text(data, len);
        (void)push_text(data, len);
    }
    return len;
}

uint64_t write(const char *data) noexcept {
    if (data == nullptr) {
        return 0;
    }
    uint64_t len = 0;
    while (data[len] != '\0') {
        ++len;
    }
    return write(data, len);
}

void putchar(char c) noexcept { (void)write(&c, 1); }

void puts(const char *s) noexcept {
    if (s == nullptr) {
        return;
    }
    (void)write(s);
    putchar('\n');
}

uint64_t ring_write(const char *data, uint64_t len) noexcept {
    if (data == nullptr || len == 0) {
        return 0;
    }
    return push_text(data, len);
}

void write_fb(const char *s) noexcept {
    if (s == nullptr) {
        return;
    }
    if (!s_fb_enabled) {
        return;
    }
    uint64_t len = 0;
    while (s[len] != '\0') {
        ++len;
    }
    track_text(s, len);
    (void)push_text(s, len);
}

void set_fg(uint32_t color) noexcept {
    s_fg = color;
    (void)push_control(kCmdSetFg,
                       static_cast<uint8_t>(color_byte(color, 16)),
                       static_cast<uint8_t>(color_byte(color, 8)),
                       static_cast<uint8_t>(color_byte(color, 0)));
}

void set_bg(uint32_t color) noexcept {
    s_bg = color;
    (void)push_control(kCmdSetBg,
                       static_cast<uint8_t>(color_byte(color, 16)),
                       static_cast<uint8_t>(color_byte(color, 8)),
                       static_cast<uint8_t>(color_byte(color, 0)));
}

void clear() noexcept {
    static constexpr char kAnsiClear[] = {'\033', '[', '2', 'J', '\033',
                                          '[', 'H'};
    serial_wire_write(kAnsiClear, sizeof(kAnsiClear));
    s_cursor_col = 0;
    s_at_line_start = true;
    if (s_fb_enabled) {
        (void)push_control(kCmdClear);
    }
}

void scroll() noexcept {
    if (!s_fb_enabled) {
        return;
    }
    (void)push_control(kCmdScroll);
}

void set_fb_enabled(bool enabled) noexcept {
    s_fb_enabled = enabled;
    (void)push_control(kCmdFbEnabled, enabled ? 1 : 0);
}

void set_cursor_visible(bool visible) noexcept {
    s_cursor_visible = visible;
    (void)push_control(kCmdCursorVisible, visible ? 1 : 0);
}

bool at_line_start() noexcept {
    return s_at_line_start;
}

uint32_t cols() noexcept {
    Geometry g{};
    if (!geometry(g)) {
        return 0;
    }
    return g.cols;
}

uint32_t rows() noexcept {
    Geometry g{};
    if (!geometry(g)) {
        return 0;
    }
    return g.rows;
}

void draw_status_bar(const char *left, const char *right) noexcept {
    if (!s_fb_enabled) {
        return;
    }
    (void)push_control(kCmdStatusClearL);
    if (left != nullptr) {
        uint64_t pos = 0;
        while (left[pos] != '\0') {
            uint8_t elem[kRingElemSize] = {};
            elem[0] = 0;
            elem[1] = kCmdStatusChunkL;
            uint64_t n = 0;
            while (n < 5 && left[pos + n] != '\0') {
                elem[2 + n] = static_cast<uint8_t>(left[pos + n]);
                ++n;
            }
            if (!ring_push_elem(elem)) {
                break;
            }
            pos += n;
        }
    }
    (void)push_control(kCmdStatusClearR);
    if (right != nullptr) {
        uint64_t pos = 0;
        while (right[pos] != '\0') {
            uint8_t elem[kRingElemSize] = {};
            elem[0] = 0;
            elem[1] = kCmdStatusChunkR;
            uint64_t n = 0;
            while (n < 5 && right[pos + n] != '\0') {
                elem[2 + n] = static_cast<uint8_t>(right[pos + n]);
                ++n;
            }
            if (!ring_push_elem(elem)) {
                break;
            }
            pos += n;
        }
    }
    (void)push_control(kCmdStatusDraw);
}

void show_splash() noexcept {
    if (!display_available()) {
        return;
    }
    (void)push_control(kCmdSplash);
}

void panic_line(const char *msg) noexcept {
    if (msg == nullptr) {
        return;
    }
    // PD-owned display: panic output already went out through the raw
    // emergency wire (Logger::fatal after begin_emergency); never call
    // IPC/bind from the panic path.
    (void)msg;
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
    out = Status{};
    out.tx_bytes = log::wire_bytes() + serial_client::tx_sequence();
    out.pending_bytes = log::pending_bytes();
    out.dropped_bytes = log::dropped_bytes();
#if CONFIG_DRIVER_PD_FB
    if (!resolve_console() || s_status_phys == 0) {
        return false;
    }
    auto *st = reinterpret_cast<volatile driver_client::ConsoleStatus *>(
        arch::HHDM_OFFSET + s_status_phys);
    out.live = true;
    out.rendered_cells =
        __atomic_load_n(&st->rendered_cells, __ATOMIC_ACQUIRE);
    out.pass_max_cells =
        __atomic_load_n(&st->pass_max_cells, __ATOMIC_ACQUIRE);
    out.passes = __atomic_load_n(&st->passes, __ATOMIC_ACQUIRE);
    out.rejected = __atomic_load_n(&st->rejected, __ATOMIC_ACQUIRE);
    out.dropped_full =
        __atomic_load_n(&st->dropped_full, __ATOMIC_ACQUIRE);
    out.mode_w = __atomic_load_n(&st->mode_w, __ATOMIC_ACQUIRE);
    out.mode_h = __atomic_load_n(&st->mode_h, __ATOMIC_ACQUIRE);
    out.pitch = __atomic_load_n(&st->pitch, __ATOMIC_ACQUIRE);
    out.bpp = __atomic_load_n(&st->bpp, __ATOMIC_ACQUIRE);
    out.cols = __atomic_load_n(&st->cols, __ATOMIC_ACQUIRE);
    out.rows = __atomic_load_n(&st->rows, __ATOMIC_ACQUIRE);
    out.cursor_row =
        __atomic_load_n(&st->cursor_row, __ATOMIC_ACQUIRE);
    out.scanout_mapped =
        __atomic_load_n(&st->scanout_mapped, __ATOMIC_ACQUIRE) != 0;
    out.status_mapped =
        __atomic_load_n(&st->status_mapped, __ATOMIC_ACQUIRE) != 0;
    out.ring_mapped =
        __atomic_load_n(&st->ring_mapped, __ATOMIC_ACQUIRE) != 0;
    out.dropped_bytes += __atomic_load_n(&s_dropped, __ATOMIC_RELAXED);
#else
    // #476 S5-A: no kernel display sink when the console PD is off; the
    // wire/capture/async counters above remain the observable status.
    out.live = serial_client::tx_live();
    out.ring_mapped = false;
    out.status_mapped = false;
#endif
    return true;
}

bool geometry(Geometry &out) noexcept {
    out = Geometry{};
    Status st{};
    if (status(st) && st.cols != 0 && st.rows != 0) {
        out.width = static_cast<uint32_t>(st.mode_w);
        out.height = static_cast<uint32_t>(st.mode_h);
        out.pitch = static_cast<uint32_t>(st.pitch);
        out.bpp = static_cast<uint32_t>(st.bpp);
        out.cols = static_cast<uint32_t>(st.cols);
        out.rows = static_cast<uint32_t>(st.rows);
        return true;
    }
    const auto &topo = display_topology::get();
    if (topo.width == 0 || topo.height == 0) {
        return false;
    }
    out.width = topo.width;
    out.height = topo.height;
    out.pitch = topo.pitch;
    out.bpp = topo.bpp;
    out.cols = topo.width / 8U;
    const uint32_t rows = topo.height / 16U;
    out.rows = rows > STATUS_BAR_ROWS ? rows - STATUS_BAR_ROWS : rows;
    return out.cols != 0 && out.rows != 0;
}

bool ensure_bound() noexcept {
    if (!sdf::pd_owns_device(sdf::PdRole::FB)) {
        return false;
    }
    if (pd_registry::role_pid(sdf::PdRole::FB) == 0 ||
        !pd_registry::role_alive(sdf::PdRole::FB)) {
        return false;
    }
    return resolve_console();
}

uint64_t shm_epoch_rejects() noexcept {
    return __atomic_load_n(&s_epoch_rejects, __ATOMIC_RELAXED);
}

void capture_begin(char *buf, size_t size) noexcept {
    s_capture_buf = buf;
    s_capture_size = size;
    s_capture_pos = 0;
    if (buf != nullptr && size != 0) {
        buf[0] = '\0';
    }
}

void capture_end() noexcept {
    s_capture_buf = nullptr;
    s_capture_size = 0;
    s_capture_pos = 0;
}

bool test_hold(bool hold) noexcept {
    if (!resolve_console() || s_ring_phys == 0) {
        return false;
    }
    auto *hdr = reinterpret_cast<shm::SharedRingHeader *>(
        arch::HHDM_OFFSET + s_ring_phys);
    if (!shm::shm_ring_valid(hdr)) {
        return false;
    }
    __atomic_store_n(&hdr->drain_hold, hold ? 1ULL : 0ULL,
                     __ATOMIC_RELEASE);
    return true;
}

uint64_t test_ring_phys() noexcept {
    if (!resolve_console()) {
        return 0;
    }
    return s_ring_phys;
}

bool test_pump() noexcept {
    if (!resolve_console()) {
        return false;
    }
    const uint64_t pid = pd_registry::role_pid(sdf::PdRole::FB);
    if (pid == 0 || !pd_registry::role_alive(sdf::PdRole::FB)) {
        return false;
    }
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return false;
    }
    driver_client::DriverRpc req{};
    req.op = static_cast<uint8_t>(driver_client::DrvOp::PRESENT);
    req.owner_id = static_cast<uint32_t>(cur->id);
    req.owner_gen = cur->generation;
    req.epoch = pd_registry::epoch();
    driver_client::DriverRpc reply{};
    return driver_client::pd_rpc(sdf::PdRole::FB, req, reply) &&
           reply.status == 0 && reply.arg0 == 1;
}

namespace {

sync::SpinLock s_async_lock{};
struct AsyncSlot {
    char text[kLineMax] = {};
    uint8_t len = 0;
};
AsyncSlot s_async_slots[kQueueDepth] = {};
size_t s_async_head = 0;
size_t s_async_tail = 0;
size_t s_async_count = 0;
char s_async_prefix[kMaxPrefixes][kPrefixMax] = {};
bool s_async_prefix_used[kMaxPrefixes] = {};
bool s_async_sealed = false;
size_t s_async_dropped = 0;
size_t s_async_dropped_seen = 0;
size_t s_async_truncated = 0;
size_t s_async_rejected = 0;

void async_seed_prefixes() noexcept {
    static const char *const kSeed[] = {"ELF", "KILL", "TST", "EXIT"};
    for (size_t idx = 0;
         idx < sizeof(kSeed) / sizeof(kSeed[0]) && idx < kMaxPrefixes; ++idx) {
        size_t pos = 0;
        for (const char *src = kSeed[idx];
             *src != '\0' && pos < kPrefixMax - 1; ++src) {
            s_async_prefix[idx][pos++] = *src;
        }
        s_async_prefix[idx][pos] = '\0';
        s_async_prefix_used[idx] = true;
    }
}

} // namespace

bool async_emit(AsyncTag tag, const char *line) noexcept {
    sync::IrqSpinLockGuard guard(s_async_lock);
    if (!s_async_prefix_used[0]) {
        async_seed_prefixes();
    }
    if (line == nullptr) {
        ++s_async_rejected;
        return false;
    }
    const auto id = static_cast<uint8_t>(tag);
    if (id >= static_cast<uint8_t>(AsyncTag::Count) ||
        !s_async_prefix_used[id]) {
        ++s_async_rejected;
        return false;
    }
    if (s_async_count >= kQueueDepth) {
        ++s_async_dropped;
        return false;
    }
    AsyncSlot *slot = &s_async_slots[s_async_tail];
    size_t pos = 0;
    slot->text[pos++] = '[';
    for (size_t idx = 0; s_async_prefix[id][idx] != '\0' &&
                         pos < kLineMax - 1;
         ++idx) {
        slot->text[pos++] = s_async_prefix[id][idx];
    }
    slot->text[pos++] = ']';
    if (pos < kLineMax - 1) {
        slot->text[pos++] = ' ';
    }
    bool truncated = false;
    for (const char *src = line; *src != '\0'; ++src) {
        if (pos >= kLineMax - 1) {
            truncated = true;
            break;
        }
        slot->text[pos++] = *src;
    }
    if (truncated) {
        slot->text[kLineMax - 2] = '.';
        slot->text[kLineMax - 3] = '.';
        slot->text[kLineMax - 4] = '.';
        ++s_async_truncated;
    }
    slot->text[pos < kLineMax ? pos : kLineMax - 1] = '\0';
    slot->len =
        static_cast<uint8_t>(pos < kLineMax ? pos : kLineMax - 1);
    s_async_tail = (s_async_tail + 1) % kQueueDepth;
    ++s_async_count;
    return true;
}

bool async_pop(char *out, size_t cap) noexcept {
    if (out == nullptr || cap == 0) {
        return false;
    }
    sync::IrqSpinLockGuard guard(s_async_lock);
    if (s_async_count == 0) {
        return false;
    }
    AsyncSlot *slot = &s_async_slots[s_async_head];
    size_t take = slot->len;
    if (take > cap - 1) {
        take = cap - 1;
    }
    for (size_t idx = 0; idx < take; ++idx) {
        out[idx] = slot->text[idx];
    }
    out[take] = '\0';
    slot->len = 0;
    s_async_head = (s_async_head + 1) % kQueueDepth;
    --s_async_count;
    return true;
}

bool async_pending() noexcept {
    sync::IrqSpinLockGuard guard(s_async_lock);
    return s_async_count != 0;
}

size_t async_take_dropped() noexcept {
    sync::IrqSpinLockGuard guard(s_async_lock);
    const size_t delta = s_async_dropped - s_async_dropped_seen;
    s_async_dropped_seen = s_async_dropped;
    return delta;
}

size_t async_dropped_count() noexcept {
    sync::IrqSpinLockGuard guard(s_async_lock);
    return s_async_dropped;
}

size_t async_truncated_count() noexcept {
    sync::IrqSpinLockGuard guard(s_async_lock);
    return s_async_truncated;
}

size_t async_rejected_count() noexcept {
    sync::IrqSpinLockGuard guard(s_async_lock);
    return s_async_rejected;
}

uint8_t async_register_prefix(const char *prefix) noexcept {
    if (prefix == nullptr) {
        return kNoPrefix;
    }
    sync::IrqSpinLockGuard guard(s_async_lock);
    if (!s_async_prefix_used[0]) {
        async_seed_prefixes();
    }
    if (s_async_sealed) {
        ++s_async_rejected;
        return kNoPrefix;
    }
    for (uint8_t id = 0; id < kMaxPrefixes; ++id) {
        if (!s_async_prefix_used[id]) {
            size_t pos = 0;
            for (const char *src = prefix;
                 *src != '\0' && pos < kPrefixMax - 1; ++src) {
                s_async_prefix[id][pos++] = *src;
            }
            s_async_prefix[id][pos] = '\0';
            s_async_prefix_used[id] = true;
            return id;
        }
    }
    ++s_async_rejected;
    return kNoPrefix;
}

void async_seal() noexcept {
    sync::IrqSpinLockGuard guard(s_async_lock);
    s_async_sealed = true;
}

bool async_sealed() noexcept {
    sync::IrqSpinLockGuard guard(s_async_lock);
    return s_async_sealed;
}

void async_reset_for_test() noexcept {
    sync::IrqSpinLockGuard guard(s_async_lock);
    s_async_head = 0;
    s_async_tail = 0;
    s_async_count = 0;
    for (size_t idx = 0; idx < kQueueDepth; ++idx) {
        s_async_slots[idx].len = 0;
    }
    for (size_t idx = static_cast<size_t>(AsyncTag::Count);
         idx < kMaxPrefixes; ++idx) {
        s_async_prefix_used[idx] = false;
    }
    s_async_sealed = false;
    s_async_dropped = 0;
    s_async_dropped_seen = 0;
    s_async_truncated = 0;
    s_async_rejected = 0;
}

void snapshot_reset() noexcept {
    s_capture_buf = nullptr;
    s_capture_size = 0;
    s_capture_pos = 0;
    if (s_ring_phys != 0) {
        auto *hdr = reinterpret_cast<shm::SharedRingHeader *>(
            arch::HHDM_OFFSET + s_ring_phys);
        if (shm::shm_ring_valid(hdr)) {
            __atomic_store_n(&hdr->head, 0ULL, __ATOMIC_RELEASE);
            __atomic_store_n(&hdr->tail, 0ULL, __ATOMIC_RELEASE);
            __atomic_store_n(&hdr->wake_flag, 0ULL, __ATOMIC_RELEASE);
            __atomic_store_n(&hdr->drain_hold, 0ULL, __ATOMIC_RELEASE);
        }
    }
    s_ring_phys = 0;
    s_ring_pages = 0;
    s_status_phys = 0;
    s_status_pages = 0;
    s_ring_bound_epoch = 0;
    s_bind_epoch = 0;
    s_failed_epoch = 0;
    s_failed_pid = 0;
    s_bound = false;
    s_ring_ok = false;
    kernel::log::console_drain_owner_reset();
}

uint64_t wake_sent() noexcept {
    return __atomic_load_n(&s_wake_sent, __ATOMIC_RELAXED);
}

uint64_t wake_failed() noexcept {
    return __atomic_load_n(&s_wake_failed, __ATOMIC_RELAXED);
}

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
    // A test may intentionally disable preemption (set_preemptible(false));
    // the tick then skips dispatch, so the serial PD can never run and a
    // blocking flush/ack would deadlock until snapshot_restore restores the
    // scheduler mode (#766).  Skip the RPC in that state.  A disarmed arch
    // timer (#777) also fails closed inside tx_flush_ack().
    if (!Scheduler::is_preemptible())
        return;
    if (sdf::pd_owns_device(sdf::PdRole::SERIAL)) {
        (void)serial_client::tx_flush_ack(5000);
    }
}

} // namespace test_verdict
} // namespace kernel::log
