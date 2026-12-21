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
/// @brief AArch64 PL011 UART serial driver.

#include <kernel/arch/serial.hpp>
#include <kernel/arch/hal/io.hpp>
#include <constants.hpp>

namespace arch {

#include <kernel/memory/address.hpp>
#define UART_BASE ((volatile uint32_t *)(arch::HHDM_OFFSET + 0x9000000ULL))

#define UART_DR 0x000
#define UART_FR 0x018
#define UART_IBRD 0x024
#define UART_FBRD 0x028
#define UART_LCR_H 0x02C
#define UART_CR 0x030
#define UART_IMSC 0x038
#define UART_ICR 0x044

/// @brief Number of characters written to the console since boot.
/// The interactive shell snapshots this before drawing its prompt (see
/// arch::Serial::write_count contract in arch/hal/serial.hpp).
static volatile uint64_t s_serial_write_count = 0;

// Bounded-poll contracts (issue #66, mirrors x86_64 FLAW-08): the PL011
// status spins below are capped; TX expiry drops the byte, RX expiry
// returns '\0'.  Never an unbounded wait.
static constexpr int SERIAL_TX_WAIT_ITERS = 1000000;
static constexpr int SERIAL_RX_WAIT_ITERS = 1000000;

/// @brief Initialise the PL011 UART at 115200 baud (default QEMU virt config).
/// Disables UART, clears pending interrupts, sets baud rate, enables TX/RX.
void Serial::init() {
    mmio_write32(UART_BASE + UART_CR / 4, 0);
    for (int i = 0; i < 100; ++i)
        asm volatile("nop");
    mmio_write32(UART_BASE + UART_ICR / 4, 0x7FF);
    mmio_write32(UART_BASE + UART_IBRD / 4, 26);
    mmio_write32(UART_BASE + UART_FBRD / 4, 3);
    mmio_write32(UART_BASE + UART_LCR_H / 4, 0x70);
    mmio_write32(UART_BASE + UART_IMSC / 4, 0);
    mmio_write32(UART_BASE + UART_CR / 4, 0x301);
}

/// @brief Write a single character to the serial port.
/// Translates LF to CR+LF. Waits (bounded) for TX FIFO space; drops the
/// byte when the UART never drains.
/// @param[in] c Character to transmit.
void Serial::putchar(char c) {
    if (c == '\n') {
        int i = 0;
        for (i = 0; i < SERIAL_TX_WAIT_ITERS; ++i) {
            if ((mmio_read32(UART_BASE + UART_FR / 4) & (1 << 5)) == 0)
                break;
            arch::pause();
        }
        if (i < SERIAL_TX_WAIT_ITERS)
            mmio_write32(UART_BASE + UART_DR / 4, '\r');
    }
    int i = 0;
    for (i = 0; i < SERIAL_TX_WAIT_ITERS; ++i) {
        if ((mmio_read32(UART_BASE + UART_FR / 4) & (1 << 5)) == 0)
            break;
        arch::pause();
    }
    if (i < SERIAL_TX_WAIT_ITERS) {
        mmio_write32(UART_BASE + UART_DR / 4, c);
        __atomic_fetch_add(&s_serial_write_count, 1U, __ATOMIC_RELAXED);
    }
}

/// @brief Returns the number of characters written to the serial console
///        since boot.
/// @return Character write count.
uint64_t Serial::write_count() noexcept {
    return __atomic_load_n(&s_serial_write_count, __ATOMIC_RELAXED);
}

/// @brief Read a single character from the serial port.
/// Waits (bounded) for RX FIFO data; returns '\0' when nothing arrives.
/// @return The received character (lower 8 bits of data register).
char Serial::getchar() {
#if CONFIG_DRIVER_PD_SERIAL
    // #476 S1: serial-pd owns the UART RX path; raw polling is PD-off
    // only (emergency TX putchar/puts stay raw).
    return '\0';
#else
    int i = 0;
    for (i = 0; i < SERIAL_RX_WAIT_ITERS; ++i) {
        if ((mmio_read32(UART_BASE + UART_FR / 4) & (1 << 4)) == 0)
            break;
        arch::pause();
    }
    if (i >= SERIAL_RX_WAIT_ITERS)
        return '\0'; // no data (not a valid console character)
    return mmio_read32(UART_BASE + UART_DR / 4) & 0xFF;
#endif
}

/// @brief Non-blocking receive poll (issue #245): the interactive shell's
///        only input source on aarch64 (no PS/2, Keyboard is a stub).
///        Zero-wait FR check — never spins, so the shell nap loop keeps its
///        20ms latency bound even when the FIFO is empty.
/// @param[out] c Oldest pending RX byte when the FIFO is non-empty.
/// @return True iff FR.RXFE was clear and c holds a byte.
bool Serial::poll_getchar(char &c) {
#if CONFIG_DRIVER_PD_SERIAL
    (void)c;
    return false;
#else
    if ((mmio_read32(UART_BASE + UART_FR / 4) & (1 << 4)) != 0)
        return false; // RXFE: receive FIFO empty
    c = static_cast<char>(mmio_read32(UART_BASE + UART_DR / 4) & 0xFF);
    return true;
#endif
}

/// @brief Write a null-terminated string to the serial port.
/// @param[in] s Null-terminated string to transmit.
void Serial::puts(const char *s) {
    while (*s)
        putchar(*s++);
}

/// @brief PL011 register snapshot for init-state assertions (issue #355).
/// Read-only: six MMIO reads, no writes, no side effects.
Serial::Pl011Snapshot Serial::pl011_snapshot() {
    Pl011Snapshot snap{};
    snap.fr = mmio_read32(UART_BASE + UART_FR / 4);
    snap.cr = mmio_read32(UART_BASE + UART_CR / 4);
    snap.lcr_h = mmio_read32(UART_BASE + UART_LCR_H / 4);
    snap.ibrd = mmio_read32(UART_BASE + UART_IBRD / 4);
    snap.fbrd = mmio_read32(UART_BASE + UART_FBRD / 4);
    snap.imsc = mmio_read32(UART_BASE + UART_IMSC / 4);
    return snap;
}

} // namespace arch
