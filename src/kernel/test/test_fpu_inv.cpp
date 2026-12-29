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

/// @file test_fpu_inv.cpp
/// @brief FPU/SIMD context invariants (issue #93) — INV-FPU1..3 tests.
///
/// Verifies the hardened #NM handler (docs/specs/fpu-context.md):
///   - INV-FPU1: no dynamic allocation in the vector-7 path.
///   - INV-FPU2: the owner-swap is non-interruptible (#NM is an interrupt
///     gate; the handler runs with IF cleared).
///   - Alignment: the per-TCB FXSAVE area is 64-byte aligned.
///   - Stale-restore regression: #NM with prev_fpu_owner == current (the
///     armed-switch window) must NOT fxrstor stale TCB state over live
///     registers.
/// This file is NOT in the mk/rules.mk filter-out list (test_fpu*.cpp are
/// excluded for GCC-16 / -mgeneral-regs-only reasons); it uses only
/// memory-operand x87 asm + arch::* helpers, never XMM register constraints.

#include <test.hpp>
#include <logger.hpp>
#include <kernel/arch/io.hpp>
#include <kernel/core/global_state.hpp>
#include <kernel/memory/pmm.hpp>
#include <kernel/memory/mempool.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/task/scheduler_integrity.hpp>
#include <kernel/test/resource_tracker.hpp>
#include "test_sched_helpers.hpp"
#if defined(CONFIG_ARCH_X86_64)
#include <kernel/arch/irq_guard.hpp>
#include <kernel/arch/x86_64/hal/percpu.hpp>
#endif

using namespace kernel;

// IEEE 754 double 3.14159 ≈ 0x400921F9F01B866E
static constexpr uint64_t FPU_PI_BITS = 0x400921F9F01B866EULL;
// IEEE 754 double 2.71828 ≈ 0x4005BF0A8B145769ULL
static constexpr uint64_t FPU_EULER_BITS = 0x4005BF0A8B145769ULL;

#if defined(CONFIG_ARCH_X86_64)
namespace {

/// @brief Forces a #NM by setting CR0.TS and executing an x87 instruction.
void force_nm() {
    uint64_t cr0 = arch::read_cr0();
    cr0 |= (1ULL << 3); // TS = 1
    arch::write_cr0(cr0);
    asm volatile("fnop" ::: "memory");
}

/// @brief CR0.TS state.
bool ts_set() {
    return (arch::read_cr0() >> 3) & 1;
}

} // namespace

// Runmode: kernel
// Testidea: INV-FPU1 — the #NM handler performs no dynamic allocation.  A
// forced #NM storm must leave PMM/MemPool/ResourceTracker deltas at zero.
// Input: Snapshot ResourceTracker + PMM; N forced #NM (set CR0.TS + x87 op);
//        re-capture.
// Expect: All deltas == 0; fpu_owner == current; CR0.TS clear after.
// Depends: ResourceTracker, PMM, #NM handler
JARVIS_TEST(fpu_nm_no_alloc, "PRE: none | POST: none") {
    kernel::test::ResourceCounters before;
    kernel::test::ResourceTracker::instance().capture(before);
    uint64_t pages_before = PMM::pool_used_pages();

    auto *current = Scheduler::current_task();
    JARVIS_ASSERT(current != nullptr);

    // Prime the FPU so the #NM path exercises save+restore (owner == current).
    asm volatile("finit" ::: "memory");

    for (uint64_t i = 0; i < 200; ++i)
        force_nm();

    uint64_t pages_after = PMM::pool_used_pages();
    auto *owner = __atomic_load_n(&kernel::fpu_owner_own(),
                                  __ATOMIC_ACQUIRE);

    JARVIS_ASSERT_EQ(pages_before, pages_after);
    JARVIS_ASSERT(owner == current);
    JARVIS_ASSERT(!ts_set());
    kernel::test::ResourceTracker::instance().check(before, __func__);
    asm volatile("finit" ::: "memory");
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: INV-FPU2 — the #NM owner-swap is non-interruptible.  #NM enters
// via an interrupt gate (IF cleared); the kernel is -mgeneral-regs-only so no
// #NM can nest inside an ISR.  fpu_nm_depth_max must stay <= baseline + 1
// across a #NM storm (only the #NM entry itself bumps the depth, never a
// nested timer).
// Input: Reset fpu_nm_depth_max; baseline isr_nesting_depth (harness = 0);
//        N forced #NM.
// Expect: fpu_nm_depth_max <= baseline + 1.
// Depends: fpu_nm_depth_max (global_state), #NM handler
JARVIS_TEST(fpu_nm_nesting_impossible, "PRE: none | POST: none") {
    uint64_t baseline = isr_nesting_own();
    __atomic_store_n(&fpu_nm_depth_max, 0, __ATOMIC_RELEASE);

    asm volatile("finit" ::: "memory");
    for (uint64_t i = 0; i < 200; ++i)
        force_nm();

    uint64_t depth_max =
        __atomic_load_n(&fpu_nm_depth_max, __ATOMIC_ACQUIRE);
    JARVIS_ASSERT(depth_max <= baseline + 1);
    asm volatile("finit" ::: "memory");
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: The per-TCB FXSAVE area is 64-byte aligned and 512 bytes.
// Input: Compile-time static_asserts (offsetof % 64 == 0, sizeof == 512);
//        runtime check on a created TCB.
// Expect: Alignment and size hold; fpu_state_gen starts at 0.
// Depends: TaskControlBlock layout
JARVIS_TEST(fpu_save_area_alignment, "PRE: none | POST: none") {
    // Issue #377: page_table_ privatization made TaskControlBlock
    // non-standard-layout, so offsetof() is -Werror — the type-level
    // alignof/size asserts plus the runtime check below pin the same
    // guarantees.
    static_assert(sizeof(TaskControlBlock::fpu_state) == 512,
                  "fpu_state must be exactly 512 bytes (FXSAVE)");
    static_assert(alignof(TaskControlBlock::fpu_state) == 64,
                  "fpu_state alignment must be 64 (issue #93)");

    auto *t = TaskControlBlock::create([]() {}, 1, 10);
    JARVIS_ASSERT(t != nullptr);
    JARVIS_ASSERT(reinterpret_cast<uintptr_t>(&t->fpu_state) % 64 == 0);
    JARVIS_ASSERT_EQ(0U, static_cast<unsigned>(t->fpu_state_gen));

    // Created via create() without add_task(), so teardown goes through
    // destroy() (cleanup() frees TCB/kernel-stack/resources + MemPool::free)
    // rather than terminate_and_drain2 (designed for add_task()-registered
    // tasks — otherwise TCB + stack + per-task resources leak PMM+5).
    TaskControlBlock::destroy(t);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Regression for the stale-restore S1 (issue #93): #NM with
// prev_fpu_owner == current (the armed-switch window where TS was published
// but the deferred switch has not applied) must NOT fxrstor stale TCB state
// over live registers.  The owner's live ST0 must survive the round-trip.
// Input: Arm TS, then finit (fires #NM with prev==nullptr → establishes
//        owner==current); fldl pi; set CR0.TS again (simulate armed arm);
//        fldl euler (fires #NM with prev==current); read back.
// Expect: After the retried load, ST0 holds euler then pi — live state
//         preserved, no stale clobber.
// Depends: #NM handler stale-restore guard
JARVIS_TEST(fpu_nm_own_arm_no_clobber, "PRE: none | POST: none") {
    uint64_t r1 = 0;
    uint64_t r2 = 0;

    // snapshot_restore resets fpu_owner to nullptr, so the FIRST FPU op of
    // this test must fire #NM to establish owner==current.  Arm TS first:
    // finit fires #NM with prev==nullptr → init path, owner = harness.
    uint64_t cr0 = arch::read_cr0();
    cr0 |= (1ULL << 3);
    arch::write_cr0(cr0);
    asm volatile("finit\n"
                 "fldl %0" // pi -> ST0 (owner now == harness)
                 :
                 : "m"(FPU_PI_BITS)
                 : "memory");

    // Simulate the published-but-unapplied switch arm: TS set, owner still
    // current.  The next x87 op fires #NM with prev_fpu_owner == current.
    force_nm();

    // This retried load must NOT have clobbered the live x87 stack with stale
    // TCB state: fldl pushes euler onto ST0, fstpl pops it into r1, and the
    // second fstpl pops the original pi into r2.
    asm volatile("fldl %0\n"
                 "fstpl %1\n"
                 "fstpl %2"
                 :
                 : "m"(FPU_EULER_BITS), "m"(r1), "m"(r2)
                 : "memory");

    JARVIS_ASSERT_EQ(FPU_EULER_BITS, r1);
    JARVIS_ASSERT_EQ(FPU_PI_BITS, r2);
    asm volatile("finit" ::: "memory");
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: FPU ownership is per-CPU (issue #151): the harness restore
//           clears EVERY slot (no cross-test owner leak), and the own-slot
//           accessor round-trips without disturbing other slots.
// Input: Read all slots at entry; write a sentinel via fpu_owner_own().
// Expect: All slots null at entry; sentinel visible via the accessor while
//         every other slot stays null; all slots null after manual restore.
// Depends: test_isolate restore loop, fpu_owner_own() (issue #151)
JARVIS_TEST(fpu_owner_percpu_reset, "PRE: none | POST: none") {
    // Hardened entry (x86_64 core_task flake on the merged F1/F2/#583
    // tree): a timer tick in the restore->entry window may switch to a
    // READY user daemon; the switch's lazy-FPU arm (CR0.TS) makes the
    // daemon's first SSE fault #NM, recording the daemon as fpu_owner.
    // That is legal system activity, not a cross-test leak — but it
    // breaks the entry-null premise. Under one IrqGuard (no switch can
    // intervene): snapshot pre-values, tolerate live non-harness owners
    // (daemon noise), FAIL on harness owners (only tests run as harness,
    // so a harness owner at entry proves restore failed to clear) and on
    // invalid pointers (wild write). Then clear and assert null.
    auto *harness = Scheduler::get_harness_task();
    JARVIS_ASSERT(harness != nullptr);
    {
        arch::IrqGuard irq_guard{};
        for (uint64_t cpu = 0; cpu < CONFIG_MAX_CPUS; ++cpu) {
            auto *pre = __atomic_load_n(&arch::per_cpu[cpu].fpu_owner,
                                        __ATOMIC_ACQUIRE);
            if (pre != nullptr) {
                Logger::raw_write("[FPU-ENTRY] cpu=");
                Logger::print_dec(cpu);
                Logger::raw_write(" owner=0x");
                Logger::print_hex(reinterpret_cast<uint64_t>(pre));
                Logger::raw_write("\n");
                JARVIS_ASSERT(sched_verify::validate_task_ptr(pre, "fpu-entry"));
                JARVIS_ASSERT(pre != harness);
            }
            __atomic_store_n(&arch::per_cpu[cpu].fpu_owner,
                             (TaskControlBlock *)nullptr, __ATOMIC_RELEASE);
        }
        for (uint64_t cpu = 0; cpu < CONFIG_MAX_CPUS; ++cpu)
            JARVIS_ASSERT(arch::per_cpu[cpu].fpu_owner == nullptr);
    }
    auto *sentinel =
        reinterpret_cast<TaskControlBlock *>(uintptr_t(0xF900));
    {
        arch::IrqGuard irq_guard{};
        __atomic_store_n(&fpu_owner_own(), sentinel, __ATOMIC_RELEASE);
        auto *via_accessor =
            __atomic_load_n(&fpu_owner_own(), __ATOMIC_ACQUIRE);
        JARVIS_ASSERT(via_accessor == sentinel);
        for (uint64_t cpu = 0; cpu < CONFIG_MAX_CPUS; ++cpu) {
            if (cpu == arch::cpu_index())
                continue;
            JARVIS_ASSERT(arch::per_cpu[cpu].fpu_owner == nullptr);
        }
        __atomic_store_n(&fpu_owner_own(),
                         (TaskControlBlock *)nullptr, __ATOMIC_RELEASE);
        // #799 family: the all-CPU re-check must stay inside the guard —
        // between the clear above and an unguarded check, a timer tick
        // can dispatch an FPU-using task whose first FPU touch re-arms
        // per_cpu[cpu].fpu_owner and flakes the assert (observed
        // 1-in-4 locally, x86_64 core_task 26/65).
        for (uint64_t cpu = 0; cpu < CONFIG_MAX_CPUS; ++cpu)
            JARVIS_ASSERT(arch::per_cpu[cpu].fpu_owner == nullptr);
    }
    JARVIS_TEST_PASS();
}
#endif  // CONFIG_ARCH_X86_64

void register_fpu_inv_tests() {
    Logger::info("Registering fpu_invariants tests");
#if defined(CONFIG_ARCH_X86_64)
    JARVIS_REGISTER_TEST(fpu_nm_no_alloc);
    JARVIS_REGISTER_TEST(fpu_nm_nesting_impossible);
    JARVIS_REGISTER_TEST(fpu_save_area_alignment);
    JARVIS_REGISTER_TEST(fpu_nm_own_arm_no_clobber);
    JARVIS_REGISTER_TEST(fpu_owner_percpu_reset);
#endif  // CONFIG_ARCH_X86_64
}
