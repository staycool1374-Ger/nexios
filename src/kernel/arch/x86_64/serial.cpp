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

/// @file serial.cpp
/// @brief Serial (UART 16550) driver — provides early kernel debug output over
/// COM1.

#include <kernel/arch/serial.hpp>
#include <kernel/arch/hal/io.hpp>
#include <constants.hpp>

// Bounded-wait bounds (FLAW-08): a dead/hung COM1 must never hang the core.
// A working 16550 sets THRE/LSR within microseconds, so these are bounds,
// not spin targets. TX bound is the shared arch::kSerialTxWaitIters
// (single source of truth, see src/kernel/arch/serial.hpp).
static constexpr int SERIAL_TX_WAIT_ITERS = arch::kSerialTxWaitIters;
static constexpr int SERIAL_RX_WAIT_ITERS = 1000000;

namespace arch {

/// @brief Total characters written to the serial console since boot.  The
///        interactive shell snapshots this to detect async background output.
static volatile uint64_t s_serial_write_count = 0;

/// @brief Initialise the serial port (COM1) at 115200 baud, 8N1.
void Serial::init() {
    outb(arch::COM1 + 1, 0x00);
    outb(arch::COM1 + 3, 0x80);
    outb(arch::COM1 + 0, 0x01);
    outb(arch::COM1 + 1, 0x00);
    outb(arch::COM1 + 3, 0x03);
    outb(arch::COM1 + 2, 0xC7);
    outb(arch::COM1 + 4, 0x0B);
    outb(arch::COM1 + 4, 0x0F);
}

/// @brief Write a single character to the serial port.
/// Automatically expands '\n' to "\r\n" for carriage-return line-feed.
/// @param c Character to transmit.
///
/// Issue #386 item 2 (documented-and-accepted, NOT locked — explicit):
/// concurrent CPUs can interleave bytes on the wire (cosmetic only).
/// A spinlock here would trade a cosmetic artifact for a crash-path
/// liveness hazard: this putchar runs on the panic / first-chance-halt
/// / ISR diagnostic paths, where blocking on a cross-CPU lock wedges
/// frame emission if the holding CPU dies mid-byte (fail-open
/// diagnostics are worse than interleaved ones). Entry integrity for
/// the persisted log is owned by the RingBuffer CAS claim (#386 item
/// 1); per-byte volume stays observable via s_serial_write_count.
void Serial::putchar(char c) {
    if (c == '\n') {
        int i = 0;
        for (i = 0; i < SERIAL_TX_WAIT_ITERS; ++i) {
            if ((inb(arch::COM1 + 5) & 0x20) != 0)
                break;
            arch::pause();
        }
        if (i < SERIAL_TX_WAIT_ITERS)
            outb(arch::COM1, '\r');
    }
    int i = 0;
    for (i = 0; i < SERIAL_TX_WAIT_ITERS; ++i) {
        if ((inb(arch::COM1 + 5) & 0x20) != 0)
            break;
        arch::pause();
    }
    if (i < SERIAL_TX_WAIT_ITERS) {
        outb(arch::COM1, c);
        __atomic_fetch_add(&s_serial_write_count, 1U, __ATOMIC_RELAXED);
    }
}

/// @brief Total characters written to the serial console since boot.
uint64_t Serial::write_count() noexcept {
    return __atomic_load_n(&s_serial_write_count, __ATOMIC_RELAXED);
}

/// @brief Read a single character from the serial port.
/// @return The received character, or '\\0' when no data arrives within the
///         bounded wait (FLAW-08 — never hangs).
char Serial::getchar() {
#if CONFIG_DRIVER_PD_SERIAL
    // #476 S1: serial-pd owns the UART RX path; raw polling is PD-off
    // only (emergency TX putchar/puts stay raw).
    return '\0';
#else
    int i = 0;
    for (i = 0; i < SERIAL_RX_WAIT_ITERS; ++i) {
        if ((inb(arch::COM1 + 5) & 0x01) != 0)
            break;
        arch::pause();
    }
    if (i >= SERIAL_RX_WAIT_ITERS)
        return '\0'; // no data (not a valid console character)
    return static_cast<char>(inb(arch::COM1));
#endif
}

/// @brief Non-blocking receive poll (issue #245).
/// @param[out] c Oldest pending RX byte when data is ready.
/// @return True iff the LSR data-ready bit was set and c holds a byte.
bool Serial::poll_getchar(char &c) {
#if CONFIG_DRIVER_PD_SERIAL
    (void)c;
    return false;
#else
    if ((inb(arch::COM1 + 5) & 0x01) == 0)
        return false;
    c = static_cast<char>(inb(arch::COM1));
    return true;
#endif
}

/// @brief Write a null-terminated string to the serial port.
/// @param s Null-terminated string to transmit.
void Serial::puts(const char *s) {
    while (*s)
        putchar(*s++);
}

} // namespace arch
