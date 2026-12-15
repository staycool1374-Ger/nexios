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

/// @file test_driver.cpp
/// @brief Driver framework tests.

#include <test.hpp>
#include <logger.hpp>
#include <string.hpp>
#include <kernel/driver/driver.hpp>
#include <kernel/driver/iocd.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/ipc/ipc.hpp>
#include <kernel/cap/cap.hpp>
#include <kernel/cap/cap_types.hpp>
#include <kernel/cap/mmio.hpp>
#include <kernel/memory/pmm.hpp>
#include <kernel/memory/vmm.hpp>
#include <kernel/syscall/syscall.hpp>
#include <kernel/test/test_sched_helpers.hpp>
#include <kernel/arch/serial.hpp>
#include <kernel/arch/timer.hpp>
#include <kernel/arch/keyboard.hpp>
#include <kernel/task/boot_sdf.hpp>
#include <kernel/nexios_config.h>
#include <kernel/driver/driver_pds.hpp>
#include <kernel/ipc/shm_ring.hpp>
#include <services/terminal/framebuffer.hpp>

using namespace kernel;

namespace {

/// @brief Single IOCD request/response from a dispatched kernel task
///        (fixture-safe: the daemon replies to args[0], so the caller
///        passes its own live pid; a bogus args[0] would strand the
///        send_sync). Returns the reply result, or -99 on transport
///        failure. data0_out is filled when non-null.
int64_t iocd_roundtrip(uint64_t self_pid, uint64_t type, uint64_t arg1,
                       uint64_t *data0_out) {
    const uint64_t iocd_pid = kernel::iocd::get_iocd_pid();
    if (iocd_pid == 0)
        return -99;
    kernel::iocd::Msg req{};
    req.type = type;
    req.args[0] = self_pid;
    req.args[1] = arg1;
    kernel::Message send{};
    send.sender_id = self_pid;
    send.type = type;
    send.data_size = sizeof(req);
    __builtin_memcpy(send.data, &req, sizeof(req));
    kernel::Message reply{};
    if (!kernel::IPC::send_sync(iocd_pid, send, reply))
        return -99;
    if (reply.data_size < sizeof(kernel::iocd::Reply))
        return -99;
    kernel::iocd::Reply rpl{};
    __builtin_memcpy(&rpl, reply.data, sizeof(rpl));
    if (data0_out != nullptr)
        *data0_out = rpl.data[0];
    return rpl.result;
}

} // namespace

// Runmode: kernel
// Testidea: Tests that an existing driver ("keyboard") can be found by name
// and that a nonexistent driver returns nullptr
// Input: "keyboard" (existing driver name), "nonexistent_driver_xyz"
// (non-existing driver name)
// Expect: DriverRegistry::find("keyboard") returns a non-null pointer with
// name matching "keyboard"; find("nonexistent_driver_xyz") returns nullptr
// Depends: DriverRegistry
JARVIS_TEST(driver_registry_find, "PRE: iocd | POST: none") {
    auto *drv = DriverRegistry::find("keyboard");
    JARVIS_ASSERT(drv != nullptr);
    JARVIS_ASSERT_EQ(0, strcmp(drv->name, "keyboard"));
    drv = DriverRegistry::find("nonexistent_driver_xyz");
    JARVIS_ASSERT(drv == nullptr);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Verifies the driver registry contains at least 4 drivers and
// that both "keyboard" and "timer" are present
// Input: DriverRegistry::count() and DriverRegistry::get(i) for each index
// 0..cnt-1
// Expect: count >= 4, has_kbd == true, has_timer == true
// Depends: DriverRegistry
JARVIS_TEST(driver_registry_count, "PRE: iocd | POST: none") {
    size_t cnt = DriverRegistry::count();
    JARVIS_ASSERT(cnt >= 4);
    bool has_kbd = false, has_timer = false;
    for (size_t i = 0; i < cnt; ++i) {
        auto *d = DriverRegistry::get(i);
        if (d) {
            if (strcmp(d->name, "keyboard") == 0)
                has_kbd = true;
            if (strcmp(d->name, "timer") == 0)
                has_timer = true;
        }
    }
    JARVIS_ASSERT(has_kbd);
    JARVIS_ASSERT(has_timer);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Verifies the IOCD server boots and registers its PID, mirroring
// the vfsd boot pin: the recorded PID is non-zero and resolves to a live
// task. Fails loud if the daemon never registered (fail-closed boot).
// Input: iocd::get_iocd_pid() + Scheduler::find_task(pid)
// Expect: pid != 0 and the task lookup succeeds
// Depends: IOCD server, Scheduler
JARVIS_TEST(iocd_server_boots, "PRE: iocd | POST: none") {
    uint64_t pid = iocd::get_iocd_pid();
    JARVIS_ASSERT(pid != 0);
    auto *task = Scheduler::find_task(pid);
    JARVIS_ASSERT(task != nullptr);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Keyboard path integrated in IOCD end-to-end over live IPC: a
// REAL dispatched kernel task drains the daemon byte queue, then proves the
// empty-queue contract (result 0 + data 0). Serve-path proof (the daemon
// responds, never blocks); decode tables are pinned separately by
// hal_keyboard_decode (24 tests), so this test owns the IPC round-trip.
// Input: dispatched task drives IOCD_KEYBOARD_READ until empty, then one
// final read; harness joins and asserts
// Expect: drain terminates with result 0; final read result 0, data[0] 0;
// zero tracker delta (harness)
// Depends: IOCD server, live IPC, Scheduler
JARVIS_TEST(keyboard_driver_in_iocd, "PRE: iocd | POST: none") {
    static int64_t g_kbd_drain_result = -99;
    static uint64_t g_kbd_drain_data = 1;
    static int64_t g_kbd_final_result = -99;
    static uint64_t g_kbd_final_data = 1;

    auto *t = TaskControlBlock::create(
        []() {
            auto *cur = Scheduler::current_task();
            const uint64_t self = cur ? cur->id : 0;
            uint64_t data = 0;
            int64_t last = -99;
            for (int i = 0; i < 64; ++i) {
                last = iocd_roundtrip(self, iocd::IOCD_KEYBOARD_READ, 0,
                                      &data);
                if (last != 1)
                    break;
            }
            g_kbd_drain_result = last;
            g_kbd_drain_data = data;
            g_kbd_final_result =
                iocd_roundtrip(self, iocd::IOCD_KEYBOARD_READ, 0, &data);
            g_kbd_final_data = data;
        },
        11, 10);
    JARVIS_ASSERT(t != nullptr);
    Scheduler::add_task(*t);
    Scheduler::reschedule();
    kernel::test::wait_for_termination_safe(t);
    kernel::test::terminate_if_live(t);
    Scheduler::drain_zombie_list();

    JARVIS_ASSERT_FMT(g_kbd_drain_result == 0, "drain end: %ld",
                      g_kbd_drain_result);
    JARVIS_ASSERT_EQ(0ULL, g_kbd_drain_data);
    JARVIS_ASSERT_FMT(g_kbd_final_result == 0, "empty read: %ld",
                      g_kbd_final_result);
    JARVIS_ASSERT_EQ(0ULL, g_kbd_final_data);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Serial path via IOCD fails closed: the daemon's serial handlers
// are unimplemented stubs that deny every request. The test pins the
// fail-closed contract (never silent success, never a hang) from a REAL
// dispatched kernel task over live IPC.
// Input: dispatched task drives IOCD_SERIAL_READ + IOCD_SERIAL_WRITE;
// harness joins and asserts
// Expect: both replies arrive with result -1
// Depends: IOCD server, live IPC, Scheduler
JARVIS_TEST(serial_driver_in_iocd, "PRE: iocd | POST: none") {
    static int64_t g_ser_read = -99;
    static int64_t g_ser_write = -99;

    auto *t = TaskControlBlock::create(
        []() {
            auto *cur = Scheduler::current_task();
            const uint64_t self = cur ? cur->id : 0;
            g_ser_read = iocd_roundtrip(self, iocd::IOCD_SERIAL_READ, 0,
                                        nullptr);
            g_ser_write = iocd_roundtrip(self, iocd::IOCD_SERIAL_WRITE, 0,
                                         nullptr);
        },
        11, 10);
    JARVIS_ASSERT(t != nullptr);
    Scheduler::add_task(*t);
    Scheduler::reschedule();
    kernel::test::wait_for_termination_safe(t);
    kernel::test::terminate_if_live(t);
    Scheduler::drain_zombie_list();

    JARVIS_ASSERT_FMT(g_ser_read == -1, "serial read: %ld", g_ser_read);
    JARVIS_ASSERT_FMT(g_ser_write == -1, "serial write: %ld", g_ser_write);
    JARVIS_TEST_PASS();
}

namespace {

/// @brief Daemon round-trip from any kernel task context (fixture-safe:
///        takes the sender pid explicitly since the daemon replies to
///        args[0]). Returns the reply result, or -99 on transport failure.
int64_t drv_mmio_roundtrip(uint64_t self_pid, uint64_t type, uint64_t bar) {
    const uint64_t iocd_pid = kernel::iocd::get_iocd_pid();
    if (iocd_pid == 0)
        return -99;
    kernel::iocd::Msg req{};
    req.type = type;
    req.args[0] = self_pid;
    req.args[1] = bar;
    kernel::Message send{};
    send.sender_id = self_pid;
    send.type = type;
    send.data_size = sizeof(req);
    __builtin_memcpy(send.data, &req, sizeof(req));
    kernel::Message reply{};
    if (!kernel::IPC::send_sync(iocd_pid, send, reply))
        return -99;
    if (reply.data_size < sizeof(kernel::iocd::Reply))
        return -99;
    kernel::iocd::Reply rpl{};
    __builtin_memcpy(&rpl, reply.data, sizeof(rpl));
    return rpl.result;
}

uint64_t g_drv_phys = 0;
uint64_t g_drv_map_va = 0;
uint64_t g_drv_sys_unmap = 0;
int64_t g_drv_reg = -99;
int64_t g_drv_map = -99;
int64_t g_drv_unmap = -99;
int64_t g_drv_unreg = -99;

} // namespace

// Runmode: kernel
// Testidea: Driver MMIO end-to-end across both layers (issue #303 item
//           4): a fixture driver registers with the live iocd, gets a
//           policy grant for bar 0, installs a REAL MEMORY MmioCap for a
//           PMM test page, maps it via SYS_MMIO_MAP in its own cspace,
//           then unwinds everything (UNMAP, daemon UNMAP, UNREGISTER).
//           The daemon authorizes WHO/WHICH (policy); the kernel
//           enforces WHAT via caps — no cap passes through the daemon
//           (documented split; kernel PTE teardown stays with drain_task).
// Input: dispatched fixture task drives register → daemon-MAP → cap
//        install → SYS_MMIO_MAP → SYS_MMIO_UNMAP → daemon-UNMAP →
//        UNREGISTER; harness joins and asserts.
// Expect: all daemon results 0; VA in the user MMIO window; sys unmap 0;
//         MmioUserMap live_count 0; zero tracker delta (harness).
// Depends: iocd policy handler, MmioCap, MmioUserMap, live IPC.
JARVIS_TEST(driver_server_mmio_via_caps, "PRE: iocd | POST: none") {
    g_drv_phys = PMM::alloc_user_page();
    JARVIS_ASSERT(g_drv_phys != 0);
    g_drv_map_va = 0;
    g_drv_sys_unmap = 0;
    g_drv_reg = -99;
    g_drv_map = -99;
    g_drv_unmap = -99;
    g_drv_unreg = -99;

    auto *t = TaskControlBlock::create(
        []() {
            auto *cur = Scheduler::current_task();
            const uint64_t self = cur ? cur->id : 0;
            // Policy leg: register + grant over live IPC.
            iocd::Msg reg{};
            reg.type = iocd::IOCD_REGISTER_DEVICE;
            reg.args[0] = self;
            reg.args[1] = 0;
            __builtin_memcpy(&reg.args[2], "drv-mmio", 9);
            Message sreg{};
            sreg.sender_id = self;
            sreg.type = iocd::IOCD_REGISTER_DEVICE;
            sreg.data_size = sizeof(reg);
            __builtin_memcpy(sreg.data, &reg, sizeof(reg));
            Message rreg{};
            if (IPC::send_sync(iocd::get_iocd_pid(), sreg, rreg) &&
                rreg.data_size >= sizeof(iocd::Reply)) {
                iocd::Reply rr{};
                __builtin_memcpy(&rr, rreg.data, sizeof(rr));
                g_drv_reg = rr.result;
            }
            g_drv_map = drv_mmio_roundtrip(self, iocd::IOCD_MMIO_MAP, 0);
            // Mechanism leg: real cap + syscall dispatch in own cspace.
            if (g_drv_reg == 0 && g_drv_map == 0 && cur != nullptr) {
                cur->ensure_cspace();
                cap::CNode *cs = cur->get_cspace();
                auto *mmio = cap::MmioCap::create(
                    g_drv_phys, arch::PAGE_SIZE,
                    arch::PciBarType::MEMORY_32);
                if (mmio != nullptr) {
                    int s = cs->install(mmio, cap::CapType::Mmio,
                                        cap::CapRights::WRITE);
                    if (s >= 0) {
                        uint64_t h = cap::encode_handle(
                            cs->cspace_id, static_cast<uint32_t>(s),
                            cs->slot_gen(static_cast<uint32_t>(s)));
                        g_drv_map_va = Syscall::handle(
                            static_cast<uint64_t>(SyscallNumber::MMIO_MAP),
                            h, 0, 0, 0, nullptr);
                        if (g_drv_map_va != static_cast<uint64_t>(-1)) {
                            g_drv_sys_unmap = Syscall::handle(
                                static_cast<uint64_t>(
                                    SyscallNumber::MMIO_UNMAP),
                                g_drv_map_va, 0, 0, 0, nullptr);
                        }
                        cs->remove(static_cast<uint32_t>(s));
                    }
                    mmio->release();
                }
            }
            g_drv_unmap =
                drv_mmio_roundtrip(self, iocd::IOCD_MMIO_UNMAP, 0);
            g_drv_unreg = drv_mmio_roundtrip(
                self, iocd::IOCD_UNREGISTER_DEVICE, 0);
            Scheduler::terminate(*cur, 0);
        },
        11, 10);
    JARVIS_ASSERT(t != nullptr);
    JARVIS_ASSERT(t->get_page_table() != 0);
    Scheduler::add_task(*t);
    Scheduler::reschedule();
    kernel::test::wait_for_termination_safe(t);
    Scheduler::drain_zombie_list();

    JARVIS_ASSERT_FMT(g_drv_reg == 0, "register: %ld", g_drv_reg);
    JARVIS_ASSERT_FMT(g_drv_map == 0, "daemon MAP: %ld", g_drv_map);
    JARVIS_ASSERT_FMT(g_drv_map_va != static_cast<uint64_t>(-1),
                      "SYS_MMIO_MAP failed");
    JARVIS_ASSERT_FMT(
        g_drv_map_va >= CONFIG_USER_MMIO_VA_BASE,
        "VA 0x%lx outside user MMIO window", g_drv_map_va);
    JARVIS_ASSERT_FMT(g_drv_sys_unmap == 0, "SYS_MMIO_UNMAP: %lu",
                      g_drv_sys_unmap);
    JARVIS_ASSERT_FMT(g_drv_unmap == 0, "daemon UNMAP: %ld", g_drv_unmap);
    JARVIS_ASSERT_FMT(g_drv_unreg == 0, "UNREGISTER: %ld", g_drv_unreg);
    JARVIS_ASSERT_EQ(static_cast<size_t>(0), cap::MmioUserMap::live_count());
    PMM::free_page(g_drv_phys);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: FLAW-08 — Serial::puts/putchar return promptly on a live COM1
//           (the bounded THRE polls must not hang and must emit).
// Input: Serial::puts with newline + mixed case + digits, then putchars
// Expect: Serial volume advances by >= 25 (12+11+1+1) and the whole
//         sequence completes within 100 ticks (bounded, never wedged)
// Depends: arch::Serial
JARVIS_TEST(serial_putchar_bounded_ok, "PRE: iocd | POST: none") {
    const uint64_t c0 = arch::Serial::write_count();
    const uint64_t t0 = arch::Timer::ticks();
    arch::Serial::puts("test-driver\n"); // 12 chars
    arch::Serial::puts("ABCabc0129\n");  // 11 chars
    arch::Serial::putchar('X');          // 1 char
    arch::Serial::putchar('\n');         // 1 char
    const uint64_t delta = arch::Serial::write_count() - c0;
    const uint64_t elapsed = arch::Timer::ticks() - t0;
    JARVIS_ASSERT_FMT(delta >= 25, "serial emitted %lu want >= 25",
                      delta);
    JARVIS_ASSERT_FMT(elapsed <= 100, "serial puts took %lu ticks",
                      elapsed);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: FLAW-10 — Keyboard::init() must return (bounded PS/2 drain) and
//           leave the ring empty with modifiers cleared.
// Input: Keyboard::init(); getchar into a buffer; check mods
// Expect: returns; ring empty (getchar false); mods cleared
// Depends: arch::Keyboard
JARVIS_TEST(keyboard_init_bounded_drain, "PRE: iocd | POST: none") {
    arch::Keyboard::init();
    char c;
    bool got = arch::Keyboard::getchar(c);
    JARVIS_ASSERT(!got); // ring drained by init
    JARVIS_ASSERT(!arch::Keyboard::is_shifted());
    JARVIS_ASSERT(!arch::Keyboard::is_ctrl());
    JARVIS_ASSERT(!arch::Keyboard::is_alt());
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: SHM TX ring protocol on real frames (issue #51 step-c-prime):
// init a 4-page ring via the HHDM alias, push 64 ordered {len,data}
// elements, pop all back and verify order + payload byte-exact.
// Input: 64 elements with distinct leading bytes
// Expect: all pops succeed in FIFO order with intact payloads
// Depends: PMM contiguous alloc, shm_ring protocol, HHDM alias
JARVIS_TEST(serial_tx_ring_push_drain_order, "PRE: none | POST: none") {
    constexpr size_t kPages = 4;
    const uint64_t phys = PMM::alloc_user_contiguous(kPages);
    JARVIS_ASSERT(phys != 0);
    auto *hdr = reinterpret_cast<kernel::shm::SharedRingHeader *>(
        arch::HHDM_OFFSET + phys);
    uint8_t *data_base = reinterpret_cast<uint8_t *>(arch::HHDM_OFFSET +
                                                      phys +
                                                      arch::PAGE_SIZE);
    kernel::shm::shm_ring_init(hdr, kPages,
                               kernel::sdf::kSerialTxRingElemSize);
    JARVIS_ASSERT(kernel::shm::shm_ring_valid(hdr));
    for (uint64_t i = 0; i < 64; ++i) {
        uint8_t elem[kernel::sdf::kSerialTxRingElemSize] = {};
        elem[0] = 7;
        for (uint64_t b = 0; b < 7; ++b) {
            elem[1 + b] = static_cast<uint8_t>((i * 7 + b) & 0xFF);
        }
        JARVIS_ASSERT_FMT(
            kernel::shm::shm_ring_push(hdr, data_base, elem),
            "push %lu failed", i);
    }
    for (uint64_t i = 0; i < 64; ++i) {
        uint8_t elem[kernel::sdf::kSerialTxRingElemSize] = {};
        JARVIS_ASSERT_FMT(
            kernel::shm::shm_ring_pop(hdr, data_base, elem),
            "pop %lu failed", i);
        JARVIS_ASSERT_FMT(elem[0] == 7, "elem %lu len %u", i, elem[0]);
        for (uint64_t b = 0; b < 7; ++b) {
            JARVIS_ASSERT_FMT(
                elem[1 + b] == static_cast<uint8_t>((i * 7 + b) & 0xFF),
                "elem %lu byte %lu mismatch", i, b);
        }
    }
    JARVIS_ASSERT(!kernel::shm::shm_ring_has_data(hdr));
    for (size_t p = 0; p < kPages; ++p) {
        PMM::free_page(phys + p * arch::PAGE_SIZE);
    }
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: SHM TX ring backpressure (issue #51 step-c-prime): fill the
// ring to capacity, prove the next push fails closed with head/tail
// unmoved, then drain fully and prove empty.
// Input: capacity + 1 pushes on a 4-page ring
// Expect: exactly capacity pushes succeed; the overflow push returns
// false; head/tail identical across the failed push; drain empties
// Depends: PMM contiguous alloc, shm_ring protocol, HHDM alias
JARVIS_TEST(serial_tx_ring_drop_full, "PRE: none | POST: none") {
    constexpr size_t kPages = 4;
    const uint64_t phys = PMM::alloc_user_contiguous(kPages);
    JARVIS_ASSERT(phys != 0);
    auto *hdr = reinterpret_cast<kernel::shm::SharedRingHeader *>(
        arch::HHDM_OFFSET + phys);
    uint8_t *data_base = reinterpret_cast<uint8_t *>(arch::HHDM_OFFSET +
                                                      phys +
                                                      arch::PAGE_SIZE);
    kernel::shm::shm_ring_init(hdr, kPages,
                               kernel::sdf::kSerialTxRingElemSize);
    JARVIS_ASSERT(kernel::shm::shm_ring_valid(hdr));
    // shm_ring_init rounds capacity DOWN to a power of two:
    // (4-1) * 4096 = 12288 -> 8192 bytes -> 1024 elements.
    uint64_t raw = 3 * arch::PAGE_SIZE;
    uint64_t cap = 1;
    while (cap * 2 <= raw) {
        cap *= 2;
    }
    const uint64_t n_elem = cap / kernel::sdf::kSerialTxRingElemSize;
    uint8_t elem[kernel::sdf::kSerialTxRingElemSize] = {};
    elem[0] = 1;
    elem[1] = 0xAA;
    for (uint64_t i = 0; i < n_elem; ++i) {
        JARVIS_ASSERT_FMT(
            kernel::shm::shm_ring_push(hdr, data_base, elem),
            "fill push %lu failed", i);
    }
    const uint64_t head_before = hdr->head;
    const uint64_t tail_before = hdr->tail;
    JARVIS_ASSERT(!kernel::shm::shm_ring_push(hdr, data_base, elem));
    JARVIS_ASSERT_FMT(hdr->head == head_before, "head moved on full push");
    JARVIS_ASSERT_FMT(tail_before == hdr->tail, "tail moved on full push");
    uint64_t drained = 0;
    while (kernel::shm::shm_ring_pop(hdr, data_base, elem)) {
        ++drained;
    }
    JARVIS_ASSERT_FMT(drained == n_elem, "drained %lu want %lu", drained,
                      n_elem);
    JARVIS_ASSERT(!kernel::shm::shm_ring_has_data(hdr));
    for (size_t p = 0; p < kPages; ++p) {
        PMM::free_page(phys + p * arch::PAGE_SIZE);
    }
    JARVIS_TEST_PASS();
}

#if CONFIG_SERIAL_TX_SHM
namespace {

uint64_t g_tx_shape_count = 0;
uint64_t g_tx_shape_kind1 = 99;
uint64_t g_tx_shape_size1 = 0;
uint64_t g_tx_compose_ok = 0;
uint64_t g_tx_phys_ok = 0;
uint64_t g_tx_slot_ok = 0;
uint64_t g_invb_compose_ok = 0;
uint64_t g_invb_refused = 0;
uint64_t g_invb_cleared = 0;

struct InvbTarget : public KernelObject {
    void dispose() noexcept override {
    }
    bool is_shared() const noexcept override {
        return true;
    }
    void revoke() noexcept override {
        KernelObject::revoke();
    }
};

} // namespace
#endif

// Runmode: kernel
// Testidea: SHM TX SDF row shape (issue #51 step-c-prime): the SERIAL row
// carries the UART cap at index 0 plus exactly one SHM spec at index 1
// sized kSerialTxRingPages.
// Input: sdf_row(SERIAL)
// Expect: count == 2; specs[0].kind == MMIO; specs[1].kind == SHM with
// byte size kSerialTxRingPages * PAGE_SIZE. Row TU compiled out
// (all-PD-off): PASS by absence, link-clean (#643).
// Depends: boot_sdf row table (knob-gated; compiled only when the SHM
// TX knob is on — the OFF build has no SHM spec by design)
#if CONFIG_SERIAL_TX_SHM
JARVIS_TEST(serial_tx_sdf_row_shape, "PRE: none | POST: none") {
#if CONFIG_DRIVER_PD_SERIAL || CONFIG_DRIVER_PD_KBD ||                        \
    CONFIG_DRIVER_PD_RTC || CONFIG_DRIVER_PD_FB ||                            \
    CONFIG_DRIVER_PD_BLOCK || CONFIG_DRIVER_PD_NET ||                         \
    CONFIG_VFS_SRV || CONFIG_BLOCK_SRV || CONFIG_TERM_SRV ||                  \
    CONFIG_LOG_SRV || CONFIG_CAP_BROKER || CONFIG_WDOG_MON ||                 \
    CONFIG_PROCFS_SRV || CONFIG_PROC_MGR || CONFIG_SERIAL_TX_SHM ||           \
    CONFIG_TIMER_SRV || CONFIG_SYNC_SRV
    // sdf_row lives in the PD compose TU (boot_sdf.cpp guard, mirrored
    // here): with every PD knob off the TU compiles to the seam
    // helpers only and the reference below would not link (#643).
    // SHM=1 already implies the TU is present; the nested guard pins
    // the dependency so a future TU-guard edit fails loud here.
    kernel::sdf::CapSpec specs[kernel::sdf::kMaxCapsPerRole] = {};
    const uint64_t count =
        kernel::sdf::sdf_row(kernel::sdf::PdRole::SERIAL, specs);
    g_tx_shape_count = count;
    JARVIS_ASSERT_FMT(count == 2, "SERIAL row count %lu want 2", count);
    JARVIS_ASSERT(specs[0].kind == kernel::sdf::CapKind::MMIO);
    g_tx_shape_kind1 = static_cast<uint64_t>(specs[1].kind);
    g_tx_shape_size1 = specs[1].size;
    JARVIS_ASSERT(specs[1].kind == kernel::sdf::CapKind::SHM);
    JARVIS_ASSERT_FMT(
        specs[1].size ==
            kernel::sdf::kSerialTxRingPages * arch::PAGE_SIZE,
        "SHM size %lu", specs[1].size);
#else
    // Row tables compiled out with the PD compose TU — the shape is
    // asserted by absence (link-clean by construction, #643).
#endif
    JARVIS_TEST_PASS();
}
#endif

// Runmode: kernel
// Testidea: SHM TX compose lifecycle (issue #51 step-c-prime): compose a
// SERIAL row on a fixture task, prove the ring record + slot persistence
// land, tear the task down (CSpace dispose frees the ring frames — the
// harness ResourceTracker fails on any delta).
// Input: dispatched fixture task runs sdf_compose(SERIAL)
// Expect: compose true; sdf_shm_tx_phys true with kSerialTxRingPages;
// sdf_role_cap(idx 1) true; record persists until the next compose
// Depends: boot_sdf compose, FrameCap dispose, PMM user-contiguous alloc
#if CONFIG_SERIAL_TX_SHM
JARVIS_TEST(serial_tx_sdf_compose_shm, "PRE: none | POST: none") {
#if CONFIG_DRIVER_PD_SERIAL || CONFIG_DRIVER_PD_KBD ||                        \
    CONFIG_DRIVER_PD_RTC || CONFIG_DRIVER_PD_FB ||                            \
    CONFIG_DRIVER_PD_BLOCK || CONFIG_DRIVER_PD_NET ||                         \
    CONFIG_VFS_SRV || CONFIG_BLOCK_SRV || CONFIG_TERM_SRV ||                  \
    CONFIG_LOG_SRV || CONFIG_CAP_BROKER || CONFIG_WDOG_MON ||                 \
    CONFIG_PROCFS_SRV || CONFIG_PROC_MGR || CONFIG_SERIAL_TX_SHM ||           \
    CONFIG_TIMER_SRV || CONFIG_SYNC_SRV
    // sdf_compose/shm_tx_phys/role_cap live in the PD compose TU
    // (same guard as the row-shape test above, #643).
    g_tx_compose_ok = 0;
    g_tx_phys_ok = 0;
    g_tx_slot_ok = 0;
    auto *t = TaskControlBlock::create(
        []() {
            auto *cur = Scheduler::current_task();
            if (cur == nullptr) {
                Scheduler::terminate(*Scheduler::current_task(), 1);
                return;
            }
            if (kernel::sdf::sdf_compose(*cur,
                                         kernel::sdf::PdRole::SERIAL)) {
                g_tx_compose_ok = 1;
            }
            uint64_t phys = 0;
            uint64_t pages = 0;
            if (kernel::sdf::sdf_shm_tx_phys(kernel::sdf::PdRole::SERIAL,
                                             phys, pages) &&
                phys != 0 &&
                pages == kernel::sdf::kSerialTxRingPages) {
                g_tx_phys_ok = 1;
            }
            int slot = -1;
            uint32_t gen = 0;
            if (kernel::sdf::sdf_role_cap(kernel::sdf::PdRole::SERIAL, 1,
                                          slot, gen) &&
                slot >= 0) {
                g_tx_slot_ok = 1;
            }
            Scheduler::terminate(*cur, 0);
        },
        11, 10);
    JARVIS_ASSERT(t != nullptr);
    JARVIS_ASSERT(t->get_page_table() != 0);
    Scheduler::add_task(*t);
    Scheduler::reschedule();
    kernel::test::wait_for_termination_safe(t);
    Scheduler::drain_zombie_list();
    JARVIS_ASSERT_FMT(g_tx_compose_ok == 1, "sdf_compose(SERIAL) failed");
    JARVIS_ASSERT_FMT(g_tx_phys_ok == 1, "shm_tx_phys record missing");
    JARVIS_ASSERT_FMT(g_tx_slot_ok == 1, "role_cap idx1 missing");
#else
    // Compose helpers compiled out with the PD TU — PASS by absence.
#endif
    JARVIS_TEST_PASS();
}
#endif

// Runmode: kernel
// Testidea: Issue #646 QE-B (INV-B regression, non-discriminating):
// compose SERIAL successfully, force a reachable mint failure for the
// same role by filling the fixture CSpace, then prove the refused
// recompose publishes nothing (role_cap false on every idx, TX record
// false). Green pre-fix by luck of the head clear; labelled a
// regression guard, not the #646 proof (the proof is the QE-A
// source-order guard).
// Input: dispatched fixture task composes SERIAL, fills own CSpace via
// install() to exhaustion, recomposes SERIAL.
// Expect: first compose true; recompose false; every
// sdf_role_cap(SERIAL, i) false; sdf_shm_tx_phys false.
// Depends: boot_sdf compose/mint/rollback, CNode install exhaustion
#if CONFIG_SERIAL_TX_SHM
JARVIS_TEST(serial_tx_sdf_compose_mint_fail_clears, "PRE: none | POST: none") {
#if CONFIG_DRIVER_PD_SERIAL || CONFIG_DRIVER_PD_KBD ||                        \
    CONFIG_DRIVER_PD_RTC || CONFIG_DRIVER_PD_FB ||                            \
    CONFIG_DRIVER_PD_BLOCK || CONFIG_DRIVER_PD_NET ||                         \
    CONFIG_VFS_SRV || CONFIG_BLOCK_SRV || CONFIG_TERM_SRV ||                  \
    CONFIG_LOG_SRV || CONFIG_CAP_BROKER || CONFIG_WDOG_MON ||                 \
    CONFIG_PROCFS_SRV || CONFIG_PROC_MGR || CONFIG_SERIAL_TX_SHM ||           \
    CONFIG_TIMER_SRV || CONFIG_SYNC_SRV
    g_invb_compose_ok = 0;
    g_invb_refused = 0;
    g_invb_cleared = 0;
    auto *t = TaskControlBlock::create(
        []() {
            auto *cur = Scheduler::current_task();
            if (cur == nullptr) {
                return;
            }
            if (!kernel::sdf::sdf_compose(
                    *cur, kernel::sdf::PdRole::SERIAL)) {
                Scheduler::terminate(*cur, 0);
                return;
            }
            g_invb_compose_ok = 1;
            cur->ensure_cspace();
            cap::CNode *cs = cur->get_cspace();
            if (cs == nullptr) {
                Scheduler::terminate(*cur, 0);
                return;
            }
            InvbTarget filler{};
            uint32_t held[512] = {};
            uint64_t nheld = 0;
            for (uint64_t n = 0; n < 512; ++n) {
                if (cs->free_slot_count() == 0) {
                    break;
                }
                const int idx = cs->install(&filler, cap::CapType::Task,
                                            cap::CapRights::READ);
                if (idx < 0) {
                    break;
                }
                if (nheld < 512) {
                    held[nheld++] = static_cast<uint32_t>(idx);
                }
            }
            const bool recomposed = kernel::sdf::sdf_compose(
                *cur, kernel::sdf::PdRole::SERIAL);
            if (!recomposed) {
                g_invb_refused = 1;
            }
            bool any_cap = false;
            for (uint64_t i = 0;
                 i < kernel::sdf::kMaxCapsPerRole; ++i) {
                int slot = -1;
                uint32_t gen = 0;
                if (kernel::sdf::sdf_role_cap(
                        kernel::sdf::PdRole::SERIAL, i, slot, gen)) {
                    any_cap = true;
                    break;
                }
            }
            uint64_t phys = 0;
            uint64_t pages = 0;
            const bool tx = kernel::sdf::sdf_shm_tx_phys(
                kernel::sdf::PdRole::SERIAL, phys, pages);
            if (!any_cap && !tx) {
                g_invb_cleared = 1;
            }
            // Restore the pre-test record shape: the sibling
            // serial_tx_sdf_compose_shm test leaves a stale-but-present
            // record (its fixture frames freed at teardown) and the
            // drop-counter leg resolves through it. An empty record
            // would wedge that leg, so release the fillers and publish
            // the same stale-but-present shape before exiting.
            for (uint64_t i = 0; i < nheld; ++i) {
                cs->remove(held[i]);
            }
            if (!kernel::sdf::sdf_compose(
                    *cur, kernel::sdf::PdRole::SERIAL)) {
                g_invb_cleared = 0;
            }
            Scheduler::terminate(*cur, 0);
        },
        11, 10);
    JARVIS_ASSERT(t != nullptr);
    JARVIS_ASSERT(t->get_page_table() != 0);
    Scheduler::add_task(*t);
    Scheduler::reschedule();
    kernel::test::wait_for_termination_safe(t);
    Scheduler::drain_zombie_list();
    JARVIS_ASSERT_FMT(g_invb_compose_ok == 1, "first SERIAL compose failed");
    JARVIS_ASSERT_FMT(g_invb_refused == 1, "recompose unexpectedly succeeded");
    JARVIS_ASSERT_FMT(g_invb_cleared == 1, "stale cells after refused recompose");
#else
    // Compose helpers compiled out with the PD TU — PASS by absence.
#endif
    JARVIS_TEST_PASS();
}
#endif

// Runmode: kernel
// Testidea: SHM TX producer drop accounting (issue #51 QE finding #1):
// quiesce the PD drain via the drain_hold hook, fill the live ring
// through serial_tx_write, prove the drop counter advances by exactly
// the overfill in bytes, then pop the test bytes back out (consumer-
// side discard while held — no console garbage) and release the hold
// BEFORE any accounting assert (a held drain across a failure would
// wedge the console for every later test).
// Input: hold=1; fill (free + 8 elems) + 16 extra elems in 7 B writes;
// pop-all discard; hold=0.
// Expect: dropped delta over the extra phase == 112 B exactly;
// pop-all drains n_elem; ring valid before and after.
// Depends: live composed SERIAL ring (ON TX_SHM build), shm_ring
// protocol, HHDM alias, kernel-quiet test window (same assumption as
// the klog exact-count tests — no other task prints mid-test).
#if CONFIG_SERIAL_TX_SHM
JARVIS_TEST(serial_tx_producer_drop_counter, "PRE: live serial ring | POST: drained") {
    // Address the producer's ring (not the SDF record): an in-test
    // compose on a fixture task republishes the record without moving
    // the producer's epoch-pinned cache, so the record may point at a
    // dead fixture's ring while the producer still writes the live one.
    bool live = kernel::driver_pds::serial_tx_test_hold(true);
    const uint64_t phys = kernel::driver_pds::serial_tx_test_phys();
    const uint64_t pages = kernel::sdf::kSerialTxRingPages;
    auto *hdr = reinterpret_cast<kernel::shm::SharedRingHeader *>(
        arch::HHDM_OFFSET + phys);
    live = live && phys != 0 && kernel::shm::shm_ring_valid(hdr);
    if (!live) {
        kernel::driver_pds::serial_tx_test_hold(false);
        JARVIS_ASSERT_FMT(false, "no live serial TX ring");
    }
    uint64_t raw = (pages - 1) * arch::PAGE_SIZE;
    uint64_t cap = 1;
    while (cap * 2 <= raw) {
        cap *= 2;
    }
    const uint64_t esz = kernel::sdf::kSerialTxRingElemSize;
    const uint64_t n_elem = cap / esz;
    const uint64_t head = __atomic_load_n(&hdr->head, __ATOMIC_RELAXED);
    const uint64_t tail = __atomic_load_n(&hdr->tail, __ATOMIC_ACQUIRE);
    const uint64_t used = head - tail;
    const uint64_t free_bytes = cap - used;
    uint8_t one[7] = {7, 1, 2, 3, 4, 5, 6};
    const uint64_t fill_elems = free_bytes / esz + 8;
    for (uint64_t i = 0; i < fill_elems; ++i) {
        one[1] = static_cast<uint8_t>(i & 0xFF);
        if (!kernel::driver_pds::serial_tx_write(
                reinterpret_cast<const char *>(one), 7)) {
            kernel::driver_pds::serial_tx_test_hold(false);
            JARVIS_ASSERT_FMT(false, "fill write %lu failed", i);
        }
    }
    const uint64_t dropped_before = kernel::driver_pds::serial_tx_dropped();
    constexpr uint64_t kExtraElems = 16;
    for (uint64_t i = 0; i < kExtraElems; ++i) {
        one[1] = static_cast<uint8_t>((i + 64) & 0xFF);
        if (!kernel::driver_pds::serial_tx_write(
                reinterpret_cast<const char *>(one), 7)) {
            kernel::driver_pds::serial_tx_test_hold(false);
            JARVIS_ASSERT_FMT(false, "extra write %lu failed", i);
        }
    }
    const uint64_t dropped_after = kernel::driver_pds::serial_tx_dropped();
    uint8_t elem[kernel::sdf::kSerialTxRingElemSize] = {};
    uint8_t *data_base = reinterpret_cast<uint8_t *>(arch::HHDM_OFFSET +
                                                      phys +
                                                      arch::PAGE_SIZE);
    uint64_t popped = 0;
    while (kernel::shm::shm_ring_pop(hdr, data_base, elem)) {
        ++popped;
    }
    const bool hold_released =
        kernel::driver_pds::serial_tx_test_hold(false);
    JARVIS_ASSERT_FMT(hold_released, "hold release failed");
    JARVIS_ASSERT_FMT(dropped_after - dropped_before == kExtraElems * 7,
                      "drops %lu want %lu",
                      dropped_after - dropped_before, kExtraElems * 7);
    JARVIS_ASSERT_FMT(popped == n_elem, "popped %lu want %lu", popped,
                      n_elem);
    JARVIS_ASSERT(kernel::shm::shm_ring_valid(hdr));
    JARVIS_TEST_PASS();
}
#endif

#if CONFIG_DRIVER_PD_FB
// Runmode: kernel
// Testidea: Console PD renders kernel-fed text into the device-owned
// scanout under a hard per-pass cell budget (issue #51 items 2/4): the
// bounded-operation contract is proven exactly (pass_max_cells) and
// observably (a pixel written by the PD is readable by the kernel).
// Input: 900 '#' bytes through the text ring + PRESENT pumps; then a
// quiesced second batch to prove the drain hold is honoured
// Expect: all bytes rendered, no pass above CONSOLE_CELLS_PER_PASS, the
// glyph pixels present at cell (0,0), slot (0,0) still '#' (no scroll)
// and zero rendering while the hold is set; degraded builds (no fb
// backend) must fail the bind closed instead of rendering
// Depends: Framebuffer backend, SDF FB row (SHM + DMA_REGION + scanout
// chunks: MMIO for device memory, FRAME pins for RAM-backed scanouts),
// console PD (fb-pd.c.elf), HHDM alias
JARVIS_TEST(fb_bounded_render, "PRE: console unbound | POST: drained") {
    const bool bound = kernel::driver_pds::pd_bind_console();
    if (!service::Framebuffer::available()) {
        // Degraded contract: no backend, no scanout cap, bind must fail
        // closed (never a half-bound console). The explicit return is
        // load-bearing: JARVIS_TEST_PASS records but does not return.
        JARVIS_ASSERT_FMT(!bound, "bind must fail without a backend");
        JARVIS_TEST_PASS();
        return;
    }
    JARVIS_ASSERT_FMT(bound, "pd_bind_console failed with fb available");
    kernel::driver_pds::ConsoleStatus st{};
    JARVIS_ASSERT(kernel::driver_pds::console_status(st));
    JARVIS_ASSERT_FMT(st.scanout_mapped == 1, "scanout not mapped");
    JARVIS_ASSERT_FMT(st.ring_mapped == 1, "ring not mapped");
    JARVIS_ASSERT_FMT(st.cols > 0 && st.rows > 0, "grid %lux%lu", st.cols,
                      st.rows);
    const uint64_t cells_before = st.rendered_cells;

    constexpr uint64_t kChars = 900;
    char text[kChars];
    for (uint64_t i = 0; i < kChars; ++i) {
        text[i] = '#';
    }
    const uint64_t accepted =
        kernel::driver_pds::console_write(text, kChars);
    JARVIS_ASSERT_FMT(accepted == kChars, "accepted %lu want %lu", accepted,
                      kChars);
    uint64_t guard = 64;
    do {
        JARVIS_ASSERT(kernel::driver_pds::console_test_pump());
        JARVIS_ASSERT(kernel::driver_pds::console_status(st));
    } while (cells_before + kChars > st.rendered_cells && --guard != 0);
    if (st.rendered_cells != cells_before + kChars) {
        // Mismatch diagnostic (fires only on failure): the PD consumed
        // the tail (tail == head) but under-counted iff the pass budget
        // crosses an element boundary — see console_drain's peek rule.

        const uint64_t rphys = kernel::driver_pds::console_test_ring_phys();
        auto *rhdr = reinterpret_cast<kernel::shm::SharedRingHeader *>(
            arch::HHDM_OFFSET + rphys);
        Logger::info("[console] render mismatch: %lu want=%lu head=%lu tail=%lu "
                     "cap=%lu esz=%lu",
                     (unsigned long)st.rendered_cells,
                     (unsigned long)(cells_before + kChars),
                     (unsigned long)__atomic_load_n(&rhdr->head,
                                                    __ATOMIC_RELAXED),
                     (unsigned long)__atomic_load_n(&rhdr->tail,
                                                    __ATOMIC_RELAXED),
                     (unsigned long)rhdr->capacity,
                     (unsigned long)rhdr->element_size);
    }
    JARVIS_ASSERT_FMT(st.rendered_cells == cells_before + kChars,
                      "rendered %lu want %lu", st.rendered_cells,
                      cells_before + kChars);
    JARVIS_ASSERT_FMT(st.pass_max_cells > 0 &&
                          st.pass_max_cells <= kernel::driver_pds::kConsoleCellsPerPass,
                      "pass_max %lu bound %lu", st.pass_max_cells,
                      kernel::driver_pds::kConsoleCellsPerPass);
    JARVIS_ASSERT_FMT(st.passes >= 2, "passes %lu want >= 2", st.passes);

    // Pixel oracle: the PD mapped the scanout separately from the kernel,
    // so a glyph visible through the kernel's mapping proves the device
    // cap (not a kernel-side shortcut) produced the pixels.
    uint32_t fg_px = 0;
    uint32_t bg_px = 0;
    for (uint32_t y = 0; y < 16; ++y) {
        for (uint32_t x = 0; x < 8; ++x) {
            if (service::Framebuffer::get_pixel(x, y) == 0x00C8C8C8) {
                ++fg_px;
            } else {
                ++bg_px;
            }
        }
    }
    JARVIS_ASSERT_FMT(fg_px > 0 && bg_px > 0, "glyph fg=%lu bg=%lu", fg_px,
                      bg_px);

    // Quiesce: while held the PD must not consume the ring at all.
    JARVIS_ASSERT(kernel::driver_pds::console_test_hold(true));
    const uint64_t held_before = st.rendered_cells;
    const uint64_t held_accepted =
        kernel::driver_pds::console_write(text, kChars);
    JARVIS_ASSERT_FMT(held_accepted == kChars, "held accepted %lu",
                      held_accepted);
    for (uint64_t i = 0; i < 4; ++i) {
        JARVIS_ASSERT(kernel::driver_pds::console_test_pump());
    }
    JARVIS_ASSERT(kernel::driver_pds::console_status(st));
    JARVIS_ASSERT_FMT(st.rendered_cells == held_before,
                      "held drain moved %lu -> %lu", held_before,
                      st.rendered_cells);
    // Post-hold: the 900 chars queued while held must all render —
    // the quiesce hook delays, never loses. Releasing re-arms the drain;
    // one bounded guard loop proves the exact backlog drains.
    JARVIS_ASSERT(kernel::driver_pds::console_test_hold(false));
    guard = 64;
    do {
        JARVIS_ASSERT(kernel::driver_pds::console_test_pump());
        JARVIS_ASSERT(kernel::driver_pds::console_status(st));
    } while (held_before + kChars > st.rendered_cells && --guard != 0);
    JARVIS_ASSERT_FMT(st.rendered_cells == held_before + kChars,
                      "post-hold rendered %lu want %lu", st.rendered_cells,
                      held_before + kChars);
    JARVIS_TEST_PASS();
}
#endif

// Runmode: kernel
// Testidea: SHM TX ring wraparound (issue #51 QE): interleave pushes and
// pops across several capacity crossings so head/tail grow monotonically
// past capacity while the (idx*esz)&(cap-1) mask wraps; every popped
// payload must match its push sequence number.
// Input: 3 rounds of push-400 / pop-400 on a 4-page ring (1024 elems)
// Expect: all 1200 pops byte-exact in FIFO order; ring empty at end
// Depends: PMM contiguous alloc, shm_ring protocol, HHDM alias
JARVIS_TEST(serial_tx_ring_wrap_interleave, "PRE: none | POST: none") {
    constexpr size_t kPages = 4;
    constexpr uint64_t kPerRound = 400;
    constexpr uint64_t kRounds = 3;
    const uint64_t phys = PMM::alloc_user_contiguous(kPages);
    JARVIS_ASSERT(phys != 0);
    auto *hdr = reinterpret_cast<kernel::shm::SharedRingHeader *>(
        arch::HHDM_OFFSET + phys);
    uint8_t *data_base = reinterpret_cast<uint8_t *>(arch::HHDM_OFFSET +
                                                      phys +
                                                      arch::PAGE_SIZE);
    kernel::shm::shm_ring_init(hdr, kPages,
                               kernel::sdf::kSerialTxRingElemSize);
    JARVIS_ASSERT(kernel::shm::shm_ring_valid(hdr));
    uint64_t seq = 0;
    for (uint64_t round = 0; round < kRounds; ++round) {
        for (uint64_t idx = 0; idx < kPerRound; ++idx) {
            uint8_t elem[kernel::sdf::kSerialTxRingElemSize] = {};
            for (uint64_t pos = 0;
                 pos < kernel::sdf::kSerialTxRingElemSize; ++pos) {
                elem[pos] = static_cast<uint8_t>((seq * 8 + pos) & 0xFF);
            }
            JARVIS_ASSERT_FMT(
                kernel::shm::shm_ring_push(hdr, data_base, elem),
                "round %lu push %lu failed", round, idx);
            ++seq;
        }
        const uint64_t base = round * kPerRound;
        for (uint64_t idx = 0; idx < kPerRound; ++idx) {
            uint8_t elem[kernel::sdf::kSerialTxRingElemSize] = {};
            JARVIS_ASSERT_FMT(
                kernel::shm::shm_ring_pop(hdr, data_base, elem),
                "round %lu pop %lu failed", round, idx);
            const uint64_t want = base + idx;
            for (uint64_t pos = 0;
                 pos < kernel::sdf::kSerialTxRingElemSize; ++pos) {
                JARVIS_ASSERT_FMT(
                    elem[pos] ==
                        static_cast<uint8_t>((want * 8 + pos) & 0xFF),
                    "round %lu elem %lu byte %lu mismatch", round, idx,
                    pos);
            }
        }
    }
    // 1200 pushes x 8 B = 9600 B > 8192 B capacity: the mask wrapped.
    JARVIS_ASSERT(!kernel::shm::shm_ring_has_data(hdr));
    for (size_t page = 0; page < kPages; ++page) {
        PMM::free_page(phys + page * arch::PAGE_SIZE);
    }
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: SHM ring fail-closed probes (issue #51 QE, pins the #343
// hostile-header guards): null, zeroed, bad-magic, and zero-capacity
// headers must all refuse push/pop; pop on a zero-capacity header with
// head != tail must still refuse (no element-size division).
// Input: synthetic headers on the test stack (no PMM, no tasks)
// Expect: valid false for null/zeroed/wrong-magic/wrong-version;
// push/pop/has_space false on every hostile header; has_data true but
// pop false when head != tail with zero capacity
// Depends: shm_ring protocol only
JARVIS_TEST(shm_ring_fail_closed, "PRE: none | POST: none") {
    uint8_t buf[kernel::sdf::kSerialTxRingElemSize] = {};
    JARVIS_ASSERT(!kernel::shm::shm_ring_valid(nullptr));
    JARVIS_ASSERT(!kernel::shm::shm_ring_push(nullptr, buf, buf));
    JARVIS_ASSERT(!kernel::shm::shm_ring_pop(nullptr, buf, buf));
    JARVIS_ASSERT(!kernel::shm::shm_ring_has_space(nullptr));
    JARVIS_ASSERT(!kernel::shm::shm_ring_has_data(nullptr));
    kernel::shm::SharedRingHeader blank{};
    JARVIS_ASSERT(!kernel::shm::shm_ring_valid(&blank));
    JARVIS_ASSERT(!kernel::shm::shm_ring_push(&blank, buf, buf));
    JARVIS_ASSERT(!kernel::shm::shm_ring_pop(&blank, buf, buf));
    JARVIS_ASSERT(!kernel::shm::shm_ring_has_space(&blank));
    JARVIS_ASSERT(!kernel::shm::shm_ring_has_data(&blank));
    blank.magic = 0xDEADBEEF;
    blank.version = kernel::shm::SHM_RING_VERSION;
    JARVIS_ASSERT(!kernel::shm::shm_ring_valid(&blank));
    JARVIS_ASSERT(!kernel::shm::shm_ring_push(&blank, buf, buf));
    blank.magic = kernel::shm::SHM_RING_MAGIC;
    blank.version = kernel::shm::SHM_RING_VERSION + 1;
    JARVIS_ASSERT(!kernel::shm::shm_ring_valid(&blank));
    // Well-formed magic+version but zero capacity/element size with
    // head != tail: has_data observes the indices, pop still refuses.
    blank.version = kernel::shm::SHM_RING_VERSION;
    JARVIS_ASSERT(kernel::shm::shm_ring_valid(&blank));
    blank.head = 8;
    blank.tail = 0;
    JARVIS_ASSERT(kernel::shm::shm_ring_has_data(&blank));
    JARVIS_ASSERT(!kernel::shm::shm_ring_pop(&blank, buf, buf));
    JARVIS_ASSERT(!kernel::shm::shm_ring_push(&blank, buf, buf));
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Registers all driver tests with the test framework
// Input: None
// Expect: All driver tests are registered (no direct assertion, only
// logging)
// Depends: Test framework, DriverRegistry
void register_driver_tests() {
    Logger::info("Registering SHM TX ring tests");
    JARVIS_REGISTER_TEST(serial_tx_ring_push_drain_order);
    JARVIS_REGISTER_TEST(serial_tx_ring_drop_full);
    JARVIS_REGISTER_TEST(serial_tx_ring_wrap_interleave);
    JARVIS_REGISTER_TEST(shm_ring_fail_closed);
#if CONFIG_SERIAL_TX_SHM
    JARVIS_REGISTER_TEST(serial_tx_sdf_row_shape);
    JARVIS_REGISTER_TEST(serial_tx_sdf_compose_shm);
    JARVIS_REGISTER_TEST(serial_tx_sdf_compose_mint_fail_clears);
    JARVIS_REGISTER_TEST(serial_tx_producer_drop_counter);
#endif
#if CONFIG_DRIVER_PD_FB
    JARVIS_REGISTER_TEST(fb_bounded_render);
#endif
    Logger::info("Registering driver tests");
    JARVIS_REGISTER_TEST(driver_registry_find);
    JARVIS_REGISTER_TEST(driver_registry_count);
    JARVIS_REGISTER_TEST(iocd_server_boots);
    JARVIS_REGISTER_TEST(keyboard_driver_in_iocd);
    JARVIS_REGISTER_TEST(serial_driver_in_iocd);
    JARVIS_REGISTER_TEST(driver_server_mmio_via_caps);
    JARVIS_REGISTER_TEST(serial_putchar_bounded_ok);
    JARVIS_REGISTER_TEST(keyboard_init_bounded_drain);
}
