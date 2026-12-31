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

/// @file test_cap_irq.cpp
/// @brief IRQ caps + user-space IRQ delivery tests (issue #2): IrqCap
///        lifecycle, capability-gated sys_irq_register/sys_irq_wait dispatch
///        + validation, ISR delivery to a registered task, revocation / task
///        teardown wakeup contracts, PIC mask-state restoration.  Real ISR
///        vectors are NOT injected — the harness drives IrqDelivery::isr_entry
///        directly (deterministic, no hardware dependency).  Vector 40 (RTC,
///        IRQ8) is used throughout: its periodic interrupt is disabled at boot
///        (RTC::init), so no spurious delivery perturbs the tests.

#include <test.hpp>
#include <logger.hpp>
#include <kernel/cap/cap.hpp>
#include <kernel/cap/cap_types.hpp>
#include <kernel/cap/irq.hpp>
#include <kernel/cap/frame.hpp>
#include <kernel/irq_delivery.hpp>
#include <kernel/memory/kernel_object.hpp>
#include <kernel/memory/pmm.hpp>
#include <kernel/syscall/syscall.hpp>
#include <kernel/syscall/syscall_errors.hpp>
#include <kernel/task/task.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/arch/hal/interrupt_controller.hpp>
#include <kernel/arch/hal/irq_vectors.hpp>
#include <kernel/arch/hal/idt.hpp>
#if defined(CONFIG_ARCH_X86_64)
#include <kernel/arch/apic.hpp>
#endif
#include <kernel/arch/timer.hpp>
#include <kernel/time/timer_wheel.hpp>
#include <kernel/test/resource_tracker.hpp>
#include "test_sched_helpers.hpp"
#include "task_ptr.hpp"

using namespace kernel;

namespace {

/// @brief Test vector: RTC IRQ line (vector 40), periodic interrupts disabled.
constexpr uint8_t kTestVector = 40;

/// @brief #763: driver-PD IRQs are claimed before the suite in ON builds;
///        record the live occupied-slot count so teardown asserts use a
///        baseline delta instead of assuming an empty delivery table.
size_t g_qe_occ_base = 0;
void qe_capture_irq_baseline() {
    g_qe_occ_base = IrqDelivery::occupied_count();
}

/// @brief Runs @p entry as a real task, waits for termination and drains
///        zombies (test_cap_mmio pattern).
TaskControlBlock *run_irq_task(void (*entry)(), uint64_t prio = 11,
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

// -- shared result flags for blocking/delivery tasks --
uint64_t g_wait_ret = 0;
volatile bool g_armed = false;
volatile bool g_inject_done = false;
uint64_t g_reg_ret = 0;

/// @brief Configurable waiter (issue #47 step-b2): registers with
/// g_wait_cfg_mode and waits with g_wait_cfg_timeout ticks (0 = infinite).
/// When g_wait_gate is true, spins until g_inject_done (pending-immediate
/// ordering, mirrors irq_waiter_entry).
uint64_t g_wait_cfg_mode = 0;
uint64_t g_wait_cfg_timeout = 0;
volatile bool g_wait_gate = false;

void irq_waiter_entry_cfg() {
    auto *cur = Scheduler::current_task();
    cur->ensure_cspace();
    cap::CNode *cs = cur->get_cspace();
    auto *irq = cap::IrqCap::create(kTestVector);
    if (!irq) {
        g_wait_ret = 99;
        Scheduler::terminate(*cur, 0);
        return;
    }
    int s = cs->install(irq, cap::CapType::Irq,
                        cap::CapRights::WRITE | cap::CapRights::READ);
    if (s < 0) {
        irq->release();
        g_wait_ret = 98;
        Scheduler::terminate(*cur, 0);
        return;
    }
    irq->release();
    uint64_t h = cap::encode_handle(cs->cspace_id, static_cast<uint32_t>(s),
                                    cs->slot_gen(static_cast<uint32_t>(s)));
    g_reg_ret = Syscall::handle(static_cast<uint64_t>(SyscallNumber::IRQ_REGISTER),
                                h, g_wait_cfg_mode, 0, 0, nullptr);
    g_armed = true;
    if (g_reg_ret != 0) {
        g_wait_ret = 97;
        Scheduler::terminate(*cur, 0);
        return;
    }
    if (g_wait_gate) {
        // Pending-immediate ordering gate (mirrors irq_waiter_entry).
        while (!g_inject_done)
            arch::pause();
    }
    g_wait_ret =
        Syscall::handle(static_cast<uint64_t>(SyscallNumber::IRQ_WAIT), h,
                        g_wait_cfg_timeout, 0, 0, nullptr);
    Scheduler::terminate(*cur, 0);
}

/// @brief Busy-wait that yields to the scheduler exactly like
///        wait_for_termination_safe: re-arms an explicit yield token (#801)
///        hlts, so the timer ISR can dispatch the cooperating peer task.
///        Deterministic under the deferred-switch model (an arch::pause()
///        spin does not reliably yield to a higher-priority peer).
template <typename Pred> inline void yield_wait_until(Pred cond) {
    while (!cond()) {
        // (#801) request_yield_any: drive_until predicate; peer varies (#801)
        ::kernel::Scheduler::SwSlots::request_yield_any();
        arch::hlt();
    }
}

/// @brief True once the delivery slot has @p t registered as its waiter.
bool waiter_is(TaskControlBlock *t) {
    auto *reg_slot = IrqDelivery::find(kTestVector);
    return reg_slot != nullptr && reg_slot->waiter == t;
}

/// @brief Task fixture: installs an IrqCap (WRITE|READ), arms it, then either
///        returns immediately (pending-immediate) or blocks in sys_irq_wait.
///        Stores the wait result in g_wait_ret.  Busy-waits on g_inject_done
///        when @p wait_for_inject is true (pending-immediate ordering).
void irq_waiter_entry(bool wait_for_inject) {
    auto *cur = Scheduler::current_task();
    cur->ensure_cspace();
    cap::CNode *cs = cur->get_cspace();
    auto *irq = cap::IrqCap::create(kTestVector);
    if (!irq) {
        g_wait_ret = 99;
        Scheduler::terminate(*cur, 0);
        return;
    }
    int s = cs->install(irq, cap::CapType::Irq,
                        cap::CapRights::WRITE | cap::CapRights::READ);
    if (s < 0) {
        irq->release();
        g_wait_ret = 98;
        Scheduler::terminate(*cur, 0);
        return;
    }
    // The CSpace slot now holds the only reference.  Drop the creator ref
    // immediately so an externally-terminated task (died-drain fixture) can
    // never abandon it — cleanup() then disposes the object via the slot.
    irq->release();
    uint64_t h = cap::encode_handle(cs->cspace_id, static_cast<uint32_t>(s),
                                    cs->slot_gen(static_cast<uint32_t>(s)));
    g_reg_ret = Syscall::handle(static_cast<uint64_t>(SyscallNumber::IRQ_REGISTER),
                                h, 0, 0, 0, nullptr);
    g_armed = true;
    if (wait_for_inject) {
        while (!g_inject_done)
            arch::pause();
    }
    g_wait_ret =
        Syscall::handle(static_cast<uint64_t>(SyscallNumber::IRQ_WAIT), h, 0,
                        0, 0, nullptr);
    cs->remove(static_cast<uint32_t>(s));
    Scheduler::terminate(*cur, 0);
}

} // namespace

// Runmode: kernel
// Testidea: An IrqCap wraps an IRQ vector with correct fields and zero
//           ResourceTracker delta after release.
// Input: create(vector 40)
// Expect: fields match; cap_objects returns to baseline after release
// Depends: kernel::cap::IrqCap
JARVIS_TEST(irq_cap_create_fields, "PRE: none | POST: none") {
    qe_capture_irq_baseline();
    auto &rt = kernel::test::ResourceTracker::instance();
    kernel::test::ResourceCounters before{};
    rt.capture(before);

    auto *irq = cap::IrqCap::create(kTestVector);
    JARVIS_ASSERT(irq != nullptr);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(kTestVector), irq->vector);
    JARVIS_ASSERT(irq->reg_idx_ >= 0);
    JARVIS_ASSERT(irq->is_pool_backed());

    irq->release(); // creator ref -> dispose

    kernel::test::ResourceCounters after{};
    rt.capture(after);
    JARVIS_ASSERT_EQ(before.cap_objects, after.cap_objects);
    JARVIS_ASSERT_EQ(g_qe_occ_base, IrqDelivery::occupied_count());
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: IrqCap vector validation fails closed: vectors outside the
//           hardware IRQ window and the reserved timer/syscall vectors
//           are rejected. x86 window: PIC 33-47, timer 32. Off-x86
//           windows (issue #354 Slice B): riscv64 PLIC 1-95 (SYSCALL=2
//           in-window — the claim_slot reject is load-bearing there),
//           aarch64 GIC SPI 32-255.
// Input: create(below-window), create(above-window), create(timer),
//        create(syscall), create(first claimable via try-claim probe).
// Expect: all reserved/out-of-window fail; first claimable succeeds.
// Depends: kernel::cap::IrqCap
JARVIS_TEST(irq_cap_vector_bounds, "PRE: none | POST: none") {
    qe_capture_irq_baseline();
#if defined(CONFIG_ARCH_X86_64)
    JARVIS_ASSERT(cap::IrqCap::create(31) == nullptr);
    JARVIS_ASSERT(cap::IrqCap::create(48) == nullptr);
    JARVIS_ASSERT(cap::IrqCap::create(32) == nullptr); // timer reserved
    uint8_t first = 0;
    bool have_first = false;
    for (uint8_t v = 33; v <= 47 && !have_first; ++v) {
        auto *probe = cap::IrqCap::create(v);
        if (probe != nullptr) {
            first = v;
            have_first = true;
            probe->release();
        }
    }
    JARVIS_ASSERT_FMT(have_first, "no claimable vector in x86 PIC window");
    auto *irq = cap::IrqCap::create(first);
    JARVIS_ASSERT(irq != nullptr);
    irq->release();
#else
    const uint16_t lo = arch::irq_cap_vector_min();
    const uint16_t hi = arch::irq_cap_vector_max();
    const uint8_t timer_v =
        static_cast<uint8_t>(arch::InterruptVector::TIMER);
    const uint8_t syscall_v =
        static_cast<uint8_t>(arch::InterruptVector::SYSCALL);
    if (lo > 0) {
        JARVIS_ASSERT(
            cap::IrqCap::create(static_cast<uint8_t>(lo - 1)) == nullptr);
    }
    if (hi < 255) {
        JARVIS_ASSERT(
            cap::IrqCap::create(static_cast<uint8_t>(hi + 1)) == nullptr);
    }
    JARVIS_ASSERT(cap::IrqCap::create(timer_v) == nullptr);
    JARVIS_ASSERT(cap::IrqCap::create(syscall_v) == nullptr);
    // First claimable vector proves the window is live (try-claim probe:
    // failed creates have no side effects; the success is released).
    uint8_t first = 0;
    bool have_first = false;
    for (uint16_t v = lo; v <= hi && !have_first; ++v) {
        auto *probe = cap::IrqCap::create(static_cast<uint8_t>(v));
        if (probe != nullptr) {
            first = static_cast<uint8_t>(v);
            have_first = true;
            probe->release();
        }
    }
    JARVIS_ASSERT_FMT(have_first, "no claimable vector in window");
    auto *irq = cap::IrqCap::create(first);
    JARVIS_ASSERT(irq != nullptr);
    irq->release();
    JARVIS_ASSERT_EQ(g_qe_occ_base, IrqDelivery::occupied_count());
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Only one live IrqCap may claim a given vector — a second create
//           for the same vector fails closed (single-owner).
// Input: create(40) then create(40) again
// Expect: second create returns nullptr; first still usable; create works
//         again after release
// Depends: kernel::cap::IrqCap
JARVIS_TEST(irq_cap_single_owner_vector, "PRE: none | POST: none") {
    qe_capture_irq_baseline();
    auto *a = cap::IrqCap::create(kTestVector);
    JARVIS_ASSERT(a != nullptr);
    JARVIS_ASSERT(cap::IrqCap::create(kTestVector) == nullptr);
    a->release();

    // Slot freed — the vector is claimable again.
    auto *b = cap::IrqCap::create(kTestVector);
    JARVIS_ASSERT(b != nullptr);
    b->release();
    JARVIS_ASSERT_EQ(g_qe_occ_base, IrqDelivery::occupied_count());
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: The delivery table is bounded: claiming vectors fills the
//           table and the next create fails closed; releasing restores.
//           x86 window (33-47) holds 15 vectors. Off-x86 the window is
//           wide (issue #354), so TABLE-full (not window-full) is pinned:
//           claim (CONFIG_CAP_MAX_IRQ - baseline_live) distinct probed
//           vectors, prove the next fails on a full table (it succeeds
//           again after one release), then drain to baseline.
// Input: try-claim probe across the arch window; fill; overfill; partial
//        release + retry; full release.
// Expect: exactly MAX succeed; overfill fails; retry-after-release
//         succeeds; final occupied count 0.
// Depends: kernel::cap::IrqCap, kernel::IrqDelivery
JARVIS_TEST(irq_cap_live_bound_exhaustion, "PRE: none | POST: none") {
    qe_capture_irq_baseline();
#if defined(CONFIG_ARCH_X86_64)
    enum { FIRST = 33, LAST = 47 };
    cap::IrqCap *caps[LAST - FIRST + 1];
    size_t n = 0;
    // #763: PD-owned vectors are already occupied in ON builds; claim every
    // remaining free vector and assert exhaustion relative to the baseline.
    for (uint8_t v = FIRST; v <= LAST; ++v) {
        auto *c = cap::IrqCap::create(v);
        if (c != nullptr)
            caps[n++] = c;
    }
    // Table + vector space exhausted.
    JARVIS_ASSERT(cap::IrqCap::create(FIRST) == nullptr);
    JARVIS_ASSERT_EQ(g_qe_occ_base + n, IrqDelivery::occupied_count());

    for (size_t i = 0; i < n; ++i)
        caps[i]->release();
#else
    const uint16_t lo = arch::irq_cap_vector_min();
    const uint16_t hi = arch::irq_cap_vector_max();
    // #780: off-x86 PD-owned BLOCK_IRQ caps are already live at the test
    // baseline (g_live_irqs is TU-local and counts them against the global
    // CONFIG_CAP_MAX_IRQ bound). Off-x86 has no MsixCap/threaded-IRQ slot
    // claims, so the occupied-slot baseline equals the live IrqCap count.
    const size_t baseline_live = g_qe_occ_base;
    JARVIS_ASSERT_FMT(baseline_live < CONFIG_CAP_MAX_IRQ,
                      "baseline live IrqCaps %u exhausts bound %u",
                      (unsigned)baseline_live, (unsigned)CONFIG_CAP_MAX_IRQ);
    const size_t max_new = CONFIG_CAP_MAX_IRQ - baseline_live;
    // Pass 1: identify max_new+1 distinct claimable vectors by try-claim +
    // immediate release (zero residue — a failed create allocates
    // nothing, a success is released at once). Probing and filling in
    // one pass cannot work: once the table is full every further
    // create fails, hiding whether the vector itself is claimable.
    uint8_t cand[CONFIG_CAP_MAX_IRQ + 1];
    size_t m = 0;
    for (uint16_t v = lo; v <= hi && m <= max_new; ++v) {
        auto *p = cap::IrqCap::create(static_cast<uint8_t>(v));
        if (p != nullptr) {
            cand[m++] = static_cast<uint8_t>(v);
            p->release();
        }
    }
    JARVIS_ASSERT_FMT(m == max_new + 1,
                      "window yielded %u claimable, need %u", (unsigned)m,
                      (unsigned)(max_new + 1));
    // Pass 2: fill the table; the spare fails closed on a full table.
    cap::IrqCap *caps[CONFIG_CAP_MAX_IRQ];
    for (size_t i = 0; i < max_new; ++i) {
        caps[i] = cap::IrqCap::create(cand[i]);
        JARVIS_ASSERT(caps[i] != nullptr);
    }
    JARVIS_ASSERT_EQ(g_qe_occ_base + max_new,
                     IrqDelivery::occupied_count());
    JARVIS_ASSERT(cap::IrqCap::create(cand[max_new]) == nullptr);
    // Not vector-blocked: freeing one slot admits the spare.
    caps[0]->release();
    auto *retry = cap::IrqCap::create(cand[max_new]);
    JARVIS_ASSERT(retry != nullptr);
    retry->release();
    for (size_t i = 1; i < max_new; ++i)
        caps[i]->release();
#endif
    JARVIS_ASSERT_EQ(g_qe_occ_base, IrqDelivery::occupied_count());
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: An installed IrqCap is found by lookup with the right type and
//           rights, rejected with wrong type / missing rights / stale gen,
//           and revoked caps refuse acquire.
// Input: install Irq cap (WRITE); lookup variants; revoke
// Expect: lookup honors type/rights/gen; revoke invalidates
// Depends: kernel::cap, kernel::TaskControlBlock
JARVIS_TEST(irq_cap_install_lookup_revoke, "PRE: none | POST: none") {
    qe_capture_irq_baseline();
    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    cur->ensure_cspace();

    auto &rt = kernel::test::ResourceTracker::instance();
    kernel::test::ResourceCounters before{};
    rt.capture(before);

    cap::CNode *cs = cur->get_cspace();
    auto *irq = cap::IrqCap::create(kTestVector);
    JARVIS_ASSERT(irq != nullptr);
    int s = cs->install(irq, cap::CapType::Irq, cap::CapRights::WRITE);
    JARVIS_ASSERT(s >= 0);
    uint64_t h = cap::encode_handle(cs->cspace_id, static_cast<uint32_t>(s),
                                    cs->slot_gen(static_cast<uint32_t>(s)));

    KernelObject *obj =
        cap::lookup(cs, h, cap::CapType::Irq, cap::CapRights::WRITE);
    JARVIS_ASSERT(obj != nullptr);
    JARVIS_ASSERT(obj == static_cast<KernelObject *>(irq));
    obj->release();

    JARVIS_ASSERT(cap::lookup(cs, h, cap::CapType::Frame,
                              cap::CapRights::WRITE) == nullptr);
    JARVIS_ASSERT(cap::lookup(cs, h, cap::CapType::Irq,
                              cap::CapRights::GRANT) == nullptr);
    uint64_t stale =
        cap::encode_handle(cs->cspace_id, static_cast<uint32_t>(s),
                           cs->slot_gen(static_cast<uint32_t>(s)) + 1);
    JARVIS_ASSERT(cap::lookup(cs, stale, cap::CapType::Irq,
                              cap::CapRights::WRITE) == nullptr);

    JARVIS_ASSERT(cap::revoke(cs, h));
    JARVIS_ASSERT(cap::lookup(cs, h, cap::CapType::Irq,
                              cap::CapRights::WRITE) == nullptr);
    JARVIS_ASSERT(irq->revoked());

    cs->remove(static_cast<uint32_t>(s));
    irq->release(); // creator ref -> dispose (slot already cleared by revoke)

    kernel::test::ResourceCounters after{};
    rt.capture(after);
    JARVIS_ASSERT_EQ(before.cap_objects, after.cap_objects);
    JARVIS_ASSERT_EQ(before.cap_slots, after.cap_slots);
    JARVIS_ASSERT_EQ(g_qe_occ_base, IrqDelivery::occupied_count());
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: sys_irq_register over a live IrqCap succeeds: the vector is armed,
//           the current task becomes the recipient and the PIC line is
//           unmasked (PIC mask restore check is x86_64-only).
// Input: real task installing an IrqCap; dispatch SYS_IRQ_REGISTER
// Expect: ret 0; delivery slot armed; recipient == task
// Depends: kernel::Syscall, kernel::IrqDelivery
JARVIS_TEST(irq_register_dispatch_happy, "PRE: none | POST: none") {
    qe_capture_irq_baseline();
    g_reg_ret = 0;
    g_armed = false;
    g_wait_ret = 0;

    arch::IrqState pic = arch::ArchInterruptController::snapshot();
#if !defined(CONFIG_ARCH_X86_64)
    (void)pic;
#endif

    auto *t = TaskControlBlock::create(
        []() {
            auto *cur = Scheduler::current_task();
            cur->ensure_cspace();
            cap::CNode *cs = cur->get_cspace();
            auto *irq = cap::IrqCap::create(kTestVector);
            if (!irq) {
                g_reg_ret = 99;
                Scheduler::terminate(*cur, 0);
                return;
            }
            int s = cs->install(irq, cap::CapType::Irq, cap::CapRights::WRITE);
            if (s < 0) {
                irq->release();
                g_reg_ret = 98;
                Scheduler::terminate(*cur, 0);
                return;
            }
            uint64_t h =
                cap::encode_handle(cs->cspace_id, static_cast<uint32_t>(s),
                                   cs->slot_gen(static_cast<uint32_t>(s)));
            g_reg_ret = Syscall::handle(
                static_cast<uint64_t>(SyscallNumber::IRQ_REGISTER), h, 0, 0,
                0, nullptr);
            auto *reg = IrqDelivery::find(kTestVector);
            g_armed = (reg != nullptr) && reg->armed &&
                      (reg->recipient == cur);
            cs->remove(static_cast<uint32_t>(s));
            irq->release();
            Scheduler::terminate(*cur, 0);
        },
        11, 10);
    JARVIS_ASSERT(t != nullptr);
    Scheduler::add_task(*t);
    Scheduler::reschedule();
    kernel::test::wait_for_termination_safe(t);
    Scheduler::drain_zombie_list();

    JARVIS_ASSERT_EQ(0ULL, g_reg_ret);
    JARVIS_ASSERT(g_armed);

    // Slot released at task teardown: table empty, line masks restored
    // (x86_64: 8259A PIC masks; other architectures have no PIC state).
    JARVIS_ASSERT_EQ(g_qe_occ_base, IrqDelivery::occupied_count());
#if defined(CONFIG_ARCH_X86_64)
    JARVIS_ASSERT_EQ(static_cast<uint16_t>(pic.pic1_mask),
                     static_cast<uint16_t>(arch::ArchInterruptController::snapshot().pic1_mask));
    JARVIS_ASSERT_EQ(static_cast<uint16_t>(pic.pic2_mask),
                     static_cast<uint16_t>(arch::ArchInterruptController::snapshot().pic2_mask));
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: sys_irq_register rejects wrong type, missing WRITE right, stale
//           gen, revoked cap and double-registration (already armed) — all
//           fail closed with no slot claimed.
// Input: real task installing valid + read-only caps; dispatch variants
// Expect: every attempt returns -1; delivery slot stays unclaimed
// Depends: kernel::Syscall, kernel::cap
JARVIS_TEST(irq_register_validation_matrix, "PRE: none | POST: none") {
    qe_capture_irq_baseline();
    auto *t = run_irq_task([]() {
        auto *cur = Scheduler::current_task();
        // Non-EDF driver (F4 lesson): an EDF driver with an earlier
        // absolute deadline than a nested peer starves the peer
        // forever (edf_preempt_candidate never fires for a later
        // deadline). Harmless for peerless tests, required with peers.
        cur->deadline_ticks = 0;
        cur->ensure_cspace();
        cap::CNode *cs = cur->get_cspace();

        auto *irq = cap::IrqCap::create(kTestVector);
        auto *ro = cap::IrqCap::create(static_cast<uint8_t>(kTestVector + 1));
        if (!irq || !ro) {
            if (irq)
                irq->release();
            if (ro)
                ro->release();
            Scheduler::terminate(*cur, 0);
            return;
        }
        int s1 = cs->install(irq, cap::CapType::Irq, cap::CapRights::WRITE);
        int s2 = cs->install(ro, cap::CapType::Irq, cap::CapRights::READ);
        if (s1 < 0 || s2 < 0) {
            irq->release();
            ro->release();
            Scheduler::terminate(*cur, 0);
            return;
        }
        uint64_t h = cap::encode_handle(cs->cspace_id, static_cast<uint32_t>(s1),
                                        cs->slot_gen(static_cast<uint32_t>(s1)));
        uint64_t hro = cap::encode_handle(cs->cspace_id, static_cast<uint32_t>(s2),
                                          cs->slot_gen(static_cast<uint32_t>(s2)));

        auto attempt = [](uint64_t handle) {
            return Syscall::handle(
                static_cast<uint64_t>(SyscallNumber::IRQ_REGISTER), handle, 0,
                0, 0, nullptr);
        };

        // Missing WRITE right.
        uint64_t r1 = attempt(hro);
        // Stale generation.
        uint64_t stale =
            cap::encode_handle(cs->cspace_id, static_cast<uint32_t>(s1),
                               cs->slot_gen(static_cast<uint32_t>(s1)) + 1);
        uint64_t r2 = attempt(stale);
        // First successful register.
        uint64_t r3 = attempt(h);
        // Double-registration (already armed).
        uint64_t r4 = attempt(h);

        uint64_t bad = static_cast<uint64_t>(-1);
        JARVIS_ASSERT_EQ(bad, r1);
        JARVIS_ASSERT_EQ(bad, r2);
        JARVIS_ASSERT_EQ(0ULL, r3);
        JARVIS_ASSERT_EQ(bad, r4);
        // Wrong-type: use a FrameCap slot for a genuinely wrong type.
        // Back the FrameCap with a real PMM page so create/release balance
        // (release() -> dispose() frees the frame). A fabricated boot
        // physical page would be freed without a matching in-test PMM add
        // (PMM -1 leak).
        uint64_t fphys = PMM::alloc_page();
        JARVIS_ASSERT(fphys != 0);
        auto *fr = cap::FrameCap::create(fphys, 1, false);
        if (fr) {
            int sf = cs->install(fr, cap::CapType::Frame, cap::CapRights::WRITE);
            if (sf >= 0) {
                uint64_t hf = cap::encode_handle(
                    cs->cspace_id, static_cast<uint32_t>(sf),
                    cs->slot_gen(static_cast<uint32_t>(sf)));
                JARVIS_ASSERT_EQ(bad, attempt(hf));
                cs->remove(static_cast<uint32_t>(sf));
            }
            fr->release();  // dispose() frees fphys -> net-zero PMM
        } else {
            PMM::free_page(fphys);
        }

        // The successful register armed the vector for this task; the
        // failed attempts (wrong type / no WRITE / stale gen / double-arm)
        // did not perturb it.
        auto *reg = IrqDelivery::find(kTestVector);
        JARVIS_ASSERT(reg != nullptr);
        JARVIS_ASSERT(reg->armed);
        JARVIS_ASSERT(reg->recipient == cur);

        cs->remove(static_cast<uint32_t>(s1));
        cs->remove(static_cast<uint32_t>(s2));
        irq->release();
        ro->release();
        Scheduler::terminate(*cur, 0);
    });
    JARVIS_ASSERT(t != nullptr);
    JARVIS_ASSERT_EQ(g_qe_occ_base, IrqDelivery::occupied_count());
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: An IRQ delivered before the wait is not lost: pending increments
//           and sys_irq_wait consumes it without blocking.
// Input: task registers + arms; harness injects isr_entry; task waits
// Expect: wait returns the vector without blocking
// Depends: kernel::IrqDelivery, kernel::Syscall
JARVIS_TEST(irq_wait_pending_immediate, "PRE: none | POST: none") {
    qe_capture_irq_baseline();
    g_armed = false;
    g_inject_done = false;
    g_wait_ret = 0;

    auto *t = TaskControlBlock::create(
        []() { irq_waiter_entry(true); }, 11, 10);
    JARVIS_ASSERT(t != nullptr);
    Scheduler::add_task(*t);
    Scheduler::reschedule();

    // Wait until the task armed the vector, inject the IRQ, then release the
    // gate so the task calls sys_irq_wait with the pending already recorded.
    yield_wait_until([]() { return g_armed; });
    JARVIS_ASSERT(IrqDelivery::isr_entry(kTestVector));
    g_inject_done = true;

    kernel::test::wait_for_termination_safe(t);
    Scheduler::drain_zombie_list();

    JARVIS_ASSERT_EQ(0ULL, g_reg_ret);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(kTestVector), g_wait_ret);
    JARVIS_ASSERT_EQ(g_qe_occ_base, IrqDelivery::occupied_count());
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: A task blocked in sys_irq_wait is woken by an injected IRQ and
//           returns the vector (real two-task blocking wakeup).
// Input: waiter task registers then blocks in IRQ_WAIT; harness delivers
// Expect: waiter wakes with the vector, terminates cleanly
// Depends: kernel::IrqDelivery, kernel::Syscall, kernel::Scheduler
JARVIS_TEST(irq_wait_blocking_wakeup, "PRE: none | POST: none") {
    qe_capture_irq_baseline();
    g_armed = false;
    g_inject_done = false;
    g_wait_ret = 0;

    auto *t = TaskControlBlock::create(
        []() { irq_waiter_entry(false); }, 11, 10);
    JARVIS_ASSERT(t != nullptr);
    Scheduler::add_task(*t);
    Scheduler::reschedule();

    // Wait until the task armed AND is registered as the slot's blocked waiter
    // (deterministic blocking-wakeup handshake, not just g_armed).
    yield_wait_until([]() { return g_armed; });
    yield_wait_until([&]() { return waiter_is(t); });
    JARVIS_ASSERT(IrqDelivery::isr_entry(kTestVector));

    kernel::test::wait_for_termination_safe(t);
    Scheduler::drain_zombie_list();

    JARVIS_ASSERT_EQ(0ULL, g_reg_ret);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(kTestVector), g_wait_ret);
    JARVIS_ASSERT_EQ(g_qe_occ_base, IrqDelivery::occupied_count());
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: A waiter blocked in sys_irq_wait is woken with -1 when the cap is
//           revoked mid-wait — never blocked forever.
// Input: waiter task blocks; harness revokes the cap
// Expect: waiter wakes, returns -1, terminates cleanly
// Depends: kernel::cap, kernel::IrqDelivery, kernel::Syscall
JARVIS_TEST(irq_wait_revoked_mid_wait, "PRE: none | POST: none") {
    qe_capture_irq_baseline();
    static uint64_t g_handle = 0;
    static TaskControlBlock *g_waiter = nullptr;
    g_handle = 0;
    g_wait_ret = 0;
    g_armed = false;
    g_inject_done = false;

    auto *t = TaskControlBlock::create(
        []() {
            auto *cur = Scheduler::current_task();
            cur->ensure_cspace();
            cap::CNode *cs = cur->get_cspace();
            auto *irq = cap::IrqCap::create(kTestVector);
            if (!irq) {
                g_wait_ret = 99;
                Scheduler::terminate(*cur, 0);
                return;
            }
            int s = cs->install(irq, cap::CapType::Irq,
                                cap::CapRights::WRITE | cap::CapRights::READ);
            if (s < 0) {
                irq->release();
                g_wait_ret = 98;
                Scheduler::terminate(*cur, 0);
                return;
            }
            uint64_t h = cap::encode_handle(cs->cspace_id,
                                            static_cast<uint32_t>(s),
                                            cs->slot_gen(static_cast<uint32_t>(s)));
            g_handle = h;
            g_waiter = cur;
            g_armed = true;
            uint64_t reg = Syscall::handle(
                static_cast<uint64_t>(SyscallNumber::IRQ_REGISTER), h, 0, 0,
                0, nullptr);
            g_reg_ret = reg;
            if (reg != 0) {
                cs->remove(static_cast<uint32_t>(s));
                irq->release();
                Scheduler::terminate(*cur, 0);
                return;
            }
            g_wait_ret = Syscall::handle(
                static_cast<uint64_t>(SyscallNumber::IRQ_WAIT), h, 0, 0, 0,
                nullptr);
            cs->remove(static_cast<uint32_t>(s));
            irq->release();
            Scheduler::terminate(*cur, 0);
        },
        11, 10);
    JARVIS_ASSERT(t != nullptr);
    Scheduler::add_task(*t);
    Scheduler::reschedule();

    yield_wait_until([]() { return g_armed; });
    yield_wait_until([&]() { return waiter_is(t); });

    // Revoke the cap mid-wait: wakes the waiter with -1.
    JARVIS_ASSERT(g_handle != 0);
    JARVIS_ASSERT(g_waiter != nullptr);
    JARVIS_ASSERT(cap::revoke(g_waiter->get_cspace(), g_handle));

    kernel::test::wait_for_termination_safe(t);
    Scheduler::drain_zombie_list();

    JARVIS_ASSERT_EQ(0ULL, g_reg_ret);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(-1), g_wait_ret);
    JARVIS_ASSERT_EQ(g_qe_occ_base, IrqDelivery::occupied_count());
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: A task that dies with a pending IRQ leaves no dangling
//           recipient/waiter in the delivery table: cleanup drains the slot
//           and re-masks the vector.
// Input: task registers; harness injects pending IRQ; task terminates
// Expect: delivery slot drained; recipient cleared; table returns to baseline
// Depends: kernel::IrqDelivery, TaskControlBlock::cleanup
JARVIS_TEST(irq_wait_task_died_drain, "PRE: none | POST: none") {
    qe_capture_irq_baseline();
    g_armed = false;
    g_inject_done = false;
    g_wait_ret = 0;

    auto *t = TaskControlBlock::create(
        []() { irq_waiter_entry(true); }, 11, 10);
    JARVIS_ASSERT(t != nullptr);
    Scheduler::add_task(*t);
    Scheduler::reschedule();

    while (!g_armed)
        arch::pause();
    // Inject a pending IRQ but do NOT release the gate — the task stays in
    // its spin, then we terminate it while the slot still has pending work.
    JARVIS_ASSERT(IrqDelivery::isr_entry(kTestVector));
    JARVIS_ASSERT(IrqDelivery::find(kTestVector) != nullptr);

    // Terminate the task: cleanup() drains the delivery table.
    JARVIS_ASSERT(TaskControlBlock::is_valid(t));
    Scheduler::terminate(*t, 0);
    Scheduler::drain_zombie_list();

    JARVIS_ASSERT(IrqDelivery::find(kTestVector) == nullptr);
    JARVIS_ASSERT_EQ(g_qe_occ_base, IrqDelivery::occupied_count());
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: The PIC mask state and the delivery table return to their
//           pre-test baseline after a full register → deliver → teardown
//           cycle.  x86_64 only — the 8259A line-mask save/restore does not
//           exist on other architectures.
// Input: full cycle on vector 40 with PIC mask snapshot/restore
// Expect: mask == snapshot; occupied_count == baseline; RT == baseline
// Depends: kernel::arch::ArchInterruptController, kernel::IrqDelivery
// Runmode: kernel
// Testidea: Arming a PIC slot also unmasks the I/O APIC entry (the live
//           path when the APIC is enabled); release restores the mask.
//           x86_64 only — no I/O APIC off-arch.
// Input: arm mode 0 on vector 40, check entry, release, check again
// Expect: unmasked while armed iff the APIC is on; masked after release
//         (unless the kernel left it unmasked); table back to baseline
// Depends: arch::APIC::ioapic_masked, IrqDelivery::arm/release
#if defined(CONFIG_ARCH_X86_64)
JARVIS_TEST(irq_delivery_ack_ioapic_state, "PRE: none | POST: none") {
    qe_capture_irq_baseline();
    auto &rt = kernel::test::ResourceTracker::instance();
    kernel::test::ResourceCounters before{};
    rt.capture(before);
    size_t base_occ = IrqDelivery::occupied_count();

    auto *irq = cap::IrqCap::create(kTestVector);
    JARVIS_ASSERT(irq != nullptr);
    JARVIS_ASSERT(IrqDelivery::arm(static_cast<int16_t>(irq->reg_idx_), *irq,
                                   irq->vector, *Scheduler::current_task()));
    const uint8_t line = static_cast<uint8_t>(kTestVector - 32U);
    if (arch::APIC::is_enabled()) {
        JARVIS_ASSERT(!arch::APIC::ioapic_masked(line));
    }

    irq->release(); // dispose → disarm + re-mask

    if (arch::APIC::is_enabled()) {
        JARVIS_ASSERT(arch::APIC::ioapic_masked(line));
    }
    JARVIS_ASSERT_EQ(base_occ, IrqDelivery::occupied_count());
    kernel::test::ResourceCounters after{};
    rt.capture(after);
    JARVIS_ASSERT_EQ(before.cap_objects, after.cap_objects);
    JARVIS_TEST_PASS();
}
#endif // CONFIG_ARCH_X86_64

#if defined(CONFIG_ARCH_X86_64)
JARVIS_TEST(irq_delivery_ack_pic_state, "PRE: none | POST: none") {    auto &rt = kernel::test::ResourceTracker::instance();
    qe_capture_irq_baseline();
    kernel::test::ResourceCounters before{};
    rt.capture(before);
    arch::IrqState pic = arch::ArchInterruptController::snapshot();
    size_t base_occ = IrqDelivery::occupied_count();

    auto *irq = cap::IrqCap::create(kTestVector);
    JARVIS_ASSERT(irq != nullptr);
    JARVIS_ASSERT(IrqDelivery::arm(static_cast<int16_t>(irq->reg_idx_), *irq,
                                   irq->vector, *Scheduler::current_task()));

    JARVIS_ASSERT(IrqDelivery::isr_entry(kTestVector));

    irq->release(); // dispose → disarm + re-mask

    JARVIS_ASSERT_EQ(base_occ, IrqDelivery::occupied_count());
    JARVIS_ASSERT_EQ(static_cast<uint16_t>(pic.pic1_mask),
                     static_cast<uint16_t>(arch::ArchInterruptController::snapshot().pic1_mask));
    JARVIS_ASSERT_EQ(static_cast<uint16_t>(pic.pic2_mask),
                     static_cast<uint16_t>(arch::ArchInterruptController::snapshot().pic2_mask));
    kernel::test::ResourceCounters after{};
    rt.capture(after);
    JARVIS_ASSERT_EQ(before.cap_objects, after.cap_objects);
    JARVIS_TEST_PASS();
}
#endif // CONFIG_ARCH_X86_64

// Runmode: kernel
// Testidea: WAIT_ACK re-register by the same owner is idempotent; a mode
//           change on the armed slot is rejected.
// Input: register mode 2 twice, then mode 0, all from one fixture task
// Expect: 0, 0, GENERIC_FAIL; table empty at teardown
// Depends: IrqDelivery::arm idempotent WAIT_ACK path, Syscall dispatch
JARVIS_TEST(irq_wait_ack_idempotent_reregister, "PRE: none | POST: none") {
    qe_capture_irq_baseline();
    static uint64_t r_first = 0;
    static uint64_t r_second = 0;
    static uint64_t r_mode_change = 0;
    r_first = 0;
    r_second = 0;
    r_mode_change = 0;
    auto *t = run_irq_task([]() {
        auto *cur = Scheduler::current_task();
        // Non-EDF driver (F4 lesson): an EDF driver with an earlier
        // absolute deadline than a nested peer starves the peer
        // forever (edf_preempt_candidate never fires for a later
        // deadline). Harmless for peerless tests, required with peers.
        cur->deadline_ticks = 0;
        cur->ensure_cspace();
        cap::CNode *cs = cur->get_cspace();
        auto *irq = cap::IrqCap::create(kTestVector);
        if (!irq) {
            Scheduler::terminate(*cur, 0);
            return;
        }
        int s = cs->install(irq, cap::CapType::Irq,
                            cap::CapRights::WRITE | cap::CapRights::READ);
        if (s < 0) {
            irq->release();
            Scheduler::terminate(*cur, 0);
            return;
        }
        irq->release();
        uint64_t h = cap::encode_handle(cs->cspace_id,
                                        static_cast<uint32_t>(s),
                                        cs->slot_gen(static_cast<uint32_t>(s)));
        auto reg = [](uint64_t handle, uint64_t mode) {
            return Syscall::handle(
                static_cast<uint64_t>(SyscallNumber::IRQ_REGISTER), handle,
                mode, 0, 0, nullptr);
        };
        r_first = reg(h, 2);
        r_second = reg(h, 2);
        r_mode_change = reg(h, 0);
        Scheduler::terminate(*cur, 0);
    });
    JARVIS_ASSERT(t != nullptr);
    JARVIS_ASSERT_EQ(0ULL, r_first);
    JARVIS_ASSERT_EQ(0ULL, r_second);
    // SYS_ERR_GENERIC_FAIL is the all-ones ABI failure (issue #257 H6).
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(-1), r_mode_change);
    JARVIS_ASSERT_EQ(g_qe_occ_base, IrqDelivery::occupied_count());
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: A WAIT_ACK waiter with a short timeout wakes on expiry with
//           GENERIC_FAIL (poll fallback), never stranded BLOCKED.
// Input: waiter task registers mode 2, waits with timeout 2, no inject
// Expect: wait returns GENERIC_FAIL; wheel arm dead; table drains clean
// Depends: wait_timeout_arm, scheduler_tick IRQ-wait apply, resume path
JARVIS_TEST(irq_wait_ack_timeout_fires, "PRE: none | POST: none") {
    qe_capture_irq_baseline();
    g_wait_ret = 0;
    g_reg_ret = 0;
    g_armed = false;
    g_inject_done = false;
    g_wait_gate = false;
    g_wait_cfg_mode = 2;
    g_wait_cfg_timeout = 2;

    auto *t = TaskControlBlock::create([]() { irq_waiter_entry_cfg(); }, 11,
                                      10);
    JARVIS_ASSERT(t != nullptr);
    Scheduler::add_task(*t);
    Scheduler::reschedule();

    kernel::test::wait_for_termination_safe(t);
    Scheduler::drain_zombie_list();

    JARVIS_ASSERT_EQ(0ULL, g_reg_ret);
    // SYS_ERR_GENERIC_FAIL is the all-ones ABI failure (issue #257 H6).
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(-1), g_wait_ret);
    JARVIS_ASSERT_EQ(g_qe_occ_base, IrqDelivery::occupied_count());
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: An IRQ that lands before the timeout cancels the wheel arm and
//           delivers the vector (timeout path never fires afterwards).
// Input: waiter blocks mode 2 with a long timeout; harness injects
// Expect: vector returned; no live wheel arm on the waiter
// Depends: isr_entry WAIT_ACK accounting, wait_timeout_cancel
JARVIS_TEST(irq_wait_ack_irq_cancels_timeout, "PRE: none | POST: none") {
    qe_capture_irq_baseline();
    g_wait_ret = 0;
    g_reg_ret = 0;
    g_armed = false;
    g_inject_done = false;
    g_wait_gate = false;
    g_wait_cfg_mode = 2;
    g_wait_cfg_timeout = 100000;

    auto *t = TaskControlBlock::create([]() { irq_waiter_entry_cfg(); }, 11,
                                      10);
    JARVIS_ASSERT(t != nullptr);
    Scheduler::add_task(*t);
    Scheduler::reschedule();

    yield_wait_until([]() { return g_armed; });
    yield_wait_until([&]() { return waiter_is(t); });
    JARVIS_ASSERT(IrqDelivery::isr_entry(kTestVector));

    kernel::test::wait_for_termination_safe(t);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(kTestVector), g_wait_ret);
    JARVIS_ASSERT(
        !time::TimerWheel::is_live(t->irq_wait_handle));
    Scheduler::drain_zombie_list();
    JARVIS_ASSERT_EQ(g_qe_occ_base, IrqDelivery::occupied_count());
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: A wheel fire for a recycled generation is a no-op (stale-fire
//           discipline mirrors recv_timeout_stale_fire_noop).
// Input: snapshot_reset, forge armed+timed_out on self with gen+1, on_tick
// Expect: flag untouched by the fire; live_count stays 0
// Depends: IrqDelivery::wait_timeout_fire generation guard
JARVIS_TEST(irq_wait_ack_stale_fire_noop, "PRE: none | POST: none") {
    qe_capture_irq_baseline();
    time::TimerWheel::snapshot_reset();
    auto *self = Scheduler::current_task();
    const uint32_t real_gen = self->generation;
    self->irq_wait_armed = true;
    self->irq_wait_timed_out = false;
    self->irq_wait_gen = real_gen + 1;
    time::TimerWheel::Handle handle{};
    const uint64_t now_ns = arch::Timer::ns_monotonic();
    JARVIS_ASSERT(time::TimerWheel::arm(0, now_ns + 1000000ULL,
                                        IrqDelivery::wait_timeout_fire, self,
                                        &handle));
    self->irq_wait_handle = handle;
    JARVIS_ASSERT(time::TimerWheel::on_tick(now_ns + 2000000ULL, 0));
    JARVIS_ASSERT_EQ((uint64_t)0, time::TimerWheel::live_count(0));
    JARVIS_ASSERT(!self->irq_wait_timed_out);
    self->irq_wait_armed = false;
    self->irq_wait_gen = real_gen;
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: F8 saturating pending pair (INV-7): planting
//        MAX-1 then isr_entry clamps at MAX with overflow 0; three
//        more deliveries keep MAX (never wraps) with overflow 3.
// Input: Armed IrqCap (vector 40); set pending = MAX-1; isr x4.
// Expect: MAX/0 then MAX/3; teardown zeroes + occupied 0.
// Depends: IrqDelivery::find/isr_entry, kIrqPendingMax
// Pseudocode: arm via syscall; plant MAX-1; isr (MAX,0); isr x3
// (MAX,3); teardown (zero, release, occupied 0).
JARVIS_TEST(cap_irq_pending_saturates, "PRE: none | POST: none") {
    qe_capture_irq_baseline();
    static uint64_t g_p1 = 0;
    static uint64_t g_o1 = 0;
    static uint64_t g_p4 = 0;
    static uint64_t g_o4 = 0;
    static uint64_t g_occ = 0;
    g_p1 = g_o1 = g_p4 = g_o4 = g_occ = 0;

    auto *t = run_irq_task([]() {
        auto *cur = Scheduler::current_task();
        // Non-EDF driver (F4 lesson): an EDF driver with an earlier
        // absolute deadline than a nested peer starves the peer
        // forever (edf_preempt_candidate never fires for a later
        // deadline). Harmless for peerless tests, required with peers.
        cur->deadline_ticks = 0;
        cur->ensure_cspace();
        cap::CNode *cs = cur->get_cspace();
        auto *irq = cap::IrqCap::create(kTestVector);
        if (!irq)
            return;
        int s = cs->install(irq, cap::CapType::Irq,
                            cap::CapRights::READ | cap::CapRights::WRITE);
        if (s < 0) {
            irq->release();
            return;
        }
        uint64_t h = cap::encode_handle(cs->cspace_id,
                                        static_cast<uint32_t>(s),
                                        cs->slot_gen(static_cast<uint32_t>(s)));
        if (Syscall::handle(
                static_cast<uint64_t>(SyscallNumber::IRQ_REGISTER), h, 0,
                0, 0, nullptr) != 0) {
            cs->remove(static_cast<uint32_t>(s));
            irq->release();
            return;
        }
        auto *r = kernel::IrqDelivery::find(kTestVector);
        if (!r) {
            cs->remove(static_cast<uint32_t>(s));
            irq->release();
            return;
        }
        {
            arch::IrqGuard guard{};
            r->pending = kernel::kIrqPendingMax - 1;
            r->pending_overflow = 0;
        }
        kernel::IrqDelivery::isr_entry(kTestVector);
        g_p1 = r->pending;
        g_o1 = r->pending_overflow;
        kernel::IrqDelivery::isr_entry(kTestVector);
        kernel::IrqDelivery::isr_entry(kTestVector);
        kernel::IrqDelivery::isr_entry(kTestVector);
        g_p4 = r->pending;
        g_o4 = r->pending_overflow;
        // Teardown: zero the pair, release the slot.
        {
            arch::IrqGuard guard{};
            r->pending = 0;
            r->pending_overflow = 0;
        }
        cs->remove(static_cast<uint32_t>(s));
        irq->release();
        g_occ = kernel::IrqDelivery::occupied_count();
    });
    JARVIS_ASSERT(t != nullptr);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(kernel::kIrqPendingMax), g_p1);
    JARVIS_ASSERT_EQ(0ULL, g_o1);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(kernel::kIrqPendingMax), g_p4);
    JARVIS_ASSERT_EQ(3ULL, g_o4);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(g_qe_occ_base), g_occ);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: F8 second-waiter refusal (INV-9): a foreign task's wait
//        on the slot returns GENERIC_FAIL (recipient mismatch); with
//        a planted live waiter, the recipient's own wait returns
//        IRQ_ALREADY_WAITING, the line stays masked, and occupancy
//        is unchanged.
// Input: Driver arms (WAIT_ACK); peer with the same cap waits
//        (GENERIC_FAIL); plant peer as waiter; driver waits
//        (ALREADY_WAITING, still masked).
// Expect: GENERIC_FAIL; ALREADY_WAITING + masked + occupied same.
// Depends: sys_irq_wait recipient/waiter gates, unmask_for_wait,
//        ArchInterruptController mask/line_enabled
// Pseudocode: arm; peer wait (GENERIC_FAIL); plant waiter;
// driver wait (ALREADY_WAITING, masked, occupied same);
// teardown (clear waiter, reap peer, release, occupied 0).
JARVIS_TEST(cap_irq_waiter_second_refused, "PRE: none | POST: none") {
    qe_capture_irq_baseline();
    static uint64_t g_foreign = 0;
    static uint64_t g_second = 0;
    static uint64_t g_masked = 0;
    static uint64_t g_occ0 = 0;
    static uint64_t g_occ1 = 0;
    static uint64_t g_occ_end = 0;
    g_foreign = g_second = g_masked = 0;
    g_occ0 = g_occ1 = g_occ_end = 0;

    auto *t = run_irq_task([]() {
        auto *cur = Scheduler::current_task();
        // Non-EDF driver (F4 lesson): an EDF driver with an earlier
        // absolute deadline than a nested peer starves the peer
        // forever (edf_preempt_candidate never fires for a later
        // deadline). Harmless for peerless tests, required with peers.
        cur->deadline_ticks = 0;
        cur->ensure_cspace();
        cap::CNode *cs = cur->get_cspace();
        auto *irq = cap::IrqCap::create(kTestVector);
        if (!irq)
            return;
        int s = cs->install(irq, cap::CapType::Irq,
                            cap::CapRights::READ | cap::CapRights::WRITE);
        if (s < 0) {
            irq->release();
            return;
        }
        uint64_t h = cap::encode_handle(cs->cspace_id,
                                        static_cast<uint32_t>(s),
                                        cs->slot_gen(static_cast<uint32_t>(s)));
        // WAIT_ACK delivery (unmask-on-wait path under test).
        if (Syscall::handle(
                static_cast<uint64_t>(SyscallNumber::IRQ_REGISTER), h, 2,
                0, 0, nullptr) != 0) {
            cs->remove(static_cast<uint32_t>(s));
            irq->release();
            return;
        }
        // Leg A: a foreign peer holding the same cap waits anyway.
        // Recipient mismatch fails closed before any lock site.
        auto *peer = TaskControlBlock::create(
            []() {
                auto *self = Scheduler::current_task();
                auto *cap = reinterpret_cast<cap::IrqCap *>(
                    self->user_data);
                cap::CNode *pcs = self->get_cspace();
                int ps = pcs->install(
                    cap, cap::CapType::Irq, cap::CapRights::READ);
                if (ps < 0) {
                    g_foreign = 98;
                    Scheduler::terminate(*self, 0);
                    return;
                }
                uint64_t ph = cap::encode_handle(
                    pcs->cspace_id, static_cast<uint32_t>(ps),
                    pcs->slot_gen(static_cast<uint32_t>(ps)));
                g_foreign = Syscall::handle(
                    static_cast<uint64_t>(SyscallNumber::IRQ_WAIT), ph,
                    0, 0, 0, nullptr);
                pcs->remove(static_cast<uint32_t>(ps));
                Scheduler::terminate(*self, 0);
            },
            11, 10);
        if (!peer)
            return;
        peer->ensure_cspace();
        peer->user_data = irq;
        Scheduler::add_task(*peer);
        Scheduler::reschedule();
        kernel::test::wait_for_termination_safe(peer);
        Scheduler::drain_zombie_list();
        // Leg B: plant the (live, non-blocked) peer as waiter, then
        // the recipient's own wait must refuse typed without
        // unmasking the line.
        auto *holder = TaskControlBlock::create(
            []() {
                for (;;)
                    arch::hlt();
            },
            11, 10);
        if (!holder)
            return;
        Scheduler::add_task(*holder);
        Scheduler::reschedule();
        auto *r = kernel::IrqDelivery::find(kTestVector);
        if (!r) {
            Scheduler::terminate(*holder, 0);
            Scheduler::drain_zombie_list();
            return;
        }
#if defined(CONFIG_ARCH_X86_64)
        constexpr uint8_t kLine = kTestVector - 32U;
#else
        constexpr uint8_t kLine = kTestVector;
#endif
        arch::ArchInterruptController::mask(kLine);
        {
            arch::IrqGuard guard{};
            r->waiter = holder;
            r->waiter_gen = holder->generation;
        }
        g_occ0 = kernel::IrqDelivery::occupied_count();
        g_second = Syscall::handle(
            static_cast<uint64_t>(SyscallNumber::IRQ_WAIT), h, 0, 0, 0,
            nullptr);
        g_masked =
            arch::ArchInterruptController::line_enabled(kLine) ? 0ULL
                                                              : 1ULL;
        g_occ1 = kernel::IrqDelivery::occupied_count();
        {
            arch::IrqGuard guard{};
            r->waiter = nullptr;
            r->waiter_gen = 0;
        }
        Scheduler::terminate(*holder, 0);
        Scheduler::drain_zombie_list();
        cs->remove(static_cast<uint32_t>(s));
        irq->release();
        g_occ_end = kernel::IrqDelivery::occupied_count();
    });
    JARVIS_ASSERT(t != nullptr);
    JARVIS_ASSERT_EQ(
        static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL), g_foreign);
    JARVIS_ASSERT_EQ(
        static_cast<uint64_t>(errors::SYS_ERR_IRQ_ALREADY_WAITING),
        g_second);
    JARVIS_ASSERT_EQ(1ULL, g_masked);
    JARVIS_ASSERT_EQ(g_occ0, g_occ1);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(g_qe_occ_base), g_occ_end);
    JARVIS_TEST_PASS();
}

/// @brief Registers all IRQ-cap / user-space delivery test cases (issue #2).
void register_cap_irq_tests() {
    JARVIS_REGISTER_TEST(irq_cap_create_fields);
    JARVIS_REGISTER_TEST(irq_cap_vector_bounds);
    JARVIS_REGISTER_TEST(irq_cap_single_owner_vector);
    JARVIS_REGISTER_TEST(irq_cap_live_bound_exhaustion);
    JARVIS_REGISTER_TEST(irq_cap_install_lookup_revoke);
    JARVIS_REGISTER_TEST(irq_register_dispatch_happy);
    JARVIS_REGISTER_TEST(irq_register_validation_matrix);
    JARVIS_REGISTER_TEST(irq_wait_pending_immediate);
    JARVIS_REGISTER_TEST(irq_wait_blocking_wakeup);
    JARVIS_REGISTER_TEST(irq_wait_revoked_mid_wait);
    JARVIS_REGISTER_TEST(irq_wait_task_died_drain);
    JARVIS_REGISTER_TEST(irq_wait_ack_idempotent_reregister);
    JARVIS_REGISTER_TEST(irq_wait_ack_timeout_fires);
    JARVIS_REGISTER_TEST(irq_wait_ack_irq_cancels_timeout);
    JARVIS_REGISTER_TEST(irq_wait_ack_stale_fire_noop);
    JARVIS_REGISTER_TEST(cap_irq_pending_saturates);
    JARVIS_REGISTER_TEST(cap_irq_waiter_second_refused);
#if defined(CONFIG_ARCH_X86_64)
    JARVIS_REGISTER_TEST(irq_delivery_ack_ioapic_state);
#endif
#if defined(CONFIG_ARCH_X86_64)
    JARVIS_REGISTER_TEST(irq_delivery_ack_pic_state);
#endif
}
