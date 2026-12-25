/*
 * NexIOS RTOS — Capability-Based Access Control (CSpace)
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

/// @file test_cap_mmio.cpp
/// @brief MMIO caps + fine-grained I/O delegation tests (issue #3):
///        MmioCap lifecycle, capability-gated MMIO mapping, TSS I/O bitmap
///        layout, sys_ioport_grant dispatch + validation, per-task bitmap
///        switch/cleanup.  Ring-3 #GP on denied ports is NOT testable from
///        the ring-0 harness — the tests assert bitmap state, TSS descriptor
///        layout and owner bookkeeping instead.

#include <test.hpp>
#include <logger.hpp>
#include <scope_guard.hpp>
#include <kernel/arch/irq_guard.hpp>
#include <kernel/cap/cap.hpp>
#include <kernel/cap/cap_types.hpp>
#include <kernel/cap/mmio.hpp>
#include <kernel/cap/frame.hpp>
#include <kernel/memory/kernel_object.hpp>
#include <kernel/memory/mempool.hpp>
#include <kernel/memory/pmm.hpp>
#include <kernel/memory/vmm.hpp>
#include <kernel/syscall/syscall.hpp>
#include <kernel/arch/hal/gdt.hpp>
#include <kernel/arch/hal/iopb.hpp>
#include <kernel/task/task.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/test/resource_tracker.hpp>
#include "test_sched_helpers.hpp"
#include "task_ptr.hpp"

using namespace kernel;

namespace {

/// @brief Runs @p entry as a real task, waits for termination and drains
///        zombies (test_cap_syscall pattern).
TaskControlBlock *run_cap_task(void (*entry)(), uint64_t prio = 11,
                               uint64_t period = 10) {
    auto *t = TaskControlBlock::create(entry, prio, period);
    if (t == nullptr)
        return nullptr;
    Scheduler::add_task(*t);
    Scheduler::reschedule();
    kernel::test::wait_for_termination_safe(t);
    Scheduler::drain_zombie_list();
    return t;
}

/// @brief True if every byte of @p buf is 0xFF.
///        x86-only: every call site asserts the x86 IOPB bitmap, which has
///        no counterpart off x86 (stub returns nullptr, guarded at each
///        site), so the helper itself is x86-only.
#if defined(CONFIG_ARCH_X86_64)
bool all_deny(const uint8_t *buf, size_t len) {
    for (size_t i = 0; i < len; ++i)
        if (buf[i] != 0xFF)
            return false;
    return true;
}
#endif // CONFIG_ARCH_X86_64

// -- shared result flags for the syscall-dispatch task --
uint64_t g_grant_ret = 0;
uint64_t g_grant_owner_ok = 0;
uint64_t g_grant_port_ok = 0;

/// @brief Installs an IO-type MmioCap [0x3F8, 8) and dispatches
///        SYS_IOPORT_GRANT for the covered range.
void ioport_grant_happy_entry() {
    auto *cur = Scheduler::current_task();
    cur->ensure_cspace();
    cap::CNode *cs = cur->get_cspace();
    auto *mmio = cap::MmioCap::create(0x3F8, 8, arch::PciBarType::IO);
    if (!mmio) {
        g_grant_ret = 99;
        Scheduler::terminate(*cur, 0);
        return;
    }
    int s = cs->install(mmio, cap::CapType::Mmio, cap::CapRights::WRITE);
    if (s < 0) {
        mmio->release();
        g_grant_ret = 98;
        Scheduler::terminate(*cur, 0);
        return;
    }
    uint64_t h = cap::encode_handle(cs->cspace_id, static_cast<uint32_t>(s),
                                    cs->slot_gen(static_cast<uint32_t>(s)));
    g_grant_ret = Syscall::handle(
        static_cast<uint64_t>(SyscallNumber::IOPORT_GRANT), h, 0x3F8, 8, 0,
        nullptr);
    g_grant_owner_ok = (arch::iopb_loaded_owner() == cur) ? 1 : 0;
    g_grant_port_ok =
        (arch::iopb_port_allowed(*cur, 0x3F8) &&
         !arch::iopb_port_allowed(*cur, 0x3F7))
            ? 1
            : 0;
    cs->remove(static_cast<uint32_t>(s));
    mmio->release();
    Scheduler::terminate(*cur, 0);
}

/// @brief Dispatches SYS_IOPORT_GRANT for a failing input; returns the result.
/// @param cap_handle Handle (or 0 when @p install is false).
/// @param start First port to grant.
/// @param count Number of ports.
/// @return The syscall return value.
uint64_t ioport_grant_attempt(uint64_t cap_handle, uint64_t start,
                              uint64_t count) {
    return Syscall::handle(static_cast<uint64_t>(SyscallNumber::IOPORT_GRANT),
                           cap_handle, start, count, 0, nullptr);
}

} // namespace

// Runmode: kernel
// Testidea: The x86_64 TSS I/O permission bitmap layout is default-deny:
//           iopb offset == sizeof(TSS), descriptor limit ==
//           sizeof(TSSBlock)-1, terminator == 0xFF and the loaded bitmap is
//           all-1s.  x86_64 only — the TSS/IOPB mechanism does not exist on
//           other architectures.
// Input: none (boot-time GDT::init state)
// Expect: layout invariants hold
// Depends: kernel::arch::GDT
#if defined(CONFIG_ARCH_X86_64)
JARVIS_TEST(tss_iopb_layout_valid, "PRE: none | POST: none") {
    uint16_t off = arch::GDT::tss_iopb_offset();
    uint16_t limit = arch::GDT::tss_descriptor_limit();
    JARVIS_ASSERT_EQ(static_cast<uint16_t>(sizeof(arch::TSS)), off);
    JARVIS_ASSERT_EQ(static_cast<uint16_t>(sizeof(arch::TSSBlock) - 1), limit);
    JARVIS_ASSERT_EQ(0xFFU, static_cast<unsigned>(arch::GDT::iopb_terminator()));
    JARVIS_ASSERT(all_deny(arch::GDT::iopb_bitmap(), 8192));
    JARVIS_TEST_PASS();
}
#endif

// Runmode: kernel
// Testidea: An MEMORY_32 MmioCap wraps a BAR range with correct fields and
//           zero ResourceTracker delta after release.
// Input: create(0x1000000, 0x1000, MEMORY_32)
// Expect: fields match; cap_objects returns to baseline after release
// Depends: kernel::cap::MmioCap
JARVIS_TEST(mmio_cap_create_memory_bar_fields, "PRE: none | POST: none") {
    auto &rt = kernel::test::ResourceTracker::instance();
    kernel::test::ResourceCounters before{};
    rt.capture(before);

    auto *mmio = cap::MmioCap::create(0x1000000, 0x1000,
                                      arch::PciBarType::MEMORY_32);
    JARVIS_ASSERT(mmio != nullptr);
    JARVIS_ASSERT_EQ(0x1000000ULL, mmio->phys);
    JARVIS_ASSERT_EQ(0x1000ULL, mmio->size);
    JARVIS_ASSERT(mmio->bar_type == arch::PciBarType::MEMORY_32);
    JARVIS_ASSERT(mmio->is_pool_backed());

    mmio->release(); // creator ref -> dispose

    kernel::test::ResourceCounters after{};
    rt.capture(after);
    JARVIS_ASSERT_EQ(before.cap_objects, after.cap_objects);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: MmioCap range validation fails closed: IO range must fit the
//           64 KiB port space; MEMORY ranges must be page-aligned; size 0
//           rejected.
// Input: valid IO cap; size-0; IO overflow; unaligned MEMORY base
// Expect: only the valid one succeeds
// Depends: kernel::cap::MmioCap
JARVIS_TEST(mmio_cap_create_io_bar_bounds, "PRE: none | POST: none") {
    auto *io = cap::MmioCap::create(0x3F8, 8, arch::PciBarType::IO);
    JARVIS_ASSERT(io != nullptr);
    io->release();

    JARVIS_ASSERT(cap::MmioCap::create(0x1000, 0, arch::PciBarType::IO) ==
                  nullptr);
    // phys+size overflow the port space.
    JARVIS_ASSERT(cap::MmioCap::create(0xFFF8, 0x100, arch::PciBarType::IO) ==
                  nullptr);
    // Memory BAR base must be page-aligned.
    JARVIS_ASSERT(cap::MmioCap::create(0x1234, 0x1000,
                                       arch::PciBarType::MEMORY_32) == nullptr);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: An installed MmioCap is found by lookup with the right type and
//           rights, rejected with wrong type / missing rights / stale gen,
//           and revoked caps refuse acquire.
// Input: install Mmio cap (WRITE); lookup variants; revoke
// Expect: lookup honors type/rights/gen; revoke invalidates
// Depends: kernel::cap, kernel::TaskControlBlock
JARVIS_TEST(mmio_cap_install_lookup_revoke, "PRE: none | POST: none") {
    // The harness root CNode is a persistent per-task object; create it before
    // the baseline capture so it is not counted as a test leak.
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    cur->ensure_cspace();

    auto &rt = kernel::test::ResourceTracker::instance();
    kernel::test::ResourceCounters before{};
    rt.capture(before);

    cap::CNode *cs = cur->get_cspace();

    auto *mmio = cap::MmioCap::create(0x1000000, 0x1000,
                                      arch::PciBarType::MEMORY_32);
    JARVIS_ASSERT(mmio != nullptr);
    int s = cs->install(mmio, cap::CapType::Mmio, cap::CapRights::WRITE);
    JARVIS_ASSERT(s >= 0);
    uint64_t h = cap::encode_handle(cs->cspace_id, static_cast<uint32_t>(s),
                                    cs->slot_gen(static_cast<uint32_t>(s)));

    // Correct type + WRITE -> pinned target.
    KernelObject *obj =
        cap::lookup(cs, h, cap::CapType::Mmio, cap::CapRights::WRITE);
    JARVIS_ASSERT(obj != nullptr);
    JARVIS_ASSERT(obj == static_cast<KernelObject *>(mmio));
    obj->release();

    // Wrong type.
    JARVIS_ASSERT(cap::lookup(cs, h, cap::CapType::Frame,
                              cap::CapRights::WRITE) == nullptr);
    // Missing rights.
    JARVIS_ASSERT(cap::lookup(cs, h, cap::CapType::Mmio,
                              cap::CapRights::GRANT) == nullptr);
    // Stale generation.
    uint64_t stale =
        cap::encode_handle(cs->cspace_id, static_cast<uint32_t>(s),
                           cs->slot_gen(static_cast<uint32_t>(s)) + 1);
    JARVIS_ASSERT(cap::lookup(cs, stale, cap::CapType::Mmio,
                              cap::CapRights::WRITE) == nullptr);

    // Revoke invalidates.
    JARVIS_ASSERT(cap::revoke(cs, h));
    JARVIS_ASSERT(cap::lookup(cs, h, cap::CapType::Mmio,
                              cap::CapRights::WRITE) == nullptr);
    JARVIS_ASSERT(mmio->revoked());

    cs->remove(static_cast<uint32_t>(s));
    mmio->release(); // dispose

    kernel::test::ResourceCounters after{};
    rt.capture(after);
    JARVIS_ASSERT_EQ(before.cap_objects, after.cap_objects);
    JARVIS_ASSERT_EQ(before.cap_slots, after.cap_slots);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: A memory-BAR MmioCap maps into a scratch PML4 page-by-page and
//           unmaps cleanly; revoked and IO-type caps refuse mapping.
// Input: one PMM page wrapped in an MmioCap; clone a PML4; map/unmap
// Expect: virt_to_phys resolves; unmap clears; revoked/IO refusals
// Depends: kernel::cap::MmioCap, kernel::memory::VMM
JARVIS_TEST(mmio_map_memory_bar_roundtrip, "PRE: none | POST: none") {
    auto &rt = kernel::test::ResourceTracker::instance();
    kernel::test::ResourceCounters before{};
    rt.capture(before);

    uint64_t phys = PMM::alloc_page();
    JARVIS_ASSERT(phys != 0);
    auto *mmio = cap::MmioCap::create(phys, arch::PAGE_SIZE,
                                      arch::PciBarType::MEMORY_32);
    JARVIS_ASSERT(mmio != nullptr);

    uint64_t pml4 = VMM::clone_kernel_pml4();
    JARVIS_ASSERT(pml4 != 0);
    constexpr uint64_t VA = 0x400000ULL;

    JARVIS_ASSERT(VMM::map_mmio_from_cap(mmio, VA, false, pml4));
    JARVIS_ASSERT_EQ(phys, VMM::virt_to_phys_in_pml4(VA, pml4));
    VMM::unmap_mmio_from_cap(mmio, VA, pml4);
    JARVIS_ASSERT_EQ(0ULL, VMM::virt_to_phys_in_pml4(VA, pml4));

    // IO-type cap refuses MMIO mapping.
    auto *io = cap::MmioCap::create(0x3F8, 8, arch::PciBarType::IO);
    JARVIS_ASSERT(io != nullptr);
    JARVIS_ASSERT(!VMM::map_mmio_from_cap(io, VA, false, pml4));

    // Revoked cap refuses mapping.
    mmio->revoke();
    JARVIS_ASSERT(!VMM::map_mmio_from_cap(mmio, VA, false, pml4));

    VMM::free_user_pages(pml4);
    PMM::free_page(pml4);
    io->release();
    mmio->release();
    PMM::free_page(phys);

    kernel::test::ResourceCounters after{};
    rt.capture(after);
    JARVIS_ASSERT_EQ(before.cap_objects, after.cap_objects);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: SYS_IOPORT_GRANT over a covered IO-MmioCap range succeeds, makes
//           the task the loaded TSS bitmap owner and clears exactly the
//           granted port bits.
// Input: real task, IO cap [0x3F8,8), dispatch IOPORT_GRANT(0x3F8,8)
// Expect: ret 0; owner == task; port 0x3F8 allowed, 0x3F7 denied
// Depends: kernel::Syscall, kernel::arch::iopb
JARVIS_TEST(ioport_grant_dispatch_happy, "PRE: none | POST: none") {
    g_grant_ret = 0;
    g_grant_owner_ok = 0;
    g_grant_port_ok = 0;

    // User-mode fixture task so the loaded-owner path (iopb_switch_to) applies.
    auto *t = TaskControlBlock::create(ioport_grant_happy_entry, 11, 10);
    JARVIS_ASSERT(t != nullptr);
    t->is_user_ = true;
    Scheduler::add_task(*t);
    Scheduler::reschedule();
    kernel::test::wait_for_termination_safe(t);
    Scheduler::drain_zombie_list();
    JARVIS_ASSERT_EQ(0ULL, g_grant_ret);
    JARVIS_ASSERT_EQ(1ULL, g_grant_owner_ok);
    JARVIS_ASSERT_EQ(1ULL, g_grant_port_ok);

    // Task cleanup() released the slot: owner null, TSS default-deny again.
    JARVIS_ASSERT(arch::iopb_loaded_owner() == nullptr);
#if defined(CONFIG_ARCH_X86_64)
    // No IOPB bitmap off x86 (stub returns nullptr by design); without this
    // guard the analyzer flags the null deref (and non-x86 would crash).
    JARVIS_ASSERT(all_deny(arch::GDT::iopb_bitmap(), 8192));
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: SYS_IOPORT_GRANT rejects wrong type, missing WRITE right, ranges
//           outside the cap, count==0, port-space overflow and stale-gen
//           handles — all fail closed with no slot claimed.
// Input: real task installing an IO cap + a WRITE-only-capped variant
// Expect: every attempt returns -1; iopb_slot_ stays NONE
// Depends: kernel::Syscall, kernel::cap
JARVIS_TEST(ioport_grant_validation_matrix, "PRE: none | POST: none") {
    auto *t = run_cap_task([]() {
        auto *cur = Scheduler::current_task();
        cur->ensure_cspace();
        cap::CNode *cs = cur->get_cspace();

        auto *mmio = cap::MmioCap::create(0x3F8, 8, arch::PciBarType::IO);
        auto *ro =
            cap::MmioCap::create(0x3F8, 8, arch::PciBarType::IO);
        if (!mmio || !ro) {
            if (mmio)
                mmio->release();
            if (ro)
                ro->release();
            Scheduler::terminate(*cur, 0);
            return;
        }
        int s1 = cs->install(mmio, cap::CapType::Mmio, cap::CapRights::WRITE);
        int s2 = cs->install(ro, cap::CapType::Mmio, cap::CapRights::READ);
        if (s1 < 0 || s2 < 0) {
            mmio->release();
            ro->release();
            Scheduler::terminate(*cur, 0);
            return;
        }
        uint64_t h = cap::encode_handle(cs->cspace_id, static_cast<uint32_t>(s1),
                                        cs->slot_gen(static_cast<uint32_t>(s1)));
        uint64_t hro = cap::encode_handle(cs->cspace_id, static_cast<uint32_t>(s2),
                                          cs->slot_gen(static_cast<uint32_t>(s2)));

        // Missing WRITE right.
        uint64_t r1 = ioport_grant_attempt(hro, 0x3F8, 8);
        // Range entirely below the cap.
        uint64_t r2 = ioport_grant_attempt(h, 0x300, 4);
        // Range extends past the cap.
        uint64_t r3 = ioport_grant_attempt(h, 0x3F8, 16);
        // count == 0.
        uint64_t r4 = ioport_grant_attempt(h, 0x3F8, 0);
        // Port-space overflow.
        uint64_t r5 = ioport_grant_attempt(h, 0x3F8, 65536);
        // Stale generation.
        uint64_t stale =
            cap::encode_handle(cs->cspace_id, static_cast<uint32_t>(s1),
                               cs->slot_gen(static_cast<uint32_t>(s1)) + 1);
        uint64_t r6 = ioport_grant_attempt(stale, 0x3F8, 8);

        uint64_t bad = static_cast<uint64_t>(-1);
        JARVIS_ASSERT_EQ(bad, r1);
        JARVIS_ASSERT_EQ(bad, r2);
        JARVIS_ASSERT_EQ(bad, r3);
        JARVIS_ASSERT_EQ(bad, r4);
        JARVIS_ASSERT_EQ(bad, r5);
        JARVIS_ASSERT_EQ(bad, r6);
        JARVIS_ASSERT(cur->iopb_slot_ == TaskControlBlock::IOPB_SLOT_NONE);
        JARVIS_ASSERT(!arch::iopb_port_allowed(*cur, 0x3F8));

        cs->remove(static_cast<uint32_t>(s1));
        cs->remove(static_cast<uint32_t>(s2));
        mmio->release();
        ro->release();
        Scheduler::terminate(*cur, 0);
    });
    JARVIS_ASSERT(t != nullptr);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: iopb_switch_to applies the owning task's bitmap on switch-in,
//           re-masks to default-deny on a non-granted user task, restores on
//           switch-back and is a no-op for the already-loaded owner.
// Input: two fixture tasks (is_user_=true, never dispatched)
// Expect: owner/bitmap transitions as described
// Depends: kernel::arch::iopb
JARVIS_TEST(ioport_switch_applies_and_restores, "PRE: none | POST: none") {
    TaskPtr a = create_test_task();
    TaskPtr b = create_test_task();
    JARVIS_ASSERT(a.get() != nullptr);
    JARVIS_ASSERT(b.get() != nullptr);
    a->is_user_ = true;
    b->is_user_ = true;

    JARVIS_ASSERT(arch::iopb_claim(*a));
    JARVIS_ASSERT(arch::iopb_grant_range(*a, 0x60, 4));

    arch::iopb_switch_to(*a);
    JARVIS_ASSERT(arch::iopb_loaded_owner() == a.get());
    JARVIS_ASSERT(arch::iopb_port_allowed(*a, 0x60));
    JARVIS_ASSERT(!arch::iopb_port_allowed(*a, 0x5F));

    // Non-granted user task: default-deny, owner cleared.
    arch::iopb_switch_to(*b);
    JARVIS_ASSERT(arch::iopb_loaded_owner() == nullptr);
#if defined(CONFIG_ARCH_X86_64)
    // No IOPB bitmap off x86 (stub returns nullptr by design).
    JARVIS_ASSERT(all_deny(arch::GDT::iopb_bitmap(), 8192));
#endif
    JARVIS_ASSERT(!arch::iopb_port_allowed(*b, 0x60));

    // Switch back restores A's grants.
    arch::iopb_switch_to(*a);
    JARVIS_ASSERT(arch::iopb_loaded_owner() == a.get());
    JARVIS_ASSERT(arch::iopb_port_allowed(*a, 0x60));

    // Repeated switch to the same owner is a no-op (owner unchanged).
    arch::iopb_switch_to(*a);
    JARVIS_ASSERT(arch::iopb_loaded_owner() == a.get());

    arch::iopb_release(*a); // A held the loaded slot
    arch::iopb_release(*b); // no-op
    JARVIS_ASSERT(arch::iopb_loaded_owner() == nullptr);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Task cleanup releases its IOPB slot and re-masks the TSS even
//           when the task is the loaded owner (no dangling permissive state).
// Input: fixture task claims + becomes loaded owner, then is destroyed
// Expect: owner null + all-1s after TaskPtr teardown
// Depends: kernel::arch::iopb, TaskControlBlock::cleanup
JARVIS_TEST(ioport_task_cleanup_releases_slot_and_remasks, "PRE: none | POST: none") {
    {
        TaskPtr c = create_test_task();
        JARVIS_ASSERT(c.get() != nullptr);
        c->is_user_ = true;
        JARVIS_ASSERT(arch::iopb_claim(*c));
        arch::iopb_switch_to(*c);
        JARVIS_ASSERT(arch::iopb_loaded_owner() == c.get());
        // TaskPtr dtor: remove_task + cleanup -> iopb_release.
    }
    JARVIS_ASSERT(arch::iopb_loaded_owner() == nullptr);
#if defined(CONFIG_ARCH_X86_64)
    // No IOPB bitmap off x86 (stub returns nullptr by design).
    JARVIS_ASSERT(all_deny(arch::GDT::iopb_bitmap(), 8192));
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: The IOPB pool is bounded by CONFIG_IOPB_MAX_TASKS; exhausting it
//           fails closed (claim returns false) and releasing restores.
// Input: claim every pool slot, then one more
// Expect: the overflow claim fails; after teardown the pool is free
// Depends: kernel::arch::iopb, CONFIG_IOPB_MAX_TASKS
// #763: serial/kbd PDs claim IOPB slots before the suite in ON builds.
#if !(CONFIG_DRIVER_PD_SERIAL || CONFIG_DRIVER_PD_KBD)
JARVIS_TEST(ioport_pool_exhaustion_fails_closed, "PRE: none | POST: none") {
    enum { MAX = CONFIG_IOPB_MAX_TASKS };
    TaskPtr tasks[MAX];
    for (int i = 0; i < MAX; ++i) {
        tasks[i] = create_test_task();
        JARVIS_ASSERT(tasks[i].get() != nullptr);
        tasks[i]->is_user_ = true;
        JARVIS_ASSERT(arch::iopb_claim(*tasks[i]));
    }
    TaskPtr extra = create_test_task();
    JARVIS_ASSERT(extra.get() != nullptr);
    JARVIS_ASSERT(!arch::iopb_claim(*extra)); // pool exhausted

    // Teardown releases every slot (TaskPtr dtor -> cleanup -> iopb_release).
    extra.reset();
    for (int i = 0; i < MAX; ++i)
        tasks[i].reset();
    JARVIS_ASSERT(arch::iopb_loaded_owner() == nullptr);
    JARVIS_TEST_PASS();
}
#endif // !CONFIG_DRIVER_PD_SERIAL && !CONFIG_DRIVER_PD_KBD

// Runmode: kernel
// Testidea: map_mmio_from_cap_err success path returns OK and resolves
// Input: 1-page memory BAR, scratch PML4
// Expect: VMM_ERR_OK; virt_to_phys resolves; unmap clears
// Depends: kernel::cap::MmioCap, kernel::memory::VMM
JARVIS_TEST(mmio_map_err_success_roundtrip, "PRE: none | POST: none") {
    uint64_t phys = PMM::alloc_page();
    JARVIS_ASSERT(phys != 0);
    auto *mmio = cap::MmioCap::create(phys, arch::PAGE_SIZE,
                                      arch::PciBarType::MEMORY_32);
    JARVIS_ASSERT(mmio != nullptr);

    uint64_t pml4 = VMM::clone_kernel_pml4();
    JARVIS_ASSERT(pml4 != 0);
    constexpr uint64_t VA = 0x500000ULL;

    JARVIS_ASSERT(VMM::map_mmio_from_cap_err(mmio, VA, false, pml4) ==
                  errors::VMM_ERR_OK);
    JARVIS_ASSERT_EQ(phys, VMM::virt_to_phys_in_pml4(VA, pml4));
    VMM::unmap_mmio_from_cap(mmio, VA, pml4);
    JARVIS_ASSERT_EQ(0ULL, VMM::virt_to_phys_in_pml4(VA, pml4));

    VMM::free_user_pages(pml4);
    PMM::free_page(pml4);
    mmio->release();
    PMM::free_page(phys);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: map_frame_from_cap_err maps every frame of a FrameCap
// Input: 2 contiguous user pages wrapped in a FrameCap, scratch PML4
// Expect: VMM_ERR_OK; both pages resolve; per-page unmap clears
// Depends: kernel::cap::FrameCap, kernel::memory::VMM
JARVIS_TEST(frame_map_err_success_roundtrip, "PRE: none | POST: none") {
    uint64_t phys = PMM::alloc_user_contiguous(2);
    JARVIS_ASSERT(phys != 0);
    auto *fc = cap::FrameCap::create(phys, 2, true);
    JARVIS_ASSERT(fc != nullptr);

    uint64_t pml4 = VMM::clone_kernel_pml4();
    JARVIS_ASSERT(pml4 != 0);
    constexpr uint64_t VA = 0x500000ULL;

    JARVIS_ASSERT(VMM::map_frame_from_cap_err(fc, VA, true, pml4) ==
                  errors::VMM_ERR_OK);
    JARVIS_ASSERT_EQ(phys, VMM::virt_to_phys_in_pml4(VA, pml4));
    JARVIS_ASSERT_EQ(phys + arch::PAGE_SIZE,
                     VMM::virt_to_phys_in_pml4(VA + arch::PAGE_SIZE, pml4));
    VMM::unmap_frame_from_cap(VA, pml4);
    VMM::unmap_frame_from_cap(VA + arch::PAGE_SIZE, pml4);
    JARVIS_ASSERT_EQ(0ULL, VMM::virt_to_phys_in_pml4(VA, pml4));

    VMM::free_user_pages(pml4);
    PMM::free_page(pml4);
    fc->release(); // dispose returns the wrapped frames to the PMM
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: cap-map err validation matrix — every refusal carries its code
// Input: null/revoked/zero/misaligned/wrap-around/IO-bar caps
// Expect: INVALID_ADDR, REVOKED, EMPTY_RANGE as documented; no mappings
// Depends: kernel::cap::FrameCap, kernel::cap::MmioCap, kernel::memory::VMM
JARVIS_TEST(cap_map_err_validation_matrix, "PRE: none | POST: none") {
    uint64_t pml4 = VMM::clone_kernel_pml4();
    JARVIS_ASSERT(pml4 != 0);
    constexpr uint64_t VA = 0x500000ULL;

    JARVIS_ASSERT(VMM::map_frame_from_cap_err(nullptr, VA, false, pml4) ==
                  errors::VMM_ERR_INVALID_ADDR);
    JARVIS_ASSERT(VMM::map_mmio_from_cap_err(nullptr, VA, false, pml4) ==
                  errors::VMM_ERR_INVALID_ADDR);

    uint64_t phys = PMM::alloc_page();
    JARVIS_ASSERT(phys != 0);
    auto *mmio = cap::MmioCap::create(phys, arch::PAGE_SIZE,
                                      arch::PciBarType::MEMORY_32);
    JARVIS_ASSERT(mmio != nullptr);
    mmio->size = 0; // zero range (public field; dispose frees no memory)
    JARVIS_ASSERT(VMM::map_mmio_from_cap_err(mmio, VA, false, pml4) ==
                  errors::VMM_ERR_EMPTY_RANGE);
    mmio->size = arch::PAGE_SIZE;
    const uint64_t saved_size = mmio->size;
    mmio->size = UINT64_MAX; // roundup would wrap, restored below
    JARVIS_ASSERT(VMM::map_mmio_from_cap_err(mmio, VA, false, pml4) ==
                  errors::VMM_ERR_INVALID_ADDR);
    mmio->size = saved_size;
    mmio->revoke();
    JARVIS_ASSERT(VMM::map_mmio_from_cap_err(mmio, VA, false, pml4) ==
                  errors::VMM_ERR_REVOKED);

    auto *io = cap::MmioCap::create(0x3F8, 8, arch::PciBarType::IO);
    JARVIS_ASSERT(io != nullptr);
    JARVIS_ASSERT(VMM::map_mmio_from_cap_err(io, VA, false, pml4) ==
                  errors::VMM_ERR_INVALID_ADDR);

    uint64_t uphys = PMM::alloc_user_contiguous(1);
    JARVIS_ASSERT(uphys != 0);
    auto *fc = cap::FrameCap::create(uphys, 1, true);
    JARVIS_ASSERT(fc != nullptr);
    JARVIS_ASSERT(VMM::map_frame_from_cap_err(fc, VA + 1, true, pml4) ==
                  errors::VMM_ERR_INVALID_ADDR);
    const size_t saved_count = fc->count;
    fc->count = static_cast<size_t>(-1); // wrap-around range, restored below
    JARVIS_ASSERT(VMM::map_frame_from_cap_err(fc, VA, true, pml4) ==
                  errors::VMM_ERR_INVALID_ADDR);
    fc->count = saved_count;
    fc->count = 0; // zero frame
    JARVIS_ASSERT(VMM::map_frame_from_cap_err(fc, VA, true, pml4) ==
                  errors::VMM_ERR_EMPTY_RANGE);
    fc->count = saved_count;
    const uint64_t saved_phys = fc->phys;
    fc->phys = UINT64_MAX - arch::PAGE_SIZE / 2; // phys wrap, restored below
    JARVIS_ASSERT(VMM::map_frame_from_cap_err(fc, VA, true, pml4) ==
                  errors::VMM_ERR_INVALID_ADDR);
    fc->phys = saved_phys;

    VMM::free_user_pages(pml4);
    PMM::free_page(pml4);
    io->release();
    mmio->release();
    fc->release();
    PMM::free_page(phys);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: mid-range OOM rolls back the mapped prefix (all-or-nothing)
// Input: 513-page MMIO range crossing a PT boundary; both PMM pools
//        drained exactly (table pool via pool_used/total into a small
//        static stash, general pool via an intrusive HHDM chain with O(1)
//        storage), KEEP tables freed back
// Expect: VMM_ERR_PAGE_ALLOC; all 513 pages unmapped; no PMM/table leak
// Depends: kernel::cap::MmioCap, kernel::memory::VMM, kernel::memory::PMM
JARVIS_TEST(mmio_map_err_rollback_oom, "PRE: none | POST: none") {
    // Deterministic OOM: null the OOM-killer for the drain+probe window
    // (test_resource_exhaustion doctrine) — otherwise the handler kills
    // user tasks mid-drain and the reaper frees pages under the probe.
    PMM::OOMHandler saved_oom = PMM::get_oom_handler();
    PMM::set_oom_handler(nullptr);
    auto oom_restore = ScopeGuard([&]() { PMM::set_oom_handler(saved_oom); });
    // Unified refusal-loop drain (same doctrine as
    // map_page_err_oom_writes_nothing): alloc_page_table serves the table
    // pool first, then falls back across the whole window, so ONE loop
    // dries every pool bitmap-wide.  Settle rounds absorb SMP racers.
    // IRQs off shrinks the racer window to the AP tick.
    arch::IrqGuard drain_guard;
    // Rebuild free lists from the bitmap FIRST (B0: pre-existing pool-list
    // cycles spin an unbounded drain forever; with the fix this yields a
    // bitmap-fresh list and the drain below terminates).
    PMM::rebuild_free_list();
    uint64_t chain_head = 0;
    for (int settle = 0; settle < 3; ++settle) {
        size_t took = 0;
        uint64_t take_page = 0;
        // Hang guard: the window holds < 32768 pages; more takes means a
        // cycling free list (fail loud, never stall the harness).
        size_t take_cap = 0;
        while ((take_page = PMM::alloc_page_table()) != 0) {
            JARVIS_ASSERT_FMT(take_cap < 100000,
                              "drain takes exceed window (cycling list?)");
            ++take_cap;
            // NOLINTNEXTLINE(performance-no-int-to-ptr)
            auto *link = reinterpret_cast<uint64_t *>(arch::HHDM_OFFSET +
                                                      take_page);
            *link = chain_head;
            chain_head = take_page;
            ++took;
        }
        if (took == 0) {
            break;
        }
    }
#if defined(CONFIG_ARCH_RISCV64)
    constexpr size_t KEEP_TABLES = 3; // clone PML4 + L1 + first L2 (L2b fails)
#else
    constexpr size_t KEEP_TABLES = 4; // clone PML4 + PDPT + PD + first PT
                                      // (second PT fails → 512-page prefix
                                      // mapped then rolled back)
#endif
    for (size_t keep = 0; keep < KEEP_TABLES; ++keep) {
        JARVIS_ASSERT(chain_head != 0);
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        auto *link = reinterpret_cast<uint64_t *>(arch::HHDM_OFFSET +
                                                  chain_head);
        const uint64_t next_head = *link;
        PMM::free_page(chain_head);
        chain_head = next_head;
    }

    constexpr uint64_t VA = 0x400000ULL; // 2 MiB-aligned: 512 pages fill one
                                        // PT, page 512 needs the next PT
    constexpr size_t NPAGES = 513;
    auto *mmio = cap::MmioCap::create(0x1000000, NPAGES * arch::PAGE_SIZE,
                                      arch::PciBarType::MEMORY_32);
    JARVIS_ASSERT(mmio != nullptr);
    uint64_t pml4 = VMM::clone_kernel_pml4();
    JARVIS_ASSERT(pml4 != 0);

    JARVIS_ASSERT(VMM::map_mmio_from_cap_err(mmio, VA, false, pml4) ==
                  errors::VMM_ERR_PAGE_ALLOC);
    for (size_t page_idx = 0; page_idx < NPAGES; ++page_idx) {
        JARVIS_ASSERT_EQ(0ULL, VMM::virt_to_phys_in_pml4(
                                   VA + page_idx * arch::PAGE_SIZE, pml4));
    }

    VMM::free_user_pages(pml4);
    PMM::free_page(pml4);
    mmio->release();
    while (chain_head != 0) {
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        auto *link = reinterpret_cast<uint64_t *>(arch::HHDM_OFFSET +
                                                  chain_head);
        const uint64_t next_head = *link;
        PMM::free_page(chain_head);
        chain_head = next_head;
    }
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: unmap_* clears the leaf (not-present), not map-with-zero
// Input: 1 frame page + 1 MMIO page mapped, then unmapped via the cap
//         unmap primitives
// Expect: post-unmap virt(VA)==0 AND virt(VA+0x123)==0 — a present-to-zero
//         leaf (the pre-#325-C encoding) would resolve the offset to 0x123
// Depends: kernel::memory::VMM unmap convention (issue #325-C)
JARVIS_TEST(cap_unmap_clears_present_bit, "PRE: none | POST: none") {
    constexpr uint64_t VA = 0x500000ULL;
    constexpr uint64_t OFF = 0x123ULL;

    uint64_t fphys = PMM::alloc_user_contiguous(1);
    JARVIS_ASSERT(fphys != 0);
    auto *fc = cap::FrameCap::create(fphys, 1, true);
    JARVIS_ASSERT(fc != nullptr);
    uint64_t phys = PMM::alloc_page();
    JARVIS_ASSERT(phys != 0);
    auto *mmio = cap::MmioCap::create(phys, arch::PAGE_SIZE,
                                      arch::PciBarType::MEMORY_32);
    JARVIS_ASSERT(mmio != nullptr);
    uint64_t pml4 = VMM::clone_kernel_pml4();
    JARVIS_ASSERT(pml4 != 0);

    JARVIS_ASSERT(VMM::map_frame_from_cap_err(fc, VA, true, pml4) ==
                  errors::VMM_ERR_OK);
    JARVIS_ASSERT_EQ(fphys + OFF,
                     VMM::virt_to_phys_in_pml4(VA + OFF, pml4));
    VMM::unmap_frame_from_cap(VA, pml4);
    JARVIS_ASSERT_EQ(0ULL, VMM::virt_to_phys_in_pml4(VA, pml4));
    JARVIS_ASSERT_EQ(0ULL, VMM::virt_to_phys_in_pml4(VA + OFF, pml4));

    JARVIS_ASSERT(VMM::map_mmio_from_cap_err(mmio, VA, false, pml4) ==
                  errors::VMM_ERR_OK);
    JARVIS_ASSERT_EQ(phys + OFF,
                     VMM::virt_to_phys_in_pml4(VA + OFF, pml4));
    VMM::unmap_mmio_from_cap(mmio, VA, pml4);
    JARVIS_ASSERT_EQ(0ULL, VMM::virt_to_phys_in_pml4(VA, pml4));
    JARVIS_ASSERT_EQ(0ULL, VMM::virt_to_phys_in_pml4(VA + OFF, pml4));

    VMM::free_user_pages(pml4);
    PMM::free_page(pml4);
    fc->release();
    mmio->release();
    PMM::free_page(phys);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: NX policy pinning — cap-mapped memory is non-executable by
//           default; explicit executable round-trips through the leaf bit
// Input: frame + MMIO maps (default), explicit true/false via _err,
//         unmapped VA probe
// Expect: defaults + explicit-false read non-executable on all arches
//         (x86 NX63 / aarch64 UXN / riscv64 ~X); explicit-true reads
//         executable; unmapped reads false
// Depends: kernel::memory::VMM NX policy (issue #325-D)
JARVIS_TEST(cap_map_nx_policy_pinning, "PRE: none | POST: none") {
    constexpr uint64_t VA = 0x500000ULL;
    uint64_t fphys = PMM::alloc_user_contiguous(1);
    JARVIS_ASSERT(fphys != 0);
    auto *fc = cap::FrameCap::create(fphys, 1, true);
    JARVIS_ASSERT(fc != nullptr);
    uint64_t phys = PMM::alloc_page();
    JARVIS_ASSERT(phys != 0);
    auto *mmio = cap::MmioCap::create(phys, arch::PAGE_SIZE,
                                      arch::PciBarType::MEMORY_32);
    JARVIS_ASSERT(mmio != nullptr);
    uint64_t pml4 = VMM::clone_kernel_pml4();
    JARVIS_ASSERT(pml4 != 0);

    JARVIS_ASSERT(VMM::map_frame_from_cap_err(fc, VA, true, pml4) ==
                  errors::VMM_ERR_OK);
    JARVIS_ASSERT(!VMM::pte_is_executable_in_pml4(VA, pml4));
    VMM::unmap_frame_from_cap(VA, pml4);

    JARVIS_ASSERT(VMM::map_mmio_from_cap_err(mmio, VA, false, pml4) ==
                  errors::VMM_ERR_OK);
    JARVIS_ASSERT(!VMM::pte_is_executable_in_pml4(VA, pml4));
    VMM::unmap_mmio_from_cap(mmio, VA, pml4);

    JARVIS_ASSERT(VMM::map_frame_from_cap_err(fc, VA, true, pml4, true) ==
                  errors::VMM_ERR_OK);
    JARVIS_ASSERT(VMM::pte_is_executable_in_pml4(VA, pml4));
    VMM::unmap_frame_from_cap(VA, pml4);

    JARVIS_ASSERT(VMM::map_mmio_from_cap_err(mmio, VA, false, pml4, false) ==
                  errors::VMM_ERR_OK);
    JARVIS_ASSERT(!VMM::pte_is_executable_in_pml4(VA, pml4));
    VMM::unmap_mmio_from_cap(mmio, VA, pml4);

    JARVIS_ASSERT(!VMM::pte_is_executable_in_pml4(VA, pml4));

    VMM::free_user_pages(pml4);
    PMM::free_page(pml4);
    fc->release();
    mmio->release();
    PMM::free_page(phys);
    JARVIS_TEST_PASS();
}

#if defined(CONFIG_ARCH_X86_64)
// Runmode: kernel
// Testidea: Revoking an IO MmioCap retroactively re-masks the granted port
//           bits in the live task's bitmap (issue #8 revocation closure —
//           the #3 gap).  After revoke the port is denied again and the TSS
//           owner's bitmap reflects the denied state.
// Input: task grants [0x3F8,8); harness revokes the cap mid-lifetime
// Expect: port 0x3F8 denied after revoke; ledger empty; grant_count 0
// Depends: kernel::arch::iopb, kernel::cap::MmioCap
JARVIS_TEST(ioport_revoke_clears_live_bits, "PRE: none | POST: none") {
    static uint64_t g_handle = 0;
    static TaskControlBlock *g_waiter = nullptr;
    g_handle = 0;
    g_waiter = nullptr;

    auto *t = TaskControlBlock::create(
        []() {
            auto *cur = Scheduler::current_task();
            cur->ensure_cspace();
            cap::CNode *cs = cur->get_cspace();
            auto *mmio = cap::MmioCap::create(0x3F8, 8, arch::PciBarType::IO);
            if (!mmio) {
                Scheduler::terminate(*cur, 0);
                return;
            }
            int s = cs->install(mmio, cap::CapType::Mmio,
                                cap::CapRights::WRITE);
            if (s < 0) {
                mmio->release();
                Scheduler::terminate(*cur, 0);
                return;
            }
            // Slot holds a reference; drop the creator's (install_frame
            // convention, issue #360) so worker death disposes the cap.
            mmio->release();
            uint64_t h = cap::encode_handle(
                cs->cspace_id, static_cast<uint32_t>(s),
                cs->slot_gen(static_cast<uint32_t>(s)));
            uint64_t r = Syscall::handle(
                static_cast<uint64_t>(SyscallNumber::IOPORT_GRANT), h, 0x3F8,
                8, 0, nullptr);
            if (r != 0) {
                // Creator ref already dropped above; remove() disposes.
                cs->remove(static_cast<uint32_t>(s));
                Scheduler::terminate(*cur, 0);
                return;
            }
            // Signal the harness ONLY after the grant is installed (no
            // cross-task race on the bitmap state).
            g_handle = h;
            g_waiter = cur;
            // Wait for the harness to revoke the cap, then terminate (the
            // harness asserts the bitmap state).
            while (g_handle != 0)
                arch::pause();
            Scheduler::terminate(*cur, 0);
        },
        11, 10);
    JARVIS_ASSERT(t != nullptr);
    t->is_user_ = true;
    Scheduler::add_task(*t);
    Scheduler::reschedule();

    // Wait until the grant is installed and the bitmap shows it.
    while (g_waiter == nullptr || g_handle == 0)
        arch::pause();
    JARVIS_ASSERT(arch::iopb_port_allowed(*t, 0x3F8));
    JARVIS_ASSERT_EQ(static_cast<size_t>(1), arch::iopb_grant_count(*t));

    // Revoke the cap: the grant's port bits must be re-masked (deny).
    JARVIS_ASSERT(g_waiter->get_cspace() != nullptr);
    JARVIS_ASSERT(cap::revoke(g_waiter->get_cspace(), g_handle));
    JARVIS_ASSERT(!arch::iopb_port_allowed(*t, 0x3F8));
    JARVIS_ASSERT_EQ(static_cast<size_t>(0), arch::iopb_grant_count(*t));

    __atomic_store_n(&g_handle, 0ULL, __ATOMIC_RELEASE); // release the worker
    kernel::test::wait_for_termination_safe(t);
    Scheduler::drain_zombie_list();
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Revoking one IO MmioCap only clears that cap's grants — a
//           different cap's grants survive (cross-cap isolation).
// Input: two IO caps granted to the same task; revoke cap A
// Expect: A's ports denied, B's ports still allowed
// Depends: kernel::arch::iopb, kernel::cap::MmioCap
JARVIS_TEST(ioport_revoke_other_cap_keeps_bits, "PRE: none | POST: none") {
    static uint64_t g_h_a = 0;
    static uint64_t g_h_b = 0;
    static TaskControlBlock *g_worker = nullptr;
    g_h_a = 0;
    g_h_b = 0;
    g_worker = nullptr;

    auto *t = TaskControlBlock::create(
        []() {
            auto *cur = Scheduler::current_task();
            cur->ensure_cspace();
            cap::CNode *cs = cur->get_cspace();
            auto *a = cap::MmioCap::create(0x3F8, 8, arch::PciBarType::IO);
            auto *b = cap::MmioCap::create(0x2F8, 8, arch::PciBarType::IO);
            if (!a || !b) {
                if (a)
                    a->release();
                if (b)
                    b->release();
                Scheduler::terminate(*cur, 0);
                return;
            }
            int sa = cs->install(a, cap::CapType::Mmio, cap::CapRights::WRITE);
            int sb = cs->install(b, cap::CapType::Mmio, cap::CapRights::WRITE);
            if (sa < 0 || sb < 0) {
                a->release();
                b->release();
                Scheduler::terminate(*cur, 0);
                return;
            }
            uint64_t ha = cap::encode_handle(
                cs->cspace_id, static_cast<uint32_t>(sa),
                cs->slot_gen(static_cast<uint32_t>(sa)));
            uint64_t hb = cap::encode_handle(
                cs->cspace_id, static_cast<uint32_t>(sb),
                cs->slot_gen(static_cast<uint32_t>(sb)));
            uint64_t ra = Syscall::handle(
                static_cast<uint64_t>(SyscallNumber::IOPORT_GRANT), ha, 0x3F8,
                8, 0, nullptr);
            uint64_t rb = Syscall::handle(
                static_cast<uint64_t>(SyscallNumber::IOPORT_GRANT), hb, 0x2F8,
                8, 0, nullptr);
            if (ra != 0 || rb != 0) {
                cs->remove(static_cast<uint32_t>(sa));
                cs->remove(static_cast<uint32_t>(sb));
                a->release();
                b->release();
                Scheduler::terminate(*cur, 0);
                return;
            }
            // Signal the harness only AFTER both grants are installed.
            g_h_a = ha;
            g_h_b = hb;
            g_worker = cur;
            while (g_h_a != 0 || g_h_b != 0)
                arch::pause();
            cs->remove(static_cast<uint32_t>(sa));
            cs->remove(static_cast<uint32_t>(sb));
            a->release();
            b->release();
            Scheduler::terminate(*cur, 0);
        },
        11, 10);
    JARVIS_ASSERT(t != nullptr);
    t->is_user_ = true;
    Scheduler::add_task(*t);
    Scheduler::reschedule();

    while (g_worker == nullptr || g_h_a == 0 || g_h_b == 0)
        arch::pause();
    JARVIS_ASSERT(arch::iopb_port_allowed(*t, 0x3F8));
    JARVIS_ASSERT(arch::iopb_port_allowed(*t, 0x2F8));

    // Revoke A: A's ports denied, B's survive.
    JARVIS_ASSERT(cap::revoke(g_worker->get_cspace(), g_h_a));
    JARVIS_ASSERT(!arch::iopb_port_allowed(*t, 0x3F8));
    JARVIS_ASSERT(arch::iopb_port_allowed(*t, 0x2F8));
    JARVIS_ASSERT_EQ(static_cast<size_t>(1), arch::iopb_grant_count(*t));

    __atomic_store_n(&g_h_a, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_h_b, 0ULL, __ATOMIC_RELEASE);
    kernel::test::wait_for_termination_safe(t);
    Scheduler::drain_zombie_list();
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: The grant ledger is bounded; when it is full a new grant fails
//           closed (never a grant without a ledger record).
// Input: fill the ledger with MAX_GRANTS distinct caps; one more grant
// Expect: the overflow grant returns -1; the installed grants still hold
// Depends: kernel::arch::iopb, CONFIG_IOPB_MAX_GRANTS
// #763: fixture needs free MMIO/IOPB cap slots owned by PDs in ON builds.
#if !(CONFIG_DRIVER_PD_SERIAL || CONFIG_DRIVER_PD_KBD)
JARVIS_TEST(ioport_ledger_full_fails_closed, "PRE: none | POST: none") {
    enum { MAX = CONFIG_IOPB_MAX_GRANTS };
    static uint64_t g_handles[MAX];
    static TaskControlBlock *g_worker = nullptr;
    for (int i = 0; i < MAX; ++i)
        g_handles[i] = 0;
    g_worker = nullptr;

    auto *t = TaskControlBlock::create(
        []() {
            auto *cur = Scheduler::current_task();
            cur->ensure_cspace();
            cap::CNode *cs = cur->get_cspace();
            cap::MmioCap *caps[MAX];
            int slots[MAX];
            for (int i = 0; i < MAX; ++i) {
                caps[i] = cap::MmioCap::create(
                    static_cast<uint64_t>(0x100 + i), 8, arch::PciBarType::IO);
                if (!caps[i]) {
                    for (int j = 0; j < i; ++j)
                        caps[j]->release();
                    Scheduler::terminate(*cur, 0);
                    return;
                }
                slots[i] = cs->install(caps[i], cap::CapType::Mmio,
                                       cap::CapRights::WRITE);
                if (slots[i] < 0) {
                    caps[i]->release();
                    for (int j = 0; j < i; ++j)
                        caps[j]->release();
                    Scheduler::terminate(*cur, 0);
                    return;
                }
                g_handles[i] = cap::encode_handle(
                    cs->cspace_id, static_cast<uint32_t>(slots[i]),
                    cs->slot_gen(static_cast<uint32_t>(slots[i])));
            }
            // Install all MAX grants (fills the ledger exactly).
            for (int i = 0; i < MAX; ++i) {
                uint64_t r = Syscall::handle(
                    static_cast<uint64_t>(SyscallNumber::IOPORT_GRANT),
                    g_handles[i], static_cast<uint64_t>(0x100 + i), 8, 0,
                    nullptr);
                if (r != 0) {
                    for (int j = 0; j < MAX; ++j) {
                        cs->remove(static_cast<uint32_t>(slots[j]));
                        caps[j]->release();
                    }
                    Scheduler::terminate(*cur, 0);
                    return;
                }
            }
            // Ledger full: this grant must fail closed.  All assertions run
            // INSIDE the worker before teardown — the harness only waits for
            // termination (no cross-task race on the ledger state).
            uint64_t hfull = cap::encode_handle(
                cs->cspace_id, static_cast<uint32_t>(slots[0]),
                cs->slot_gen(static_cast<uint32_t>(slots[0])));
            uint64_t rf = Syscall::handle(
                static_cast<uint64_t>(SyscallNumber::IOPORT_GRANT), hfull,
                0x200, 8, 0, nullptr);
            JARVIS_ASSERT_EQ(static_cast<uint64_t>(-1), rf);
            for (int i = 0; i < MAX; ++i)
                JARVIS_ASSERT(arch::iopb_port_allowed(
                    *cur, static_cast<uint16_t>(0x100 + i)));
            JARVIS_ASSERT(!arch::iopb_port_allowed(*cur, 0x200));
            JARVIS_ASSERT_EQ(static_cast<size_t>(MAX),
                             arch::iopb_grant_count(*cur));
            g_worker = cur;
            for (int j = 0; j < MAX; ++j) {
                cs->remove(static_cast<uint32_t>(slots[j]));
                caps[j]->release();
            }
            Scheduler::terminate(*cur, 0);
        },
        11, 10);
    JARVIS_ASSERT(t != nullptr);
    t->is_user_ = true;
    Scheduler::add_task(*t);
    Scheduler::reschedule();
    kernel::test::wait_for_termination_safe(t);
    Scheduler::drain_zombie_list();
    JARVIS_ASSERT(g_worker != nullptr);
    JARVIS_TEST_PASS();
}
#endif // !CONFIG_DRIVER_PD_SERIAL && !CONFIG_DRIVER_PD_KBD

// Runmode: kernel
// Testidea: Task teardown drops the task's ledger entries; the bitmap slot is
//           released (the port access dies with the task, as before #8).
// Input: task grants a port, then terminates
// Expect: ledger empty after cleanup; port denied
// Depends: kernel::arch::iopb
JARVIS_TEST(ioport_ledger_dropped_at_cleanup, "PRE: none | POST: none") {
    static TaskControlBlock *g_tracked = nullptr;
    g_tracked = nullptr;
    {
        TaskPtr t = create_test_task();
        JARVIS_ASSERT(t.get() != nullptr);
        t->is_user_ = true;
        JARVIS_ASSERT(arch::iopb_claim(*t));
        JARVIS_ASSERT(arch::iopb_grant_range(*t, 0x60, 4));
        JARVIS_ASSERT(arch::iopb_ledger_add(*t, reinterpret_cast<const void *>(0x1234),
                                            0x60, 4));
        JARVIS_ASSERT_EQ(static_cast<size_t>(1), arch::iopb_grant_count(*t));
        g_tracked = t.get();
        // TaskPtr dtor: remove_task + cleanup -> ledger_drop_task + iopb_release.
    }
    JARVIS_ASSERT(g_tracked != nullptr);
    // g_tracked points at a cleaned-up/zombie TCB — never dereference it after
    // cleanup() (the block may be freed or recycled; iopb_port_allowed reads
    // freed memory = use-after-free).  Verify the ledger drop + slot release
    // through a fresh task that reclaims the same slot.
    TaskPtr fresh = create_test_task();
    JARVIS_ASSERT(fresh.get() != nullptr);
    fresh->is_user_ = true;
    JARVIS_ASSERT(arch::iopb_claim(*fresh));
    JARVIS_ASSERT(!arch::iopb_port_allowed(*fresh, 0x60));
    JARVIS_ASSERT_EQ(static_cast<size_t>(0), arch::iopb_grant_count(*fresh));
    JARVIS_ASSERT(arch::iopb_loaded_owner() == nullptr);
    JARVIS_TEST_PASS();
}
#endif // CONFIG_ARCH_X86_64

/// @brief Registers all MMIO-cap / I/O-delegation test cases (issues #3/#8).
void register_cap_mmio_tests() {
#if defined(CONFIG_ARCH_X86_64)
    JARVIS_REGISTER_TEST(tss_iopb_layout_valid);
#endif
    JARVIS_REGISTER_TEST(mmio_cap_create_memory_bar_fields);
    JARVIS_REGISTER_TEST(mmio_cap_create_io_bar_bounds);
    JARVIS_REGISTER_TEST(mmio_cap_install_lookup_revoke);
    JARVIS_REGISTER_TEST(mmio_map_memory_bar_roundtrip);
    JARVIS_REGISTER_TEST(mmio_map_err_success_roundtrip);
    JARVIS_REGISTER_TEST(frame_map_err_success_roundtrip);
    JARVIS_REGISTER_TEST(cap_map_err_validation_matrix);
    JARVIS_REGISTER_TEST(mmio_map_err_rollback_oom);
    JARVIS_REGISTER_TEST(cap_unmap_clears_present_bit);
    JARVIS_REGISTER_TEST(cap_map_nx_policy_pinning);
#if defined(CONFIG_ARCH_X86_64)
    // issue #528: the ioport/IOPB happy paths need the x86_64 IOPB layer
    // (TSS bitmap + grant ledger). Off-x86 the arch stubs fail closed by
    // design (no port-I/O hardware), so these can never go green there.
    // The validation matrix below stays ungated — it pins the fail-closed
    // stub contract on every arch.
    JARVIS_REGISTER_TEST(ioport_grant_dispatch_happy);
#endif
    JARVIS_REGISTER_TEST(ioport_grant_validation_matrix);
#if defined(CONFIG_ARCH_X86_64)
    // issue #528: same x86_64-only IOPB layer (see above).
    JARVIS_REGISTER_TEST(ioport_switch_applies_and_restores);
    JARVIS_REGISTER_TEST(ioport_task_cleanup_releases_slot_and_remasks);
#if !(CONFIG_DRIVER_PD_SERIAL || CONFIG_DRIVER_PD_KBD)
    JARVIS_REGISTER_TEST(ioport_pool_exhaustion_fails_closed);
#endif
#endif
#if defined(CONFIG_ARCH_X86_64)
    // issue #8 revocation-closure tests (ledger lives in the x86_64 IOPB layer).
    JARVIS_REGISTER_TEST(ioport_revoke_clears_live_bits);
    JARVIS_REGISTER_TEST(ioport_revoke_other_cap_keeps_bits);
#if !(CONFIG_DRIVER_PD_SERIAL || CONFIG_DRIVER_PD_KBD)
    JARVIS_REGISTER_TEST(ioport_ledger_full_fails_closed);
#endif
    JARVIS_REGISTER_TEST(ioport_ledger_dropped_at_cleanup);
#endif
}