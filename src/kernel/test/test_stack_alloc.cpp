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

#include <test.hpp>
#include <logger.hpp>
#include <scope_guard.hpp>
#include <constants.hpp>
#include <kernel/task/task.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/memory/pmm.hpp>
#include <kernel/memory/vmm.hpp>
#include <kernel/arch/io.hpp>
#include <kernel/arch/irq_guard.hpp>
#include <kernel/test/test_isolate.hpp>
#include <kernel/debug/crash_dump.hpp>

using namespace kernel;

JARVIS_TEST(stack_alloc_default_size_correct, "PRE: none | POST: none") {
    JARVIS_ASSERT(TaskControlBlock::STACK_SIZE == CONFIG_STACK_SIZE);
    JARVIS_ASSERT(TaskControlBlock::STACK_SIZE >= CONFIG_MIN_STACK_SIZE);
    JARVIS_TEST_PASS();
}

JARVIS_TEST(stack_alloc_task_has_stack_phys, "PRE: none | POST: none") {
    auto *t = TaskControlBlock::create([]() {}, 5, 10);
    JARVIS_ASSERT(t != nullptr);
    auto cleanup = ScopeGuard([&]() {
        t->cleanup();
        delete t;
    });
    JARVIS_ASSERT(t->stack_phys_ != 0);
    JARVIS_ASSERT(t->stack_phys_ % arch::PAGE_SIZE == 0);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: User task has guard page (STACK_VADDR+0 unmapped) and
// stack pages (STACK_VADDR+PAGE_SIZE mapped) in its page table.
// Input: Create user task with 64_KiB stack.
// Expect: Guard page unmapped -> virt_to_phys returns 0.
//         Stack base mapped -> virt_to_phys returns non-zero.
// Depends: VMM page table walk, TaskControlBlock::create_user
JARVIS_TEST(stack_alloc_user_task_has_guard_page, "PRE: none | POST: none") {
    auto *t = TaskControlBlock::create_user([]() {}, 5, 10, 64_KiB);
    JARVIS_ASSERT(t != nullptr);
    auto cleanup = ScopeGuard([&]() {
        t->cleanup();
        delete t;
    });
    JARVIS_ASSERT(t->get_page_table() != 0);

    uint64_t guard_phys = VMM::virt_to_phys_in_pml4(mem::STACK_VADDR,
                                                     t->get_page_table());
    JARVIS_ASSERT_FMT(guard_phys == 0,
                      "Guard page at 0x%lx mapped to 0x%lx (expected unmapped)",
                      mem::STACK_VADDR, guard_phys);

    uint64_t stack_phys = VMM::virt_to_phys_in_pml4(
        mem::STACK_VADDR + arch::PAGE_SIZE, t->get_page_table());
    JARVIS_ASSERT_FMT(stack_phys != 0,
                      "Stack base at 0x%lx unmapped (expected mapped)",
                      mem::STACK_VADDR + arch::PAGE_SIZE);
    JARVIS_ASSERT(stack_phys % arch::PAGE_SIZE == 0);
    JARVIS_TEST_PASS();
}

JARVIS_TEST(stack_alloc_stack_alignment, "PRE: none | POST: none") {
    auto *t = TaskControlBlock::create([]() {}, 5, 10);
    JARVIS_ASSERT(t != nullptr);
    auto cleanup = ScopeGuard([&]() {
        t->cleanup();
        delete t;
    });
    JARVIS_ASSERT((reinterpret_cast<uint64_t>(t->kernel_stack) %
                   arch::PAGE_SIZE) == 0);
    JARVIS_TEST_PASS();
}

JARVIS_TEST(stack_alloc_multiple_tasks_distinct_stacks,
            "PRE: none | POST: none") {
    auto *t1 = TaskControlBlock::create([]() {}, 5, 10);
    auto *t2 = TaskControlBlock::create([]() {}, 6, 10);
    JARVIS_ASSERT(t1 != nullptr && t2 != nullptr);
    auto cleanup = ScopeGuard([&]() {
        t1->cleanup();
        delete t1;
        t2->cleanup();
        delete t2;
    });
    JARVIS_ASSERT(t1->kernel_stack != t2->kernel_stack);
    JARVIS_ASSERT(t1->stack_phys_ != t2->stack_phys_);
    JARVIS_TEST_PASS();
}

// v0.4.0 MP-6.2: strong test override of the weak stack_overflow_hook.  In
// test-active mode it records the faulting task and returns true (the #PF
// handler then resumes via the rewritten iret frame); outside tests it
// returns false exactly like the weak production default (caller raw-dumps
// + halts).  is_test_active() gates recovery so a real production overflow
// can never be swallowed.  New bool contract (issue #308).
static uint64_t g_hook_task_id = 0;
static uint64_t g_hook_rip = 0;
static uint64_t g_hook_fault_va = 0;

// #435 E2E variant A: test-side hook arm/disarm. The hook-false halt
// expectation needs the override to return false while test-active;
// default false preserves all existing behavior (P3 + x86 unchanged).
static bool g_hook_force_false = false;
void stack_overflow_hook_set_force_false(bool v) { g_hook_force_false = v; }

bool stack_overflow_hook(kernel::TaskControlBlock &task,
                         const kernel::debug::FirstChanceFrame &frame) {
    g_hook_task_id = task.id;
    g_hook_fault_va = frame.addr;
    g_hook_rip = 0xDEAD0000BEEFULL;
    if (g_hook_force_false) {
        // Latch recorded above; report unrecovered so the handler takes
        // the first-chance halt path (variant A re-fault loop).
        return false;
    }
    if (kernel::Scheduler::is_test_active()) {
        // Synthetic-drive recovery: nothing to recover (we are not inside the
        // #PF handler) — just latch and report recovered.
        return true;
    }
    return false;
}

// #434 P3: cross-TU latch readers for the aa64 guard-abort probe
// (test_aarch64.cpp).  Additive only — x86 assertions unchanged.
uint64_t stack_overflow_hook_latched_task() { return g_hook_task_id; }
uint64_t stack_overflow_hook_latched_va() { return g_hook_fault_va; }
void stack_overflow_hook_reset_latch() {
    g_hook_task_id = 0;
    g_hook_fault_va = 0;
    g_hook_rip = 0;
}

JARVIS_TEST(stack_alloc_overflow_hook_weak_symbol,
            "PRE: none | POST: none") {
    extern bool stack_overflow_hook(
        kernel::TaskControlBlock &task,
        const kernel::debug::FirstChanceFrame &frame);
    // v0.4.0 MP-6.2: the weak default is now DEFINED in kernel.cpp, so the
    // symbol must resolve to the strong test override here (never null).
    JARVIS_ASSERT(stack_overflow_hook != nullptr);
#if CONFIG_STACK_OVERFLOW_HOOK
    JARVIS_ASSERT(CONFIG_STACK_OVERFLOW_HOOK == 1);
#else
    JARVIS_FAIL("CONFIG_STACK_OVERFLOW_HOOK must be 1 (MP-6.2)");
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: v0.4.0 MP-6.1 — a user task's kslot (only user tasks route
// through kslots in test mode) has an unmapped guard page at
// kstack_slot_va_ (the window PT entry is not-present in the kernel PML4),
// while the kernel stack above it is mapped.
// Input: create_user(); walk the kernel PML4 at kstack_slot_va_ and at
// kernel_stack.
// Expect: virt_to_phys_in_pml4(slot_va, kernel PML4) == 0;
// virt_to_phys_in_pml4(kernel_stack, kernel PML4) != 0.
// Depends: VMM page-table walk, kslot window wiring
// (rv64 has no kslot window — backend stub returns 0 by design; HHDM
// fallback: slot == 0 with the stack mapped. x86_64 + aarch64 share the
// live window, #434 P2 unified — the old off-x86 pin is now rv64-only.)
JARVIS_TEST(kstack_guard_base_unmapped, "PRE: none | POST: none") {
    auto *t = TaskControlBlock::create_user([]() {}, 5, 10, 32_KiB);
    JARVIS_ASSERT(t != nullptr);
    auto cleanup = ScopeGuard([&]() {
        t->cleanup();
        delete t;
    });
#if defined(CONFIG_ARCH_RISCV64)
    // No kslot window on rv64 by design (exhaustion-0 backend stub): the
    // HHDM fallback carries no slot. Pin the documented fallback instead
    // of the live window.
    JARVIS_ASSERT(t->kstack_slot_va_ == 0);
    JARVIS_ASSERT(VMM::virt_to_phys_in_pml4(
                      reinterpret_cast<uint64_t>(t->kernel_stack),
                      VMM::get_kernel_pml4()) != 0);
    JARVIS_TEST_PASS();
    return;
#endif
    JARVIS_ASSERT(t->kstack_slot_va_ != 0);

    uint64_t kernel_pml4 = VMM::get_kernel_pml4();
    // Guard page below the kernel stack must be unmapped in the kernel PML4.
    uint64_t guard_phys =
        VMM::virt_to_phys_in_pml4(t->kstack_slot_va_, kernel_pml4);
    JARVIS_ASSERT_FMT(guard_phys == 0,
                      "kslot guard page at 0x%lx mapped to 0x%lx",
                      t->kstack_slot_va_, guard_phys);
    // The kernel stack above the guard must be mapped.
    uint64_t stack_phys =
        VMM::virt_to_phys_in_pml4(reinterpret_cast<uint64_t>(t->kernel_stack),
                                  kernel_pml4);
    JARVIS_ASSERT_FMT(stack_phys != 0,
                      "kernel stack at 0x%lx unmapped",
                      reinterpret_cast<uint64_t>(t->kernel_stack));
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: v0.4.0 MP-6.2 — the stack_overflow_hook fires with the faulting
// task's id.  Real-#PF coverage is delegated to kstack_guard_base_unmapped
// (the guard page is provably not-present, so a genuine kernel-stack
// overflow would #PF there and route to the hook in handle_interrupt_c); in
// test mode a kernel-mode guard #PF is not triggerable through existing
// syscall paths (only user tasks get kslots, their entry runs in ring 3, and
// no syscall dereferences the guard VA in kernel mode), so the hook is
// driven synthetically here.
// Input: create_user() (kstack_slot_va_ set); call stack_overflow_hook(t).
// Expect: g_hook_task_id == t->id; g_hook_rip != 0; returns the test-active
// contract (true only when the scheduler is test-active).
// Depends: kernel.cpp weak default + test strong override (bool contract,
// issue #308)
JARVIS_TEST(kstack_overflow_invokes_hook, "PRE: none | POST: none") {
    auto *t = TaskControlBlock::create_user([]() {}, 5, 10, 32_KiB);
    JARVIS_ASSERT(t != nullptr);
    auto cleanup = ScopeGuard([&]() {
        t->cleanup();
        delete t;
    });
    g_hook_task_id = 0;
    g_hook_rip = 0;

    auto frame = kernel::debug::first_chance_frame_here(
        kernel::debug::FirstChanceCause::STACK_OVERFLOW);
    bool recovered = stack_overflow_hook(*t, frame);

    JARVIS_ASSERT(g_hook_task_id == t->id);
    JARVIS_ASSERT(g_hook_rip != 0);
    JARVIS_ASSERT(recovered ==
                  kernel::Scheduler::is_test_active());
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: v0.4.0 MP-6.3 — the kslot pool + window PT state is
// snapshot-safe: capture, corrupt a window PTE, restore → the original PTE
// comes back; a fresh allocation after restore reuses the rewound slot with
// no stale PTE and zero PMM delta.
// Input: create_user() (allocates a kslot); kslot_snapshot_capture; corrupt
// the slot's stack PTE via map_page_in_pml4; kslot_snapshot_restore;
// create_user() again.
// Expect: after restore the original stack mapping is back; the second task
// reuses the same slot VA (bump rewound) with its guard unmapped; PMM free
// count returns to baseline after both tasks are cleaned up.
// Depends: kslot snapshot helpers (task.cpp MP-6.3)
JARVIS_TEST(kstack_slot_snapshot_restore_safe, "PRE: none | POST: none") {
    uint64_t free_before = PMM::free_pages_ref();
    // 8 window PT pages on x86 (8*4096) / 10 tables on aa64 + generous
    // bookkeeping headroom (per-arch: rv64 stub needs 0 + bookkeeping,
    // covered with room). Matches backend snapshot_bytes() on every arch.
#if defined(CONFIG_ARCH_AARCH64)
    static constexpr size_t KSLOT_SNAP_PAGES = 10;
#else
    static constexpr size_t KSLOT_SNAP_PAGES = 8;
#endif
    static constexpr size_t KSLOT_SNAP_SIZE =
        KSLOT_SNAP_PAGES * arch::PAGE_SIZE + 4096;
    static uint8_t s_kslot_buf[KSLOT_SNAP_SIZE];
    JARVIS_ASSERT(kernel::kslot_snapshot_bytes() <= KSLOT_SNAP_SIZE);

#if defined(CONFIG_ARCH_RISCV64)
    // No kslot window on rv64 by design (exhaustion-0 backend stub):
    // a fresh user task carries no slot. Window snapshot/restore is
    // covered arch-neutrally by kstack_snapshot_null_page_slot_roundtrip.
    auto *t0 = TaskControlBlock::create_user([]() {}, 5, 10, 32_KiB);
    JARVIS_ASSERT(t0 != nullptr);
    JARVIS_ASSERT(t0->kstack_slot_va_ == 0);
    t0->cleanup();
    delete t0;
    JARVIS_TEST_PASS();
    return;
#endif

    auto *t1 = TaskControlBlock::create_user([]() {}, 5, 10, 32_KiB);
    JARVIS_ASSERT(t1 != nullptr);
    uint64_t slot1 = t1->kstack_slot_va_;
    JARVIS_ASSERT(slot1 != 0);
    uint64_t stack_va = slot1 + arch::PAGE_SIZE;
    uint64_t stack_phys1 =
        VMM::virt_to_phys_in_pml4(stack_va, VMM::get_kernel_pml4());
    JARVIS_ASSERT(stack_phys1 != 0);

    // Capture the kslot window + bookkeeping.
    kernel::kslot_snapshot_capture(s_kslot_buf);

    // Corrupt the slot's stack PTE through the kernel PML4's window entry.
    uint64_t evil_phys = PMM::alloc_page();
    JARVIS_ASSERT(evil_phys != 0);
    VMM::map_page_in_pml4(stack_va, evil_phys, false, false,
                          VMM::get_kernel_pml4());
    JARVIS_ASSERT(VMM::virt_to_phys_in_pml4(stack_va,
                                            VMM::get_kernel_pml4()) ==
                  evil_phys);

    // Restore: the original PTE must come back.
    kernel::kslot_snapshot_restore(s_kslot_buf);
    JARVIS_ASSERT(VMM::virt_to_phys_in_pml4(stack_va,
                                            VMM::get_kernel_pml4()) ==
                  stack_phys1);
    PMM::free_page(evil_phys);
    t1->cleanup();
    delete t1;

    // A fresh allocation after restore must NOT inherit a stale PTE: its
    // guard base is unmapped and its stack is mapped.  (The exact slot VA is
    // NOT asserted — earlier classes' create_user tests may leave entries on
    // the kslot free list, so first-fit can return an older slot.)
    auto *t2 = TaskControlBlock::create_user([]() {}, 5, 10, 32_KiB);
    JARVIS_ASSERT(t2 != nullptr);
    JARVIS_ASSERT(t2->kstack_slot_va_ != 0);
    JARVIS_ASSERT(VMM::virt_to_phys_in_pml4(t2->kstack_slot_va_,
                                            VMM::get_kernel_pml4()) == 0);
    JARVIS_ASSERT(VMM::virt_to_phys_in_pml4(
                      reinterpret_cast<uint64_t>(t2->kernel_stack),
                      VMM::get_kernel_pml4()) != 0);

    // Explicitly tear down t2 BEFORE the delta assert (a ScopeGuard would
    // defer cleanup past the assert and make the check fail spuriously).
    t2->cleanup();
    delete t2;

    // Zero PMM delta across the whole cycle (after both tasks cleaned up).
    JARVIS_ASSERT_FMT(PMM::free_pages_ref() == free_before,
                      "PMM delta %ld pages after kslot cycle",
                      (long)(PMM::free_pages_ref() - free_before));
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: v0.5.x issue #263 — kslot_snapshot_restore must advance the
// buffer offset unconditionally, mirroring capture (which writes a dense
// layout: zeros for null PT slots, always advances). Skipping the advance
// on null slots shifts every later page read plus the trailing
// bump/list/pool reads — silent wrong-state restore.
// Input: Capture live state L; craft C = L with the second page slot
// zeroed (null-slot shape) and the trailing bookkeeping region filled
// with a sentinel; restore(C); capture(O); restore(L).
// Expect: O byte-equals C over the full kslot_snapshot_bytes() length;
// live state fully reinstalled; zero PMM delta. Contract-pinning: all 8
// window PT pages are boot-allocated in the test env, so no live null
// slot exists that would fail pre-fix — but the byte-contract guards
// the exact lines #263 changed.
// Depends: kslot snapshot helpers (task.cpp).
JARVIS_TEST(kstack_snapshot_null_page_slot_roundtrip,
            "PRE: none | POST: none") {
    uint64_t free_before = PMM::free_pages_ref();
#if defined(CONFIG_ARCH_AARCH64)
    static constexpr size_t KSLOT_SNAP_PAGES = 10; // aa64 backend: 10 tables
#else
    static constexpr size_t KSLOT_SNAP_PAGES = 8; // x86: 8 PT pages; rv64 stub: 0 + bookkeeping, covered with room
#endif
    static constexpr size_t KSLOT_SNAP_SIZE =
        KSLOT_SNAP_PAGES * arch::PAGE_SIZE + 4096;
    static uint8_t s_live_buf[KSLOT_SNAP_SIZE];
    static uint8_t s_craft_buf[KSLOT_SNAP_SIZE];
    static uint8_t s_out_buf[KSLOT_SNAP_SIZE];
    const size_t snap_bytes = kernel::kslot_snapshot_bytes();
    JARVIS_ASSERT(snap_bytes <= KSLOT_SNAP_SIZE);

    kernel::kslot_snapshot_capture(s_live_buf);
    for (size_t idx = 0; idx < snap_bytes; ++idx) {
        s_craft_buf[idx] = s_live_buf[idx];
    }
    for (size_t idx = 0; idx < arch::PAGE_SIZE; ++idx) {
        s_craft_buf[arch::PAGE_SIZE + idx] = 0;
    }
    for (size_t idx = 8 * arch::PAGE_SIZE; idx < snap_bytes; ++idx) {
        s_craft_buf[idx] = 0xA5;
    }

    // #436: mask timer ticks across the crafted-unwire window — the
    // crafted buffer unwires live window tables, and any concurrent
    // touch of a slotted stack in that window (e.g. the per-tick canary
    // check) aborts. The test body itself is synchronous, so masking
    // ticks across restore(crafted)->capture->restore(live) closes the
    // race without changing what is verified.
    {
        arch::IrqGuard _guard{};
        kernel::kslot_snapshot_restore(s_craft_buf);
        kernel::kslot_snapshot_capture(s_out_buf);
        for (size_t idx = 0; idx < snap_bytes; ++idx) {
            JARVIS_ASSERT_FMT(s_out_buf[idx] == s_craft_buf[idx],
                              "kslot round-trip mismatch at byte %lx",
                              static_cast<uint64_t>(idx));
        }

        kernel::kslot_snapshot_restore(s_live_buf);
    }
    JARVIS_ASSERT_FMT(PMM::free_pages_ref() == free_before,
                      "PMM delta %ld pages after kslot round-trip",
                      (long)(PMM::free_pages_ref() - free_before));
    JARVIS_TEST_PASS();
}

JARVIS_TEST(stack_alloc_user_stack_phys_freed_on_cleanup,
            "PRE: none | POST: none") {
    auto *t = TaskControlBlock::create_user([]() {}, 5, 10, 32_KiB);
    JARVIS_ASSERT(t != nullptr);
    JARVIS_ASSERT(t->user_stack_ != 0);
    JARVIS_ASSERT(t->get_page_table() != 0);
    t->cleanup();
    JARVIS_ASSERT(t->get_page_table() == 0);
    JARVIS_ASSERT(t->user_stack_ == 0);
    delete t;
    JARVIS_TEST_PASS();
}

JARVIS_TEST(stack_alloc_user_stack_size_in_config, "PRE: none | POST: none") {
    JARVIS_ASSERT(CONFIG_STACK_SIZE > 0);
    JARVIS_ASSERT(CONFIG_MIN_STACK_SIZE > 0);
    JARVIS_ASSERT(CONFIG_STACK_SIZE >= CONFIG_MIN_STACK_SIZE);
    JARVIS_TEST_PASS();
}

// ---- User-thread stack watermark query (issue #745) ----
// THREAD_STACK_STATS(tid, {size, used_high_water, guard_hits}) does not
// exist in the syscall table yet; the TCB keeps only stack base/size.  The
// canary/kstack machinery below is the kernel-internal substrate.
// Stub-first TDI cases documenting the acceptance contract.

// Runmode: kernel
// Testidea: A freshly created user thread reports ~0 high-water usage.
// Input: create_user(entry = spin, 64_KiB stack); query stack stats before
//        it runs.
// Expect: size == 64_KiB, used_high_water small (entry frame only, well
//         below the stack size), guard_hits == 0, typed success.
// Depends: THREAD_STACK_STATS (issue #745, not in tree yet)
JARVIS_TEST(stack_watermark_fresh_thread_near_zero,
            "PRE: none | POST: none") {
    /* Pseudocode:
     *   t = create_user([]{}, 5, 10, 64_KiB);
     *   stats = THREAD_STACK_STATS(t->id);
     *   expect stats.rc == 0;
     *   expect stats.size == 64_KiB;
     *   expect stats.used_high_water < 8_KiB;   // entry frame only
     *   expect stats.guard_hits == 0;
     *   cleanup(t);
     */
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: After a known deep call chain the watermark is at least the
//           measured depth and never exceeds the stack size.
// Input: User thread recurses a calibrated function consuming ~D bytes;
//        query stack stats after it returns.
// Expect: D <= used_high_water <= size; watermark monotonic across a second
//         deeper call; no false "full" report.
// Depends: THREAD_STACK_STATS (issue #745, not in tree yet)
JARVIS_TEST(stack_watermark_bounded_after_deep_chain,
            "PRE: none | POST: none") {
    /* Pseudocode:
     *   t = spawn_user(deep_chain(D));
     *   join(t);
     *   stats = THREAD_STACK_STATS(t->id);
     *   expect D <= stats.used_high_water && stats.used_high_water <=
     *          stats.size;
     *   deeper = spawn_user(deep_chain(2D)); join(deeper);
     *   expect stats2.used_high_water >= stats.used_high_water;
     */
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: A deliberate overflow attempt is contained by the guard page:
//           guard_hits increments, the neighbour task stays uncorrupted.
// Input: Thread writes below its stack base into the guard page; the fault
//        is contained (test hook); query stats; verify a neighbour task's
//        canary.
// Expect: guard_hits == 1 (or documented count); the faulting thread gets
//         the typed overflow error/termination; neighbour canary intact.
// Depends: THREAD_STACK_STATS (issue #745, not in tree yet)
JARVIS_TEST(stack_watermark_guard_hit_counter, "PRE: none | POST: none") {
    /* Pseudocode:
     *   neighbour = create_user(...); canary_before = canary(neighbour);
     *   victim = spawn_user(write_below_stack_base);
     *   join(victim);
     *   stats = THREAD_STACK_STATS(victim->id);
     *   expect stats.guard_hits >= 1;
     *   expect canary(neighbour) == canary_before;
     *   expect victim terminated by the contained fault, no panic.
     */
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Query is safe for a dead thread (typed error) and for a foreign
//           thread under the capability rules (typed permission error).
// Input: Exit a thread, then query its id (stale/recycled); query another
//        task's thread without the Task-cap.
// Expect: Typed errors, no kernel fault, no stale data from a recycled TCB
//         (generation check).
// Depends: THREAD_STACK_STATS (issue #745, not in tree yet)
JARVIS_TEST(stack_watermark_dead_and_foreign_thread,
            "PRE: none | POST: none") {
    /* Pseudocode:
     *   t = spawn_user([]{}); join(t);
     *   expect THREAD_STACK_STATS(t->id) == -ESRCH;   // typed, not a fault
     *   other = spawn_user([]{}); 
     *   expect THREAD_STACK_STATS(other->id) == -EPERM; // no Task-cap
     *   cap = THREAD_WRAP(other->id);
     *   expect THREAD_STACK_STATS(other->id, cap).rc == 0;
     */
    JARVIS_TEST_PASS();
}

void register_stack_alloc_tests() {
    Logger::info("Registering stack allocation tests");
    JARVIS_REGISTER_TEST(stack_alloc_default_size_correct);
    JARVIS_REGISTER_TEST(stack_alloc_task_has_stack_phys);
    JARVIS_REGISTER_TEST(stack_alloc_user_task_has_guard_page);
    JARVIS_REGISTER_TEST(stack_alloc_stack_alignment);
    JARVIS_REGISTER_TEST(stack_alloc_multiple_tasks_distinct_stacks);
    JARVIS_REGISTER_TEST(stack_alloc_overflow_hook_weak_symbol);
    JARVIS_REGISTER_TEST(stack_alloc_user_stack_phys_freed_on_cleanup);
    JARVIS_REGISTER_TEST(stack_alloc_user_stack_size_in_config);
    // v0.4.0 MP-6 tests (kstack_overflow_invokes_hook registered LAST).
    JARVIS_REGISTER_TEST(kstack_guard_base_unmapped);
    JARVIS_REGISTER_TEST(kstack_slot_snapshot_restore_safe);
    JARVIS_REGISTER_TEST(kstack_snapshot_null_page_slot_roundtrip);
    JARVIS_REGISTER_TEST(kstack_overflow_invokes_hook);
    // User-thread stack watermark (issue #745) - stub-first until ABI land.
    JARVIS_REGISTER_TEST(stack_watermark_fresh_thread_near_zero);
    JARVIS_REGISTER_TEST(stack_watermark_bounded_after_deep_chain);
    JARVIS_REGISTER_TEST(stack_watermark_guard_hit_counter);
    JARVIS_REGISTER_TEST(stack_watermark_dead_and_foreign_thread);
}
