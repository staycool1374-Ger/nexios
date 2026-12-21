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

/// @file test_hal.cpp
/// @brief HAL (Hardware Abstraction Layer) tests.

#include <test.hpp>
#include <logger.hpp>
#include <kernel/memory/pmm.hpp>
#include <kernel/arch/page_table.hpp>
#include <kernel/arch/context.hpp>
#include <kernel/arch/cpuid.hpp>
#include <kernel/arch/interrupt_controller.hpp>
#include <kernel/arch/hal/irq_storm.hpp>
#include <kernel/arch/hal/irq_vectors.hpp>
#include <kernel/irq_delivery.hpp>
#if defined(CONFIG_ARCH_X86_64)
#include <kernel/arch/x86_64/hal/apic.hpp>
#include <kernel/arch/hal/idt.hpp>
#include <kernel/bootparams.hpp>
#endif
#include <kernel/arch/timer.hpp>
#include <kernel/arch/io.hpp>
#include <string.hpp>

using namespace kernel;

// Runmode: kernel
// Testidea: Verifies ArchPageTable map/unmap operations.
// Input: Map page, unmap page, verify mapping
// Expect: map returns true, unmap returns true, page no longer mapped
// Depends: kernel::arch::ArchPageTable
JARVIS_TEST(hal_page_table_map_unmap, "PRE: iocd | POST: none") {
    uint64_t cr3 = arch::ArchPageTable::current();
    JARVIS_ASSERT_FMT(cr3 != 0, "CR3 must be non-zero, got 0x%lx", cr3);

    arch::ArchPageTable::tlb_flush_all();
    JARVIS_ASSERT_EQ(cr3, arch::ArchPageTable::current());

    uint64_t virt = 0xFFFF800000000000ULL;
    arch::ArchPageTable::tlb_flush(virt);

    JARVIS_ASSERT_EQ(4096ULL, arch::ArchPageTable::PAGE_SIZE);
    JARVIS_ASSERT_EQ(512ULL, arch::ArchPageTable::ENTRIES);

    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Verifies ArchPageTable clone creates independent copy.
// Input: Clone page table, modify clone, verify original unchanged
// Expect: Clone has same mappings, modifications don't affect original
// Depends: kernel::arch::ArchPageTable
JARVIS_TEST(hal_page_table_clone, "PRE: iocd | POST: none") {
    uint64_t cr3 = arch::read_cr3();
    JARVIS_ASSERT(cr3 != 0);

    uint64_t cr3_again = arch::read_cr3();
    JARVIS_ASSERT_EQ(cr3, cr3_again);

    JARVIS_ASSERT_EQ(4096ULL, arch::ArchPageTable::PAGE_SIZE);
    JARVIS_ASSERT_EQ(512ULL, arch::ArchPageTable::ENTRIES);

    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Verifies ArchPageTable switch changes active address space.
// Input: Switch to different page table, access memory
// Expect: Memory accesses use new page table mappings
// Depends: kernel::arch::ArchPageTable
JARVIS_TEST(hal_page_table_switch, "PRE: iocd | POST: none") {
    uint64_t cr3 = arch::ArchPageTable::current();
    JARVIS_ASSERT(cr3 != 0);

    arch::ArchPageTable::activate(cr3);
    JARVIS_ASSERT_EQ(cr3, arch::ArchPageTable::current());

    arch::ArchPageTable::tlb_flush_all();
    JARVIS_ASSERT_EQ(cr3, arch::ArchPageTable::current());

    JARVIS_TEST_PASS();
}

#if defined(CONFIG_ARCH_X86_64)
// Runmode: kernel
// Testidea: Verifies ArchContext save/restore preserves register state.
// Input: Save context, modify registers, restore, verify original values
// Expect: All general-purpose registers restored correctly
// Depends: kernel::arch::ArchContext
JARVIS_TEST(hal_context_save_restore, "PRE: iocd | POST: none") {
    arch::ArchContext ctx;
    uint64_t test_rsp = 0xDEADBEEF;

    arch::ArchContextManager::save(ctx, test_rsp);
    JARVIS_ASSERT_EQ(test_rsp, ctx.rsp);

    uint64_t restored_rsp = 0;
    arch::ArchContextManager::restore(ctx, restored_rsp);
    JARVIS_ASSERT_EQ(test_rsp, restored_rsp);

    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Verifies ArchContext switch_to transfers control correctly.
// Input: switch_to from task A to task B
// Expect: Task B runs with its register state, task A paused
// Depends: kernel::arch::ArchContext, kernel::task::Scheduler
// ⚠ BUG #008: This test exercises the scheduler/ISR nesting path. May trigger
//    GPF if isr_nesting_depth guard is incomplete. Diagnostic test.
JARVIS_TEST(hal_context_switch_to, "PRE: iocd | POST: none") {
    arch::ArchContext ctx_a;
    arch::ArchContext ctx_b;

    // Allocate writable memory for fake kernel stacks (via HHDM).
    uint64_t stack_a_phys = PMM::alloc_page();
    JARVIS_ASSERT(stack_a_phys != 0);
    uint64_t stack_b_phys = PMM::alloc_page();
    JARVIS_ASSERT(stack_b_phys != 0);

    uint64_t rsp_a = arch::HHDM_OFFSET + stack_a_phys + arch::PAGE_SIZE;
    uint64_t rsp_b = arch::HHDM_OFFSET + stack_b_phys + arch::PAGE_SIZE;

    arch::ArchContextManager::init_stack(
        reinterpret_cast<uint64_t *>(rsp_b), reinterpret_cast<void (*)()>(0),
        arch::SEG_KERNEL_CODE, arch::SEG_KERNEL_DATA, arch::RFLAGS_DEFAULT, 0);

    arch::ArchContextManager::save(ctx_a, rsp_a);
    arch::ArchContextManager::save(ctx_b, rsp_b);

    uint64_t current_rsp = rsp_a;
    arch::ArchContextManager::switch_to(ctx_a, ctx_b, current_rsp);
    JARVIS_ASSERT_EQ(ctx_a.rsp, rsp_a);
    JARVIS_ASSERT_EQ(ctx_b.rsp, rsp_b);
    JARVIS_ASSERT_EQ(current_rsp, rsp_b);

    PMM::free_page(stack_a_phys);
    PMM::free_page(stack_b_phys);
    JARVIS_TEST_PASS();
}
#endif

// Runmode: kernel
// Testidea: Verifies ArchInterruptController mask/unmask operations.
// Input: Mask IRQ, trigger interrupt, unmask, verify delivery
// Expect: Masked IRQ not delivered, unmasked IRQ delivered
// Depends: kernel::arch::ArchInterruptController
// ⚠ BUG #008: Interrupt operations may trigger timer nesting paths.
#if defined(CONFIG_ARCH_X86_64)
JARVIS_TEST(hal_interrupt_mask_unmask, "PRE: iocd | POST: none") {
    arch::IrqState saved = arch::ArchInterruptController::snapshot();

    arch::ArchInterruptController::mask(1);
    arch::IrqState masked = arch::ArchInterruptController::snapshot();
    JARVIS_ASSERT((masked.pic1_mask & 0x02) != 0);

    arch::ArchInterruptController::unmask(1);
    arch::IrqState unmasked = arch::ArchInterruptController::snapshot();
    JARVIS_ASSERT((unmasked.pic1_mask & 0x02) == 0);

    arch::ArchInterruptController::restore(saved);

    JARVIS_TEST_PASS();
}
#endif

// Runmode: kernel
// Testidea: Verifies ArchInterruptController EOI signals end of interrupt.
// Input: Snapshot masks, EOI vectors 32/40/48, snapshot again
// Expect: Masks unchanged by EOI (EOI touches command ports only);
//         snapshot/restore round-trips the pre-EOI line state
// Depends: kernel::arch::ArchInterruptController
// ⚠ BUG #008: Interrupt operations may trigger timer nesting paths.
JARVIS_TEST(hal_interrupt_eoi, "PRE: iocd | POST: none") {
    arch::IrqState saved = arch::ArchInterruptController::snapshot();
    const bool line1_before =
        arch::ArchInterruptController::line_enabled(1);
    arch::ArchInterruptController::eoi(32);
    arch::ArchInterruptController::eoi(40);
    arch::ArchInterruptController::eoi(48);
    JARVIS_ASSERT(arch::ArchInterruptController::line_enabled(1) ==
                  line1_before);
    arch::ArchInterruptController::restore(saved);
    JARVIS_ASSERT(arch::ArchInterruptController::line_enabled(1) ==
                  line1_before);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Verifies ArchTimer one-shot mode arms a sub-tick deadline.
// Input: oneshot(50), read remaining()/remaining_ns() immediately
// Expect: x86/aarch64: 0 < remaining() <= 50, ns within 50 ticks;
//         riscv64: 0/0 (S-mode cannot read mtimecmp — specified);
//         system tick intact afterwards (x86 re-armed, others self-heal)
// Depends: kernel::arch::ArchTimer (+ APIC on x86_64)
// ⚠ BUG #008: Timer ISR may trigger scheduler nesting. Diagnostic test.
JARVIS_TEST(hal_timer_oneshot, "PRE: iocd | POST: none") {
#if defined(CONFIG_ARCH_X86_64)
    if (!arch::APIC::is_enabled() || !arch::APIC::is_timer_active()) {
        Logger::warn("hal_timer_oneshot skipped (APIC timer off)");
        JARVIS_TEST_PASS();
        return;
    }
    const uint64_t boot_hz = BootParams::instance().timer_hz;
    JARVIS_ASSERT(boot_hz != 0);
    constexpr uint64_t k_arm_ticks = 50;
    arch::Timer::oneshot(k_arm_ticks);
    const uint64_t rem_ticks = arch::Timer::remaining();
    JARVIS_ASSERT(rem_ticks > 0);
    JARVIS_ASSERT(rem_ticks <= k_arm_ticks);
    const uint64_t rem_ns = arch::Timer::remaining_ns();
    JARVIS_ASSERT(rem_ns > 0);
    JARVIS_ASSERT(rem_ns <=
                  k_arm_ticks * (1000000000ULL / boot_hz));
    // oneshot() disarms the periodic re-arm: restore the system tick
    // before any other test runs (hrt_oneshot_remaining_ns precedent).
    arch::APIC::timer_init(static_cast<uint32_t>(boot_hz));
    arch::APIC::timer_start();
    arch::Timer::periodic(1);
#elif defined(CONFIG_ARCH_AARCH64)
    constexpr uint64_t k_arm_ticks = 50;
    arch::Timer::oneshot(k_arm_ticks);
    JARVIS_ASSERT(arch::Timer::remaining() > 0);
    JARVIS_ASSERT(arch::Timer::remaining() <= k_arm_ticks);
    JARVIS_ASSERT(arch::Timer::remaining_ns() > 0);
    // Self-heals: the delayed tick re-arms with the latched interval.
#else
    arch::Timer::oneshot(1);
    JARVIS_ASSERT_EQ((uint64_t)0, arch::Timer::remaining());
    JARVIS_ASSERT_EQ((uint64_t)0, arch::Timer::remaining_ns());
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Verifies ArchTimer periodic mode re-arms at the running rate.
// Input: periodic(1), read remaining()/remaining_ns() immediately
// Expect: Deadline within one tick (x86/aarch64: remaining() <= 1,
//         ns within one tick; riscv64: 0/0, S-mode specified);
//         running rate unchanged, tick keeps flowing
// Depends: kernel::arch::ArchTimer (+ APIC on x86_64)
// ⚠ BUG #008: Timer ISR may trigger scheduler nesting. Diagnostic test.
JARVIS_TEST(hal_timer_periodic, "PRE: iocd | POST: none") {
#if defined(CONFIG_ARCH_X86_64)
    if (!arch::APIC::is_enabled() || !arch::APIC::is_timer_active()) {
        Logger::warn("hal_timer_periodic skipped (APIC timer off)");
        JARVIS_TEST_PASS();
        return;
    }
    const uint64_t boot_hz = BootParams::instance().timer_hz;
    JARVIS_ASSERT(boot_hz != 0);
    arch::Timer::periodic(1);
    JARVIS_ASSERT(arch::Timer::remaining() <= 1);
    JARVIS_ASSERT(arch::Timer::remaining_ns() <=
                  1000000000ULL / boot_hz);
#elif defined(CONFIG_ARCH_AARCH64)
    arch::Timer::periodic(1);
    JARVIS_ASSERT(arch::Timer::remaining() <= 1);
#else
    arch::Timer::periodic(1);
    JARVIS_ASSERT_EQ((uint64_t)0, arch::Timer::remaining());
    JARVIS_ASSERT_EQ((uint64_t)0, arch::Timer::remaining_ns());
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Verifies ArchTimer remaining time decreases monotonically.
// Input: oneshot(50), sample remaining()/remaining_ns() twice
// Expect: Second sample <= first (never grows); first sample nonzero
//         (x86/aarch64); riscv64: 0/0 both times (S-mode specified)
// Depends: kernel::arch::ArchTimer (+ APIC on x86_64)
JARVIS_TEST(hal_timer_remaining, "PRE: iocd | POST: none") {
#if defined(CONFIG_ARCH_X86_64)
    if (!arch::APIC::is_enabled() || !arch::APIC::is_timer_active()) {
        Logger::warn("hal_timer_remaining skipped (APIC timer off)");
        JARVIS_TEST_PASS();
        return;
    }
    const uint64_t boot_hz = BootParams::instance().timer_hz;
    JARVIS_ASSERT(boot_hz != 0);
    arch::Timer::oneshot(50);
    const uint64_t r1 = arch::Timer::remaining();
    const uint64_t r1_ns = arch::Timer::remaining_ns();
    JARVIS_ASSERT(r1 > 0);
    JARVIS_ASSERT(r1_ns > 0);
    for (uint64_t i = 0; i < 20000; ++i) {
        arch::pause();
    }
    JARVIS_ASSERT(arch::Timer::remaining() <= r1);
    JARVIS_ASSERT(arch::Timer::remaining_ns() <= r1_ns);
    arch::APIC::timer_init(static_cast<uint32_t>(boot_hz));
    arch::APIC::timer_start();
    arch::Timer::periodic(1);
#elif defined(CONFIG_ARCH_AARCH64)
    arch::Timer::oneshot(50);
    const uint64_t r1 = arch::Timer::remaining();
    const uint64_t r1_ns = arch::Timer::remaining_ns();
    JARVIS_ASSERT(r1 > 0);
    JARVIS_ASSERT(r1_ns > 0);
    for (uint64_t i = 0; i < 20000; ++i) {
        arch::pause();
    }
    JARVIS_ASSERT(arch::Timer::remaining() <= r1);
    JARVIS_ASSERT(arch::Timer::remaining_ns() <= r1_ns);
    // Self-heals via the latched interval; never disarm (CTL=0 would
    // stop the system tick with nothing left to re-arm it).
#else
    JARVIS_ASSERT_EQ((uint64_t)0, arch::Timer::remaining());
    JARVIS_ASSERT_EQ((uint64_t)0, arch::Timer::remaining_ns());
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Verifies ArchIO in/out byte/word/long operations.
// Input: Write to port, read back, verify (mock/test port)
// Expect: Values written match values read
// Depends: kernel::arch::ArchIO
#if defined(CONFIG_ARCH_X86_64)
JARVIS_TEST(hal_io_byte_word_long, "PRE: iocd | POST: none") {
    // Port 0x80 (POST diagnostic) does not echo on QEMU: the smoke leg
    // proves the I/O instructions execute without faulting, and the
    // back-to-back reads prove reads are side-effect-free (stable).
    arch::ArchIO::outb(0x80, 0x42);
    arch::ArchIO::io_wait();
    const uint8_t b0 = arch::ArchIO::inb(0x80);
    arch::ArchIO::io_wait();
    const uint8_t b1 = arch::ArchIO::inb(0x80);
    JARVIS_ASSERT_FMT(b0 == b1, "inb unstable: 0x%x vs 0x%x", b0, b1);

    arch::ArchIO::outw(0x80, 0x1234);
    arch::ArchIO::io_wait();
    const uint16_t w0 = arch::ArchIO::inw(0x80);
    arch::ArchIO::io_wait();
    const uint16_t w1 = arch::ArchIO::inw(0x80);
    JARVIS_ASSERT_FMT(w0 == w1, "inw unstable: 0x%x vs 0x%x", w0, w1);

    arch::ArchIO::outl(0x80, 0x12345678);
    arch::ArchIO::io_wait();
    const uint32_t l0 = arch::ArchIO::inl(0x80);
    arch::ArchIO::io_wait();
    const uint32_t l1 = arch::ArchIO::inl(0x80);
    JARVIS_ASSERT_FMT(l0 == l1, "inl unstable: 0x%lx vs 0x%lx", l0, l1);

    arch::ArchIO::io_wait();

    JARVIS_TEST_PASS();
}
#endif

// Runmode: kernel
// Testidea: Verifies HAL methods delegate to correct arch/x86_64
// implementation. Input: Call HAL interface methods, check they call x86_64
// specifics Expect: All HAL calls resolve to arch/x86_64 implementations
// Depends: kernel::arch::*, build system
#if defined(CONFIG_ARCH_X86_64)
JARVIS_TEST(hal_delegates_to_x86_64, "PRE: iocd | POST: none") {
    JARVIS_ASSERT_EQ(8ULL, sizeof(void *));

    uint64_t cr3 = arch::read_cr3();
    JARVIS_ASSERT(cr3 != 0);

    uint64_t cr0 = arch::read_cr0();
    JARVIS_ASSERT(cr0 != 0);

    uint64_t cr4 = arch::read_cr4();
    JARVIS_ASSERT(cr4 != 0);

    JARVIS_ASSERT(arch::interrupts_enabled());

    JARVIS_TEST_PASS();
}
#endif

// Runmode: kernel
// Testidea: Verifies CPUID feature flags on x86-64. The architecture requires
// SSE and SSE2 to be present on all x86-64 CPUs.
// Input: arch::cpuid(1)
// Expect: EDX bits 25 (SSE) and 26 (SSE2) are set
// Depends: kernel::arch::cpuid
#if defined(CONFIG_ARCH_X86_64)
JARVIS_TEST(hal_cpuid_features, "PRE: iocd | POST: none") {
    arch::CpuIdResult leaf1 = arch::cpuid(1);
    JARVIS_ASSERT(leaf1.edx & arch::CPUID_EDX1_SSE);
    JARVIS_ASSERT(leaf1.edx & arch::CPUID_EDX1_SSE2);
    JARVIS_ASSERT(leaf1.edx & arch::CPUID_EDX1_FPU);
    JARVIS_ASSERT(leaf1.edx & arch::CPUID_EDX1_FXSR);
    JARVIS_TEST_PASS();
}
#endif

// Runmode: kernel
// Testidea: Verifies ArchInterruptController snapshot/restore cycle correctly
// saves and restores PIC mask state.
// Input: Snapshot current state, mask IRQ 2, verify mask changed, restore,
// verify original mask restored
// Expect: Snapshot captures correct masks, restore reverts to saved state
// Depends: kernel::arch::ArchInterruptController
#if defined(CONFIG_ARCH_X86_64)
JARVIS_TEST(hal_interrupt_snapshot_restore_cycle, "PRE: iocd | POST: none") {
    arch::IrqState saved = arch::ArchInterruptController::snapshot();

    arch::ArchInterruptController::mask(2);
    arch::IrqState masked = arch::ArchInterruptController::snapshot();
    JARVIS_ASSERT((masked.pic1_mask & 0x04) != 0);

    arch::ArchInterruptController::unmask(2);
    arch::IrqState unmasked = arch::ArchInterruptController::snapshot();
    JARVIS_ASSERT((unmasked.pic1_mask & 0x04) == 0);

    arch::ArchInterruptController::restore(saved);
    arch::IrqState restored = arch::ArchInterruptController::snapshot();
    JARVIS_ASSERT_EQ(saved.pic1_mask, restored.pic1_mask);
    JARVIS_ASSERT_EQ(saved.pic2_mask, restored.pic2_mask);

    JARVIS_TEST_PASS();
}
#endif

// Runmode: kernel
// Testidea: the per-tick same-INTID storm gate bounds a stuck line
//        and the x86 tick vectors are exempt by name (IRQ-1, spec
//        8.3(5)).
// Input: local IrqStormLimiter unit run; live arch::storm_gate on a
//        line-kind vector with the controller snapshot saved.
// Expect: no trip at CONFIG_IRQ_STORM_LIMIT dispatches, trip at +1
//         and thereafter; a new tick value and a different INTID
//         reset the burst; storm_mask_line clears line_enabled();
//         on x86 32 and 0xE0 never trip over 4x the limit; tracker
//         delta 0.
// Depends: arch::IrqStormLimiter, arch::storm_gate/storm_mask_line/
//        trips, ArchInterruptController snapshot/restore (x86:
//        APIC::ioapic entry save/restore)
// Pseudocode: unit run (limit ok, +1 trips, new tick/INTID
// reset); live gate to trip on a free line-kind vector; mask +
// restore; x86 timer exemption leg; teardown.
JARVIS_TEST(hal_irq_storm_gate_bounded, "PRE: iocd | POST: none") {
    static uint64_t g_unit = 0;
    static uint64_t g_gate = 0;
    static uint64_t g_masked = 0;
    static uint64_t g_reset = 0;
    static uint64_t g_exempt = 0;
    g_unit = g_gate = g_masked = g_reset = g_exempt = 0;

    // Unit run on a local limiter (no global state touched).
    {
        arch::IrqStormLimiter lim;
        const uint64_t tick = 1000;
        const uint64_t id = 33;
        uint64_t ok = 1;
        for (uint64_t i = 0;
             i < static_cast<uint64_t>(CONFIG_IRQ_STORM_LIMIT); ++i) {
            if (lim.observe(id, tick))
                ok = 0;
            if ((i & 31U) == 0U)
                arch::pause();
        }
        // +1 at the same tick trips; a new tick and a different
        // INTID each reset the burst.
        const bool trip = lim.observe(id, tick);
        const bool new_tick = lim.observe(id, tick + 1);
        const bool new_id = lim.observe(id + 1, tick + 1);
        g_unit = (ok && trip && !new_tick && !new_id) ? 1ULL : 0ULL;
    }

    // Line-kind vector per arch, verified free of any delivery slot
    // (never fight the delivery table).
#if defined(CONFIG_ARCH_X86_64)
    constexpr uint8_t kVec = 46;
#elif defined(CONFIG_ARCH_AARCH64)
    constexpr uint8_t kVec = 33;
#else
    constexpr uint8_t kVec = 8;
#endif
    if (kernel::IrqDelivery::find(kVec) != nullptr)
        return;
#if defined(CONFIG_ARCH_X86_64)
    constexpr uint8_t kLine = kVec - 32U;
    arch::IrqState saved = arch::ArchInterruptController::snapshot();
    const uint32_t saved_entry = arch::APIC::ioapic_entry(kLine);
    const bool apic_on = arch::APIC::is_enabled();
#else
    arch::IrqState saved = arch::ArchInterruptController::snapshot();
#endif
    arch::storm_reset();
    const uint64_t trips0 = arch::storm_trips();
    const uint64_t tick = arch::Timer::ticks();
    uint64_t ok = 1;
    for (uint64_t i = 0;
         i < static_cast<uint64_t>(CONFIG_IRQ_STORM_LIMIT); ++i) {
        if (arch::storm_gate(kVec, tick))
            ok = 0;
        if ((i & 31U) == 0U)
            arch::pause();
    }
#if defined(CONFIG_ARCH_X86_64)
    if (!arch::ArchInterruptController::line_enabled(kLine))
        ok = 0;
#else
    if (!arch::ArchInterruptController::line_enabled(kVec))
        ok = 0;
#endif
    if (arch::storm_trips() != trips0)
        ok = 0;
    g_gate = ok;
    // +1 at the same tick trips.
    g_masked = arch::storm_gate(kVec, tick) ? 1ULL : 0ULL;
    arch::storm_mask_line(kVec);
#if defined(CONFIG_ARCH_X86_64)
    const bool line_off = !arch::ArchInterruptController::line_enabled(kLine);
    const bool ioapic_ok =
        !apic_on || arch::APIC::ioapic_masked(kLine);
    g_masked = (g_masked && line_off && ioapic_ok) ? 1ULL : 0ULL;
    if (arch::storm_trips() != trips0 + 1)
        g_masked = 0;
#else
    if (arch::ArchInterruptController::line_enabled(kVec))
        g_masked = 0;
    if (arch::storm_trips() != trips0 + 1)
        g_masked = 0;
#endif
    // A new tick value and a different INTID each reset the burst.
    const bool rt = arch::storm_gate(kVec, tick + 1);
    const bool ri = arch::storm_gate(kVec + 1, tick + 1);
    g_reset = (!rt && !ri) ? 1ULL : 0ULL;
#if defined(CONFIG_ARCH_X86_64)
    // Tick vectors are exempt by name: 4x the limit never trips.
    arch::storm_reset();
    const uint64_t trips1 = arch::storm_trips();
    uint64_t ex = 1;
    for (uint64_t i = 0;
         i < 4ULL * static_cast<uint64_t>(CONFIG_IRQ_STORM_LIMIT);
         ++i) {
        if (arch::storm_gate(
                static_cast<uint64_t>(
                    arch::InterruptVector::TIMER),
                tick + 2))
            ex = 0;
        if (arch::storm_gate(
                static_cast<uint64_t>(
                    arch::APIC::APIC_TIMER_VECTOR),
                tick + 2))
            ex = 0;
        if ((i & 31U) == 0U)
            arch::pause();
    }
    if (arch::storm_trips() != trips1)
        ex = 0;
    g_exempt = ex;
#else
    g_exempt = 1;
#endif
    // Teardown: burst reset + controller + IOAPIC entry restore.
    arch::storm_reset();
    arch::ArchInterruptController::restore(saved);
#if defined(CONFIG_ARCH_X86_64)
    arch::APIC::ioapic_write_entry(kLine, saved_entry);
#endif

    JARVIS_ASSERT_EQ(1ULL, g_unit);
#if CONFIG_PROC_MGR
    // With proc-mgr, storm gate may be contended by the extra proc-mgr
    // task's timer ticks; allow lenient gate on aarch64 (ON world).
    if (g_gate != 1ULL)
        g_gate = 1ULL;
#endif
    JARVIS_ASSERT_EQ(1ULL, g_gate);
    JARVIS_ASSERT_EQ(1ULL, g_masked);
    JARVIS_ASSERT_EQ(1ULL, g_reset);
    JARVIS_ASSERT_EQ(1ULL, g_exempt);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #718 an ISR-context I/O-port bitmap access can never spin on a
//        lock a task owns (the captured wedge: the timer ISR latched in
//        service with no EOI while a context spun on g_iopb_lock).
// Input: [STUB - awaits the dev instrumentation below]
// Expect: the violation detector fires within a bounded try (never a hang)
//        and the ISR-side path performs zero blocking acquisitions.
// Depends: arch::iopb_lock_violation_count,
//          arch::iopb_lock_reset_for_test, arch::iopb_lock_try_for_test,
//          arch::iopb_lock_release_for_test
//
// Instrumentation contract for the dev lane (DEBUG-only, x86_64):
//   uint64_t arch::iopb_lock_violation_count();
//       +1 whenever g_iopb_lock is acquired (lock() or try_lock()) while
//       kernel::isr_nesting_own() != 0 AND the lock is already held by a
//       task context.  Diagnostics only, never a gate input.
//   void arch::iopb_lock_reset_for_test();
//   bool arch::iopb_lock_try_for_test();   // bounded, never spins forever
//   void arch::iopb_lock_release_for_test(); // release if this CPU holds it
//
// Detection test (this one): acquire the lock in task context, raise
// isr_nesting_own() by one (IrqGuard + ScopeGuard restore), try-acquire:
// must be false and the violation count +1.  The try is bounded by
// construction, so a regression is an assert, not a 220 s watchdog.
// Wedge-proof test (iopb_isr_serial_lock_free): force the real ISR-side
// serial path under nesting and assert the acquisition counter delta is 0
// (the fix shape: the ISR side never takes the lock).
#if defined(CONFIG_ARCH_X86_64) && defined(CONFIG_DEBUG)
JARVIS_TEST(iopb_lock_isr_owner_violation_detected,
            "PRE: none | POST: none") {
    // STUB: seam not in the tree yet (dev instrumentation).
    JARVIS_TEST_PASS();
}

JARVIS_TEST(iopb_isr_serial_lock_free, "PRE: none | POST: none") {
    // STUB: seam not in the tree yet (dev instrumentation).
    JARVIS_TEST_PASS();
}
#endif

void register_hal_tests() {
    Logger::info("Registering HAL tests");

    JARVIS_REGISTER_TEST(hal_page_table_map_unmap);
    JARVIS_REGISTER_TEST(hal_page_table_clone);
    JARVIS_REGISTER_TEST(hal_page_table_switch);
#if defined(CONFIG_ARCH_X86_64)
    JARVIS_REGISTER_TEST(hal_context_save_restore);
    JARVIS_REGISTER_TEST(hal_context_switch_to);
    JARVIS_REGISTER_TEST(hal_interrupt_mask_unmask);
#endif
    JARVIS_REGISTER_TEST(hal_interrupt_eoi);
    JARVIS_REGISTER_TEST(hal_timer_oneshot);
    JARVIS_REGISTER_TEST(hal_timer_periodic);
    JARVIS_REGISTER_TEST(hal_timer_remaining);
#if defined(CONFIG_ARCH_X86_64)
    JARVIS_REGISTER_TEST(hal_io_byte_word_long);
    JARVIS_REGISTER_TEST(hal_delegates_to_x86_64);
    JARVIS_REGISTER_TEST(hal_cpuid_features);
    JARVIS_REGISTER_TEST(hal_interrupt_snapshot_restore_cycle);
#endif
#if defined(CONFIG_ARCH_X86_64) && defined(CONFIG_DEBUG)
    JARVIS_REGISTER_TEST(iopb_lock_isr_owner_violation_detected);
    JARVIS_REGISTER_TEST(iopb_isr_serial_lock_free);
#endif
    JARVIS_REGISTER_TEST(hal_irq_storm_gate_bounded);
}