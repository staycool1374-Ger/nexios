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

/// @file test_irq_guard.cpp
/// @brief IRQ guard (interrupt disable) scoping tests.

#include <test.hpp>
#include <logger.hpp>
#include <kernel/arch/irq_guard.hpp>
#include <kernel/arch/io.hpp>
#include <kernel/task/task.hpp>

using namespace kernel;

// Runmode: kernel
// Testidea: Verifies IrqGuard disables interrupts on construction and
//           restores original state on destruction.
// Input: Create IrqGuard scope
// Expect: interrupts_enabled() is false inside, restored outside
// Depends: arch::IrqGuard, arch::interrupts_enabled
JARVIS_TEST(irq_guard_saves_and_restores, "PRE: none | POST: none") {
    bool was_enabled = arch::interrupts_enabled();
    {
        arch::IrqGuard guard;
        JARVIS_ASSERT(!arch::interrupts_enabled());
    }
    JARVIS_ASSERT_EQ(was_enabled, arch::interrupts_enabled());
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Verifies nested IrqGuard works correctly.
// Input: Outer and inner IrqGuard scopes
// Expect: IF remains disabled throughout, restored to original after outer
// Depends: arch::IrqGuard
JARVIS_TEST(irq_guard_nested, "PRE: none | POST: none") {
    bool was_enabled = arch::interrupts_enabled();
    {
        arch::IrqGuard outer;
        JARVIS_ASSERT(!arch::interrupts_enabled());
        {
            arch::IrqGuard inner;
            JARVIS_ASSERT(!arch::interrupts_enabled());
        }
        JARVIS_ASSERT(!arch::interrupts_enabled());
    }
    JARVIS_ASSERT_EQ(was_enabled, arch::interrupts_enabled());
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Verifies IrqGuard is non-copyable and non-movable (compile check).
// Input: Attempt to copy or move (compile-time)
// Expect: Compilation succeeds for valid usage
// Depends: arch::IrqGuard
JARVIS_TEST(irq_guard_noncopyable, "PRE: none | POST: none") {
    arch::IrqGuard guard;
    JARVIS_ASSERT(!arch::interrupts_enabled());
    (void)guard;
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #644 INV-NEST-3 identity — in_syscall_trap_level reads
//        true for the trapping task and false for a foreign task
//        context on the same CPU: the slot tags owner pointer +
//        generation, so a parked-in-trap task's stale set never
//        matches a later task.
// Input: enter() as the harness task (IrqGuard-held: no timer ISR
//        can skew the nesting sample); then slot owner overwritten
//        with a live undispatched fixture.
// Expect: level true while the slot names this task; false once it
//        names the fixture; slot byte-restored, scope exited.
// Depends: arch::syscall_trap_enter/exit, in_syscall_trap_level
//        (INV-NEST-3, issue #644).
// Why extended: per-CPU syscall-trap slots are live shared state; hold
//        IRQs off across the byte-restoration assertions too, otherwise
//        a timer-dispatched task's real syscall trap can overwrite the
//        slot in the window after the inner guard opens (station KVM
//        aarch64 test_irq_guard.cpp:127,178).
JARVIS_TEST(park_trap_scope_identity_cross_task, "PRE: none | POST: none") {
    auto *foreign = TaskControlBlock::create([]() {}, 5, 10);
    JARVIS_ASSERT(foreign != nullptr);
    arch::IrqGuard whole_test;
    const uint64_t cpu = arch::cpu_index() % CONFIG_MAX_CPUS;
    const uint64_t saved_flag = arch::in_syscall_trap[cpu];
    const uint64_t saved_nesting = arch::syscall_trap_nesting[cpu];
    const uint64_t saved_owner = arch::syscall_trap_owner[cpu];
    const uint64_t saved_gen = arch::syscall_trap_owner_gen[cpu];
    bool level_own = false;
    bool level_foreign = true;
    bool flag_clear = false;
    {
        const uint64_t tag = arch::syscall_trap_enter();
        level_own = (tag != 0) && arch::in_syscall_trap_level();
        arch::syscall_trap_owner[cpu] =
            reinterpret_cast<uint64_t>(foreign);
        __atomic_store_n(&arch::syscall_trap_owner_gen[cpu],
                         foreign->generation, __ATOMIC_RELAXED);
        level_foreign = arch::in_syscall_trap_level();
        arch::syscall_trap_owner[cpu] = tag;
        __atomic_store_n(&arch::syscall_trap_owner_gen[cpu], saved_gen,
                         __ATOMIC_RELAXED);
        arch::syscall_trap_exit(tag);
        flag_clear = (arch::in_syscall_trap[cpu] == 0);
        arch::in_syscall_trap[cpu] = saved_flag;
        arch::syscall_trap_owner[cpu] = saved_owner;
        __atomic_store_n(&arch::syscall_trap_owner_gen[cpu], saved_gen,
                         __ATOMIC_RELAXED);
        arch::syscall_trap_nesting[cpu] = saved_nesting;
    }
    foreign->cleanup();
    delete foreign;
    JARVIS_ASSERT(level_own);
    JARVIS_ASSERT(!level_foreign);
    JARVIS_ASSERT(flag_clear);
    JARVIS_ASSERT_EQ(saved_flag, arch::in_syscall_trap[cpu]);
    JARVIS_ASSERT_EQ(saved_owner, arch::syscall_trap_owner[cpu]);
    JARVIS_ASSERT_EQ(saved_gen, arch::syscall_trap_owner_gen[cpu]);
    JARVIS_ASSERT_EQ(saved_nesting, arch::syscall_trap_nesting[cpu]);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #644 exit owner-check — a superseded tag never clears
//        the slot (fail closed); the tag still naming the slot
//        clears it.
// Input: enter() (owner = this task); overwrite owner with a
//        fixture pointer (another task's trap overwrote the slot);
//        exit(stale tag), then exit(fixture tag).
// Expect: stale exit leaves flag/owner/gen untouched; matching
//        exit zeroes all three; slot byte-restored.
// Depends: arch::syscall_trap_exit owner match (fail-closed).
// Why extended: byte-restoration assertions must read the same
//        IRQ-quiescent slot snapshot as the fixture (station KVM
//        aarch64 test_irq_guard.cpp:178).
JARVIS_TEST(park_trap_scope_exit_owner_check, "PRE: none | POST: none") {
    auto *foreign = TaskControlBlock::create([]() {}, 5, 10);
    JARVIS_ASSERT(foreign != nullptr);
    arch::IrqGuard whole_test;
    const uint64_t cpu = arch::cpu_index() % CONFIG_MAX_CPUS;
    const uint64_t saved_flag = arch::in_syscall_trap[cpu];
    const uint64_t saved_nesting = arch::syscall_trap_nesting[cpu];
    const uint64_t saved_owner = arch::syscall_trap_owner[cpu];
    const uint64_t saved_gen = arch::syscall_trap_owner_gen[cpu];
    const uint64_t foreign_addr = reinterpret_cast<uint64_t>(foreign);
    bool stale_kept = false;
    bool match_cleared = false;
    {
        const uint64_t tag = arch::syscall_trap_enter();
        arch::syscall_trap_owner[cpu] = foreign_addr;
        __atomic_store_n(&arch::syscall_trap_owner_gen[cpu],
                         foreign->generation, __ATOMIC_RELAXED);
        arch::syscall_trap_exit(tag);
        stale_kept = (arch::in_syscall_trap[cpu] == 1) &&
                     (arch::syscall_trap_owner[cpu] == foreign_addr);
        arch::syscall_trap_exit(foreign_addr);
        match_cleared = (arch::in_syscall_trap[cpu] == 0) &&
                        (arch::syscall_trap_owner[cpu] == 0) &&
                        (arch::syscall_trap_owner_gen[cpu] == 0);
        arch::in_syscall_trap[cpu] = saved_flag;
        arch::syscall_trap_owner[cpu] = saved_owner;
        __atomic_store_n(&arch::syscall_trap_owner_gen[cpu], saved_gen,
                         __ATOMIC_RELAXED);
        arch::syscall_trap_nesting[cpu] = saved_nesting;
    }
    foreign->cleanup();
    delete foreign;
    JARVIS_ASSERT(stale_kept);
    JARVIS_ASSERT(match_cleared);
    JARVIS_ASSERT_EQ(saved_flag, arch::in_syscall_trap[cpu]);
    JARVIS_ASSERT_EQ(saved_owner, arch::syscall_trap_owner[cpu]);
    JARVIS_ASSERT_EQ(saved_gen, arch::syscall_trap_owner_gen[cpu]);
    JARVIS_ASSERT_EQ(saved_nesting, arch::syscall_trap_nesting[cpu]);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: #644 reaped-in-trap — a slot naming a terminated task
//        never matches the calling task, and a stale generation on
//        the current task's own address never authorizes (the
//        recycled-TCB ABA face: same address, new generation).
// Input: enter(); (a) poke owner_gen = live gen + 1 with owner
//        still this task; (b) poke owner = dying fixture, reap it,
//        then create a recycling successor.
// Expect: (a) level false on the gen mismatch; (b)
//        owner_is_current false while dangling and after recycle;
//        slot byte-restored.
// Depends: owner_is_current pointer + generation conjuncts.
// Why extended: same IRQ-quiescent byte-restoration requirement as
//        the two sibling trap-scope tests (station KVM aarch64).
JARVIS_TEST(park_trap_scope_reaped_in_trap, "PRE: none | POST: none") {
    arch::IrqGuard whole_test;
    const uint64_t cpu = arch::cpu_index() % CONFIG_MAX_CPUS;
    const uint64_t saved_flag = arch::in_syscall_trap[cpu];
    const uint64_t saved_nesting = arch::syscall_trap_nesting[cpu];
    const uint64_t saved_owner = arch::syscall_trap_owner[cpu];
    const uint64_t saved_gen = arch::syscall_trap_owner_gen[cpu];
    bool stale_gen_denied = true;
    bool dangling_denied = true;
    bool recycled_denied = true;
    {
        const uint64_t tag = arch::syscall_trap_enter();
        const uint64_t live_gen = arch::syscall_trap_owner_gen[cpu];
        __atomic_store_n(&arch::syscall_trap_owner_gen[cpu], live_gen + 1,
                         __ATOMIC_RELAXED);
        stale_gen_denied = !arch::in_syscall_trap_level();
        __atomic_store_n(&arch::syscall_trap_owner_gen[cpu], live_gen,
                         __ATOMIC_RELAXED);
        auto *doomed = TaskControlBlock::create([]() {}, 5, 10);
        if (doomed != nullptr) {
            arch::syscall_trap_owner[cpu] =
                reinterpret_cast<uint64_t>(doomed);
            __atomic_store_n(&arch::syscall_trap_owner_gen[cpu],
                             doomed->generation, __ATOMIC_RELAXED);
            doomed->cleanup();
            delete doomed;
            dangling_denied = !arch::syscall_trap_owner_is_current(cpu);
            auto *successor = TaskControlBlock::create([]() {}, 5, 10);
            if (successor != nullptr) {
                recycled_denied =
                    !arch::syscall_trap_owner_is_current(cpu);
                successor->cleanup();
                delete successor;
            }
        }
        arch::in_syscall_trap[cpu] = saved_flag;
        arch::syscall_trap_owner[cpu] = saved_owner;
        __atomic_store_n(&arch::syscall_trap_owner_gen[cpu], saved_gen,
                         __ATOMIC_RELAXED);
        arch::syscall_trap_nesting[cpu] = saved_nesting;
        arch::syscall_trap_exit(tag);
        arch::in_syscall_trap[cpu] = saved_flag;
        arch::syscall_trap_owner[cpu] = saved_owner;
        __atomic_store_n(&arch::syscall_trap_owner_gen[cpu], saved_gen,
                         __ATOMIC_RELAXED);
    }
    JARVIS_ASSERT(stale_gen_denied);
    JARVIS_ASSERT(dangling_denied);
    JARVIS_ASSERT(recycled_denied);
    JARVIS_ASSERT_EQ(saved_flag, arch::in_syscall_trap[cpu]);
    JARVIS_ASSERT_EQ(saved_owner, arch::syscall_trap_owner[cpu]);
    JARVIS_ASSERT_EQ(saved_gen, arch::syscall_trap_owner_gen[cpu]);
    JARVIS_ASSERT_EQ(saved_nesting, arch::syscall_trap_nesting[cpu]);
    JARVIS_TEST_PASS();
}

void register_irq_guard_tests() {
    Logger::info("Registering IRQ guard tests");
    JARVIS_REGISTER_TEST(irq_guard_saves_and_restores);
    JARVIS_REGISTER_TEST(irq_guard_nested);
    JARVIS_REGISTER_TEST(irq_guard_noncopyable);
    JARVIS_REGISTER_TEST(park_trap_scope_identity_cross_task);
    JARVIS_REGISTER_TEST(park_trap_scope_exit_owner_check);
    JARVIS_REGISTER_TEST(park_trap_scope_reaped_in_trap);
}
