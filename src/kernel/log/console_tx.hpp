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

/// @file console_tx.hpp
/// @brief Deferred console wire output (issue #718): the Logger's serial /
///        debugcon sink must never block inside a scheduler-lock, spinlock,
///        IrqGuard or ISR context.
///
/// INV-CONS-1: defer_required() is the single predicate; while it is true
///             Logger bytes are enqueued into a bounded lock-free ring (or
///             counted as dropped) and never reach the wire.
/// INV-CONS-2: the ring is fixed static .bss, all accesses are __atomic_*
///             builtins with explicit orderings, capacity-bounded, no lock,
///             no allocation, no unbounded spin.
/// INV-CONS-3: draining happens only at safe points (lock release, dmesg
///             task loop, a safe Logger call), never with a lock held.
/// INV-CONS-4: panic() latches emergency output per CPU; only the panicking
///             CPU bypasses the predicate, and its queued bytes are
///             reclaimed without waiting for the ordinary drainer.

#include <types.hpp>

namespace kernel::log {

/// Ring capacity in bytes (power of two not required: monotonic positions
/// are taken modulo the capacity).
inline constexpr uint64_t kConsoleTxCapacity = 4096;
/// Bounded producer/drainer CAS attempts per byte (never an unbounded spin).
inline constexpr uint64_t kConsoleTxPushAttempts = 4;
/// Maximum bytes an ordinary safe-point drain emits per call.
inline constexpr uint64_t kConsoleTxDrainMaxBytes = 512;

/// @brief True when wire I/O is unsafe right now: IRQs disabled, inside an
///        IrqGuard, an ISR, holding any spinlock, holding scheduler_lock_
///        (own depth or the lock word).  Lock-free, constant time, no side
///        effects.
bool defer_required() noexcept;

/// @brief Emit one byte: direct when safe (after draining any backlog),
///        deferred into the ring when unsafe, direct on an emergency CPU.
void emit_char(char c) noexcept;

/// @brief Emit a NUL-terminated string under the same rules as emit_char.
///        A null pointer is treated as an empty string.
void emit_str(const char *s) noexcept;

/// @brief Drain at most kConsoleTxDrainMaxBytes deferred bytes if this is a
///        safe point (predicate false, ring non-empty, no emergency latch).
///        No-op otherwise.  Takes no lock.
/// @param skip_if_arm_pending When true (release-hook call sites only), skip
///        the drain while a deferred switch arm is published so a BLOCKED
///        zombie context cannot synchronously emit wire bytes; the next
///        post-apply safe point or explicit flush (default false) drains.
void console_flush_safe_point(bool skip_if_arm_pending = false) noexcept;

/// @brief Bounded task-context pre-exit flush (#476 S1): drains the
///        deferred ring and flushes/acks the serial-pd TX ring; must run
///        with interrupts enabled before qemu_debug_exit/arch::cli().
void console_flush_before_exit() noexcept;

/// @brief Panic/halt path (calling CPU only): latch direct output for this
///        CPU and reclaim its queued bytes without waiting for the ordinary
///        drainer.  Other CPUs keep their normal deferral behaviour.
void begin_emergency() noexcept;

/// @brief Bytes currently queued in the ring.
uint64_t pending_bytes() noexcept;

/// @brief Bytes dropped because the ring was full (drop-newest, counted).
uint64_t dropped_bytes() noexcept;

/// @brief Bytes actually handed to the wire sink.
uint64_t wire_bytes() noexcept;

/// @brief True when this CPU is in emergency direct mode.
bool emergency_direct() noexcept;

/// @brief Test-only reset of the ring, counters and this CPU's emergency
///        latch.  Call ONLY when quiescent - no live producer/drainer.
void console_tx_test_reset() noexcept;

} // namespace kernel::log
