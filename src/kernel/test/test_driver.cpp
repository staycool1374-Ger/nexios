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
#include <kernel/ipc/pd_registry.hpp>
#include <kernel/ipc/iocd_client.hpp>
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
#include <kernel/ipc/driver_client.hpp>
#include <kernel/ipc/shm_ring.hpp>
#include <kernel/log/console_client.hpp>

using namespace kernel;

namespace {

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

} // namespace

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
    JARVIS_ASSERT_FMT(count == 3, "SERIAL row count %lu want 3", count);
    JARVIS_ASSERT(specs[0].kind == kernel::sdf::CapKind::MMIO);
    g_tx_shape_kind1 = static_cast<uint64_t>(specs[1].kind);
    g_tx_shape_size1 = specs[1].size;
    JARVIS_ASSERT(specs[1].kind == kernel::sdf::CapKind::SHM);
    JARVIS_ASSERT(specs[2].kind == kernel::sdf::CapKind::SHM);
    JARVIS_ASSERT_FMT(
        specs[1].size ==
            kernel::sdf::kSerialTxRingPages * arch::PAGE_SIZE,
        "TX SHM size %lu", specs[1].size);
    JARVIS_ASSERT_FMT(
        specs[2].size ==
            kernel::sdf::kSerialRxRingPages * arch::PAGE_SIZE,
        "RX SHM size %lu", specs[2].size);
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
#endif
    Logger::info("Registering driver tests");
    JARVIS_REGISTER_TEST(serial_putchar_bounded_ok);
    JARVIS_REGISTER_TEST(keyboard_init_bounded_drain);
}
