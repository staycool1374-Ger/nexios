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
/// @brief Deferred console wire output (issue #718, INV-CONS-1/2/3/4).

#include <kernel/log/console_tx.hpp>

#include <kernel/arch/cpu_context.hpp>
#include <kernel/arch/hal/io.hpp>
#include <kernel/arch/hal/irq_guard.hpp>
#include <kernel/arch/qemu_debugcon.hpp>
#include <kernel/arch/serial.hpp>
#include <kernel/nexios_config.h>
#include <kernel/sync/spinlock_order.hpp>
#include <kernel/task/scheduler.hpp>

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
///        baud pacing that warps microsecond-scale timing); otherwise the
///        UART.  Never re-enters Logger or takes a lock.
void wire_putc(char c) noexcept {
#if defined(CONFIG_ARCH_X86_64)
#if CONFIG_DEADLINE_MONITOR_TASK
    if (Scheduler::is_test_active()) {
        arch::QemuDebugcon::putc(c);
        __atomic_fetch_add(&s_wire, 1ULL, __ATOMIC_RELAXED);
        return;
    }
#endif
    arch::Serial::putchar(c);
#else
    arch::Serial::putchar(c);
#endif
    __atomic_fetch_add(&s_wire, 1ULL, __ATOMIC_RELAXED);
}

void wire_puts(const char *s) noexcept {
    if (!s) return;
#if defined(CONFIG_ARCH_X86_64)
#if CONFIG_DEADLINE_MONITOR_TASK
    if (Scheduler::is_test_active()) {
        arch::QemuDebugcon::write(s);
        for (const char *p = s; *p; ++p)
            __atomic_fetch_add(&s_wire, 1ULL, __ATOMIC_RELAXED);
        return;
    }
#endif
    arch::Serial::puts(s);
#else
    arch::Serial::puts(s);
#endif
    for (const char *p = s; *p; ++p)
        __atomic_fetch_add(&s_wire, 1ULL, __ATOMIC_RELAXED);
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
