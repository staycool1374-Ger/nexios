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

/// @file serial_input.cpp
/// @brief Serial-injected key decoder (issues #355, #407). Ring core is
///        compiled on all arches (x86_64 included since #407: the shell
///        consumes UART RX through the ring everywhere); only the
///        arch::Keyboard facade stays non-x86 (x86_64 owns the i8042
///        Keyboard implementation).

#include <kernel/input/serial_input.hpp>
#include <kernel/input/input_clients.hpp>
#include <kernel/arch/hal/serial.hpp>
#include <kernel/arch/hal/keyboard.hpp>
#include <kernel/nexios_config.h>
#include <kernel/sync/spsc_ring.hpp>
#include <kernel/ipc/serial_client.hpp>
#include <kernel/ipc/pd_registry.hpp>
#include <kernel/ipc/iocd_client.hpp>
#include <kernel/ipc/ipc.hpp>
#include <kernel/ipc/shm_ring.hpp>
#include <kernel/ipc/driver_client.hpp>
#include <kernel/memory/address.hpp>
#include <kernel/task/boot_sdf.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <logger.hpp>

namespace kernel::input::serial {

namespace {

// Strict SPSC: producer = shell pump / harness inject; consumer =
// shell/readline/tests. Static storage, no allocation, no locks.
// NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
static SPSCRing<char, kRingSize> s_ring;
static size_t s_dropped = 0;
static size_t s_overrun = 0;
// #545 follow-up input-loss hunt: bytes destroyed by reset() since boot
// (monotonic; reset() never zeroes this one, unlike dropped/overrun).
static size_t s_discarded_on_reset = 0;
static bool s_loopback_active = false;
#if defined(CONFIG_DEBUG) && defined(CONFIG_ARCH_RISCV64) &&                \
    !CONFIG_DRIVER_PD_SERIAL
static uint8_t s_mcr_saved = 0;
#endif

/// @brief Normalize one raw UART byte into the ring.
/// NUL is dropped (never a key); DEL becomes backspace; CR/LF both
/// become newline; control/high bytes pass through verbatim (a UART
/// has no modifier channel — Ctrl arrives as 0x01-0x1A, never sticky).
void push_decoded(uint8_t byte) {
    char out = 0;
    bool emit = true;
    if (byte == 0x00) {
        emit = false; // NUL: dropped, counts below
    } else if (byte == 0x0D || byte == 0x0A) {
        out = '\n';
    } else if (byte == 0x08 || byte == 0x7F) {
        out = '\b';
    } else if (byte == 0x09) {
        out = '\t';
    } else {
        out = static_cast<char>(byte);
    }
    if (!emit) {
        ++s_dropped;
        return;
    }
    if (!s_ring.try_push(out)) {
        // Reachable exhaustion (paste burst over 255 while the shell naps):
        // fail-closed drop + count, never block, never ENSURE. Throttled
        // log: first drop, then every 256th (task context only — pump()
        // never runs in an ISR, and Logger::warn is ring-buffered).
        ++s_dropped;
        ++s_overrun;
        static constexpr size_t kOverrunLogEvery = 256;
        if ((s_overrun & (kOverrunLogEvery - 1)) == 1)
            kernel::Logger::warn("serial rx overrun: dropped=%zu",
                                 s_overrun);
    }
}

} // namespace

void reset() {
    // #545 follow-up input-loss hunt: count what the reset destroys
    // (monotonic; the existing dropped/overrun zeroing below is unchanged
    // and still asserted by tests).
    const char *queued_data = nullptr;
    size_t queued_len = 0;
    peek_slice(queued_data, queued_len);
    s_discarded_on_reset += queued_len;
    s_ring.reset();
    s_dropped = 0;
    s_overrun = 0;
    s_loopback_active = false;
}

size_t inject(const char *bytes, size_t len) {
    if (!bytes)
        return 0;
    size_t accepted = 0;
    for (size_t idx = 0; idx < len; ++idx) {
        size_t before = s_dropped;
        push_decoded(static_cast<uint8_t>(bytes[idx]));
        if (s_dropped == before)
            ++accepted;
    }
    return accepted;
}

size_t pump() {
    if (s_loopback_active)
        return 0;
    size_t pushed = 0;
    for (size_t idx = 0; idx < kPumpBudget; ++idx) {
        char byte = 0;
#if CONFIG_DRIVER_PD_SERIAL
        // #476 S1: serial-pd owns the UART; consume its RX ring only
        // (raw UART polling is PD-off/emergency only).
        if (!kernel::serial_client::rx_poll_byte(byte))
            break;
#else
        if (!arch::Serial::poll_getchar(byte))
            break;
#endif
        size_t before = s_dropped;
        push_decoded(static_cast<uint8_t>(byte));
        if (s_dropped == before)
            ++pushed;
    }
    return pushed;
}

bool pop(char &out) {
    return s_ring.try_pop(out);
}

size_t dropped_count() {
    return s_dropped;
}

size_t overrun_count() {
    return s_overrun;
}

size_t discarded_on_reset() {
    return s_discarded_on_reset;
}

size_t readable() {
    const char *data = nullptr;
    size_t len = 0;
    peek_slice(data, len);
    return len;
}

bool peek_slice(const char *&data, size_t &len) {
    SPSCRing<char, kRingSize>::Slice slice =
        s_ring.peek_slice(kRingSize);
    data = slice.data;
    len = slice.len;
    return len != 0;
}

size_t consume(size_t count) {
    return s_ring.consume(count);
}

bool loopback_begin() {
#if CONFIG_DRIVER_PD_SERIAL
    // #476 S1: serial-pd owns the UART; the kernel MCR seam is gated off
    // under PD ownership (PD loopback test RPC is the S1+ path).
    return false;
#elif !defined(CONFIG_DEBUG)
    return false;
#elif !defined(CONFIG_ARCH_RISCV64)
    return false;
#else
    if (s_loopback_active)
        return false;
    uint8_t current = arch::Serial::uart_mcr();
    if ((current & arch::Serial::UART_MCR_LOOP) != 0)
        return false; // foreign LOOP bit — not ours to own
    arch::Serial::uart_mcr_set(
        static_cast<uint8_t>(current | arch::Serial::UART_MCR_LOOP));
    if (arch::Serial::uart_mcr() !=
        static_cast<uint8_t>(current | arch::Serial::UART_MCR_LOOP)) {
        arch::Serial::uart_mcr_set(current);
        return false;
    }
    s_mcr_saved = current;
    arch::Serial::uart_drain_rx();
    s_loopback_active = true;
    return true;
#endif
}

void loopback_end() {
#if defined(CONFIG_DEBUG) && defined(CONFIG_ARCH_RISCV64) &&                \
    !CONFIG_DRIVER_PD_SERIAL
    if (!s_loopback_active)
        return;
    arch::Serial::uart_mcr_set(s_mcr_saved);
    s_loopback_active = false;
    arch::Serial::uart_drain_rx();
#endif
}

bool loopback_active() {
    return s_loopback_active;
}

bool capture_suspended() {
    return s_loopback_active;
}

} // namespace kernel::input::serial

// ---------------------------------------------------------------------------
// Canonical input clients (#476 S1): serial RX ring + keyboard input.
// ---------------------------------------------------------------------------
namespace kernel::input_clients {

namespace {

bool g_kbd_bound = false;
uint32_t g_kbd_bind_epoch = 0;
uint64_t g_kbd_phys = 0;
uint64_t g_kbd_pages = 0;
uint32_t g_kbd_epoch = 0;
uint64_t g_kbd_bound_epoch = 0;
bool g_kbd_ring_bound = false;
uint8_t g_kbd_pending[sdf::kSerialTxRingElemSize] = {};
uint8_t g_kbd_pending_len = 0;
uint8_t g_kbd_pending_idx = 0;

bool ensure_kbd_bound() noexcept {
    if (!sdf::pd_owns_device(sdf::PdRole::KBD)) {
        return false;
    }
    const uint32_t epoch = pd_registry::epoch();
    if (g_kbd_bound && g_kbd_bind_epoch == epoch) {
        return true;
    }
    if (Scheduler::current_task() == nullptr ||
        kernel::isr_nesting_own() != 0) {
        return false;
    }
    if (!driver_client::pd_bind_caps(sdf::PdRole::KBD)) {
        return false;
    }
    g_kbd_bound = true;
    g_kbd_bind_epoch = epoch;
    g_kbd_epoch = 0;
    g_kbd_ring_bound = false;
    g_kbd_pending_len = 0;
    g_kbd_pending_idx = 0;
    return true;
}

bool resolve_kbd_ring() noexcept {
    const uint32_t epoch = pd_registry::epoch();
    if (g_kbd_phys != 0 && g_kbd_epoch == epoch) {
        return true;
    }
    g_kbd_phys = 0;
    g_kbd_pages = 0;
    g_kbd_ring_bound = false;
    g_kbd_pending_len = 0;
    g_kbd_pending_idx = 0;
    uint64_t idx = 0;
    pd_registry::CapRecord rec{};
    if (!pd_registry::find_role_cap_by_tag(sdf::PdRole::KBD,
                                           sdf::CapTag::KBD_INPUT, idx,
                                           rec)) {
        return false;
    }
    if (rec.addr == 0 || rec.pages == 0) {
        return false;
    }
    auto *hdr = reinterpret_cast<shm::SharedRingHeader *>(
        arch::HHDM_OFFSET + rec.addr);
    if (!shm::shm_ring_valid(hdr)) {
        return false;
    }
    g_kbd_phys = rec.addr;
    g_kbd_pages = rec.pages;
    g_kbd_bound_epoch = shm::shm_ring_epoch(hdr);
    g_kbd_epoch = epoch;
    g_kbd_ring_bound = true;
    return true;
}

bool kbd_pd_pop(char &out) noexcept {
    if (!ensure_kbd_bound()) {
        return false;
    }
    if (g_kbd_pending_idx < g_kbd_pending_len) {
        out = static_cast<char>(g_kbd_pending[g_kbd_pending_idx++]);
        return true;
    }
    if (!resolve_kbd_ring()) {
        return false;
    }
    auto *hdr = reinterpret_cast<shm::SharedRingHeader *>(
        arch::HHDM_OFFSET + g_kbd_phys);
    if (!shm::shm_ring_valid(hdr)) {
        return false;
    }
    if (!shm::shm_ring_epoch_ok(hdr, g_kbd_bound_epoch)) {
        g_kbd_epoch = 0;
        g_kbd_ring_bound = false;
        g_kbd_pending_len = 0;
        g_kbd_pending_idx = 0;
        return false;
    }
    uint8_t elem[sdf::kSerialTxRingElemSize] = {};
    uint8_t *data_base = reinterpret_cast<uint8_t *>(
        arch::HHDM_OFFSET + g_kbd_phys + arch::PAGE_SIZE);
    for (int attempt = 0; attempt < 8; ++attempt) {
        if (!shm::shm_ring_pop(hdr, data_base, elem)) {
            return false;
        }
        const uint8_t n = elem[0];
        if (n == 0 || n > sdf::kSerialTxRingElemSize - 1) {
            continue; // malformed element: skip (bounded)
        }
        for (uint8_t i = 0; i < n; ++i) {
            g_kbd_pending[i] = elem[1 + i];
        }
        g_kbd_pending_len = n;
        g_kbd_pending_idx = 1;
        out = static_cast<char>(g_kbd_pending[0]);
        return true;
    }
    return false;
}

bool legacy_iocd_keyboard_read(char &out, bool &daemon_up) noexcept {
    daemon_up = false;
    const uint64_t pid = iocd::get_iocd_pid();
    if (pid == 0) {
        return false;
    }
    iocd::Msg req{};
    req.type = iocd::IOCD_KEYBOARD_READ;
    auto *cur = Scheduler::current_task();
    req.args[0] = cur ? cur->id : 0;
    Message send{};
    send.sender_id = req.args[0];
    send.type = req.type;
    send.data_size = sizeof(req);
    __builtin_memcpy(send.data, &req, sizeof(req));
    Message reply{};
    if (!IPC::send_sync(pid, send, reply) ||
        reply.data_size < sizeof(iocd::Reply)) {
        return false; // daemon dying/unreachable: fall through to hardware
    }
    iocd::Reply rpl{};
    __builtin_memcpy(&rpl, reply.data, sizeof(rpl));
    daemon_up = true;
    if (rpl.result == 1) {
        out = static_cast<char>(rpl.data[0]);
        return true;
    }
    return false;
}

void drain_kbd_pd_ring() noexcept {
    if (!ensure_kbd_bound()) {
        return;
    }
    if (!resolve_kbd_ring()) {
        return;
    }
    auto *hdr = reinterpret_cast<shm::SharedRingHeader *>(
        arch::HHDM_OFFSET + g_kbd_phys);
    if (!shm::shm_ring_valid(hdr)) {
        return;
    }
    uint8_t elem[sdf::kSerialTxRingElemSize] = {};
    uint8_t *data_base = reinterpret_cast<uint8_t *>(
        arch::HHDM_OFFSET + g_kbd_phys + arch::PAGE_SIZE);
    for (uint64_t i = 0; i < 4096; ++i) {
        if (!shm::shm_ring_pop(hdr, data_base, elem)) {
            break;
        }
    }
    g_kbd_pending_len = 0;
    g_kbd_pending_idx = 0;
}

} // namespace

size_t pump() noexcept {
    const size_t pushed = input::serial::pump();
    if (sdf::pd_owns_device(sdf::PdRole::KBD)) {
        (void)ensure_kbd_bound();
    }
    return pushed;
}

bool kbd_pop(char &out) noexcept {
    if (sdf::pd_owns_device(sdf::PdRole::KBD)) {
        return kbd_pd_pop(out);
    }
    bool daemon_up = false;
    if (legacy_iocd_keyboard_read(out, daemon_up)) {
        return true;
    }
    if (daemon_up) {
        return false; // daemon up, queue empty: single-ownership invariant
    }
    return arch::Keyboard::getchar(out);
}

bool pop(char &out) noexcept {
    if (input::serial::pop(out)) {
        return true;
    }
    return kbd_pop(out);
}

void flush() noexcept {
    input::serial::reset();
    g_kbd_pending_len = 0;
    g_kbd_pending_idx = 0;
    if (sdf::pd_owns_device(sdf::PdRole::KBD)) {
        drain_kbd_pd_ring();
    } else {
        arch::Keyboard::flush();
    }
}

} // namespace kernel::input_clients

#if !defined(CONFIG_ARCH_X86_64)
// Non-x86 arch::Keyboard: one-line delegates onto the decoder (issue
// #355). handle_irq is a contract-parity no-op — no UART IRQ exists on
// these arches. Modifiers are always false: a UART has no modifier
// channel.
namespace arch {

void Keyboard::init() {
    kernel::input::serial::reset();
}

void Keyboard::handle_irq() {
}

bool Keyboard::getchar(char &c) {
    return kernel::input::serial::pop(c);
}

size_t Keyboard::read(char *buf, size_t len) {
    if (!buf)
        return 0;
    size_t count = 0;
    while (count < len) {
        char c = 0;
        if (!kernel::input::serial::pop(c))
            break;
        buf[count++] = c;
    }
    return count;
}

void Keyboard::flush() {
    kernel::input::serial::reset();
}

size_t Keyboard::pump_serial() {
    return kernel::input::serial::pump();
}

size_t Keyboard::inject_serial(const char *bytes, size_t len) {
    return kernel::input::serial::inject(bytes, len);
}

} // namespace arch

#endif // !CONFIG_ARCH_X86_64
