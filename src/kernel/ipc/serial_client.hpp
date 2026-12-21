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

/// @file serial_client.hpp
/// @brief Kernel serial-PD client (issue #476 S1): TX ring producer, RX
///        ring consumer, bounded flush/ack, epoch bind/rebind and live
///        state.  Implementation lives in kernel/log/console_tx.cpp.
///
/// Locking/context: steady-state ring pushes/pops are lock-free SPSC
/// operations (safe from safe-point drain paths).  Binding (BIND_CAP RPC)
/// and flush ack are task-context only and fail closed in ISR/tick/panic
/// or when no task context exists; callers fall back to the raw UART
/// emergency/boot/PD-dead path.

#include <types.hpp>
#include <kernel/nexios_config.h>

namespace kernel {
namespace serial_client {

/// @brief Push @p len bytes into the serial TX ring (packs 7 bytes per
///        8 B element, drops counted past a full ring, never blocks).
/// @return true when the live PD channel accepted/took the bytes (even
///         with counted drops); false when no live channel (PD off /
///         unbound / dead / emergency) so the caller uses raw UART.
bool tx_write(const char *data, uint64_t len) noexcept;

/// @brief Push one byte into the TX ring without any binding RPC (lock-
///        free cached-ring push).  Used by lock-free debug/verdict sinks.
bool try_tx_putc(char c) noexcept;

/// @brief Task-context bind/rebind of the serial PD caps for the current
///        proxy epoch (BIND_CAP descriptors).  Idempotent per epoch.
bool ensure_bound() noexcept;

/// @brief Consume one raw UART RX byte from the serial-pd RX ring.
///        Task-context bind if not yet bound; fail closed when the PD
///        owns the UART but no ring is live (never reads the raw port).
bool rx_poll_byte(char &out) noexcept;

/// @brief True when the TX ring channel is live for the current epoch.
bool tx_live() noexcept;
/// @brief True when the RX ring channel is live for the current epoch.
bool rx_live() noexcept;

/// @brief Bounded task-context flush + PD acknowledgement before
///        qemu_debug_exit (serial-pd drains the ring before replying).
bool tx_flush_ack(uint64_t timeout_ticks) noexcept;

/// @brief Lifetime dropped-byte counter (backpressure evidence).
uint64_t tx_dropped() noexcept;
/// @brief Lifetime ring-epoch reject counter (peer rebind diagnostics).
uint64_t shm_epoch_rejects() noexcept;

/// @brief Monotonic TX byte sequence for shell prompt-resync guards
///        (replaces arch::Serial::write_count in migrated callers).
uint64_t tx_sequence() noexcept;
/// @brief Count raw/emergency wire bytes emitted outside the PD ring.
void note_wire_bytes(uint64_t count) noexcept;

/// @brief Quiesce hook for exact producer tests: hold/release PD drain.
bool tx_test_hold(bool hold) noexcept;
/// @brief Producer-resolved ring phys (test-only; 0 when unusable).
uint64_t tx_test_phys() noexcept;

} // namespace serial_client
} // namespace kernel
