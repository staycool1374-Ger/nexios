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

/// @file test_tls.cpp
/// @brief TLS_SET(85) + TLS-on-context-switch tests (issue #74).  DRIVEN:
///        every syscall is invoked by a REAL dispatched kernel task so
///        syscall_task() resolves genuinely (test_syscall.cpp pattern).
///        Publish/apply mechanics use synthetic-user tasks (is_user_ set on
///        a kernel-context TCB): a C++ lambda cannot run as a true userspace
///        task (test_ipc_blocking.cpp documents the constraint), and the
///        validation/publish paths key off the flag + page-table fields the
///        test controls.  Full ring-3 acceptance belongs to #75 (crt0 calls
///        TLS_SET through the real gate).

#include <test.hpp>
#include <logger.hpp>
#include <scope_guard.hpp>
#include <kernel/syscall/syscall.hpp>
#include <kernel/syscall/syscall_errors.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/arch/hal/irq_guard.hpp>
#include <kernel/arch/msr.hpp>
#include <kernel/arch/io.hpp>
#include <kernel/arch/timer.hpp>
#include <kernel/elf/elf_loader.hpp>
#include <kernel/memory/vmm.hpp>
#include <kernel/vfs/vfs.hpp>
#include <kernel/test/test_isolate.hpp>
#include <kernel/nexios_config.h>
#include <constants.hpp>
#include "test_sched_helpers.hpp"

using namespace kernel;

namespace {

// Create a REAL kernel task, dispatch it, and wait for genuine
// termination (test_syscall.cpp run_syscall_task pattern, local copy).
TaskControlBlock *run_tls_task(void (*entry)()) {
    auto *t = TaskControlBlock::create(entry, 11, 10);
    if (t == nullptr)
        return nullptr;
    Scheduler::add_task(*t);
    Scheduler::reschedule();
    kernel::test::wait_for_termination_safe(t);
    return t;
}

void release_tls_task(TaskControlBlock *t) {
    if (t == nullptr)
        return;
    kernel::test::terminate_if_live(t);
    Scheduler::drain_zombie_list();
}

// Live TLS register readback, per arch (x86_64 FS_BASE, aarch64
// TPIDR_EL0, riscv64 tp).  Test-context reads are unprivileged-safe:
// RDMSR/MRS/MV execute fine in ring 0; user tasks use the same.
uint64_t read_live_tls() {
#if defined(CONFIG_ARCH_X86_64)
    return arch::rdmsr(arch::MSR_FS_BASE);
#elif defined(CONFIG_ARCH_AARCH64)
    uint64_t v = 0;
    asm volatile("mrs %0, tpidr_el0" : "=r"(v));
    return v;
#elif defined(CONFIG_ARCH_RISCV64)
    uint64_t v = 0;
    asm volatile("mv %0, tp" : "=r"(v));
    return v;
#else
    return 0;
#endif
}

// Live TLS register clear (test hygiene: leave no stale base behind).
void write_live_tls(uint64_t v) {
#if defined(CONFIG_ARCH_X86_64)
    arch::wrmsr(arch::MSR_FS_BASE, v);
#elif defined(CONFIG_ARCH_AARCH64)
    asm volatile("msr tpidr_el0, %0" : : "r"(v) : "memory");
#elif defined(CONFIG_ARCH_RISCV64)
    asm volatile("mv tp, %0" : : "r"(v) : "memory");
#else
    (void)v;
#endif
}

uint64_t tls_call(uint64_t base) {
    return Syscall::handle(static_cast<uint64_t>(SyscallNumber::TLS_SET),
                           base, 0, 0, 0, nullptr);
}

constexpr uint64_t tls_invalid_code() {
    return static_cast<uint64_t>(0) -
           static_cast<uint64_t>(errors::SYS_ERR_TLS_INVALID_BASE);
}

#if defined(CONFIG_ARCH_X86_64)
constexpr uint64_t k_tls_base = 0x00007FFF00000000ULL;
constexpr uint64_t k_tls_noncanonical = 0x0000800000000000ULL;
#elif defined(CONFIG_ARCH_AARCH64)
constexpr uint64_t k_tls_base = 0x0000FFF000000000ULL;
constexpr uint64_t k_tls_noncanonical = 0xFFFF000000000000ULL;
#elif defined(CONFIG_ARCH_RISCV64)
constexpr uint64_t k_tls_base = 0x0000007F00000000ULL;
constexpr uint64_t k_tls_noncanonical = 0x0000008000000000ULL;
#else
constexpr uint64_t k_tls_base = 0x00007FFF00000000ULL;
constexpr uint64_t k_tls_noncanonical = 0x0000800000000000ULL;
#endif

void tls_yield() {
    Syscall::handle(static_cast<uint64_t>(SyscallNumber::YIELD), 0, 0,
                    0, 0, nullptr);
}

// One ping-pong participant body (file-static: task entries cannot
// capture). Warmup absorbs the stale-register first runs; then N
// asserted rounds. Any schedule interleaving is sound: each task only
// ever asserts its OWN base.
void tls_ping_body(uint64_t own, uint64_t &mismatch) {
    for (uint64_t i = 0; i < 3; ++i)
        tls_yield();
    for (uint64_t i = 0; i < 4; ++i) {
        if (read_live_tls() != own)
            ++mismatch;
        tls_yield();
    }
}

// Part-B dispatch constants: Kk runs above the prio-20 daemon band
// but below the 121-127 system band; one read then terminate.
constexpr uint64_t k_partb_kk_priority = 30;
constexpr uint64_t k_partb_max_attempts = 8;
constexpr uint64_t k_partb_tick_cap = 100;

} // namespace

// Runmode: kernel
// Testidea: TLS_SET(0) clears a previously set base, field and live.
// Input: Dispatched task sets a valid base, then TLS_SET(0).
// Expect: Both return 0; tls_base_==0; live register==0.
// Depends: Syscall TLS_SET (issue #74)
JARVIS_TEST(tls_set_zero_clears, "PRE: none | POST: none") {
    static uint64_t g_set_ret = 0;
    static uint64_t g_clr_ret = 0;
    static uint64_t g_field = 0;
    static uint64_t g_live = 0;

    auto *t = run_tls_task([]() {
        g_set_ret = tls_call(k_tls_base);
        g_clr_ret = tls_call(0);
        auto *c = Scheduler::current_task();
        g_field = (c != nullptr) ? c->tls_base_ : 1ULL;
        g_live = read_live_tls();
    });
    JARVIS_ASSERT(t != nullptr);
    JARVIS_ASSERT_EQ(0ULL, g_set_ret);
    JARVIS_ASSERT_EQ(0ULL, g_clr_ret);
    JARVIS_ASSERT_EQ(0ULL, g_field);
    JARVIS_ASSERT_EQ(0ULL, g_live);
    release_tls_task(t);
    Scheduler::drain_zombie_list();
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Non-canonical addresses fail closed with the dedicated code.
// Input: x86_64 0x0000800000000000 (48-bit non-canonical); aarch64 upper
//        nonzero; riscv64 bit39 set (passes LIMIT, fails Sv39 canonical).
// Expect: -SYS_ERR_TLS_INVALID_BASE; stored base unchanged (stays 0).
// Depends: Syscall TLS_SET validation (issue #74)
JARVIS_TEST(tls_set_rejects_noncanonical, "PRE: none | POST: none") {
    static uint64_t g_ret = 0;
    static uint64_t g_field = 0;

    auto *t = run_tls_task([]() {
        g_ret = tls_call(k_tls_noncanonical);
        auto *c = Scheduler::current_task();
        g_field = (c != nullptr) ? c->tls_base_ : 1ULL;
    });
    JARVIS_ASSERT(t != nullptr);
    JARVIS_ASSERT_EQ(tls_invalid_code(), g_ret);
    JARVIS_ASSERT_EQ(0ULL, g_field);
    release_tls_task(t);
    Scheduler::drain_zombie_list();
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Kernel-half addresses fail closed on every arch.
// Input: TLS_SET(0xFFFF800000000000) (canonical but kernel-half).
// Expect: -SYS_ERR_TLS_INVALID_BASE; stored base unchanged.
// Depends: Syscall TLS_SET user-half gate (issue #74, S1)
JARVIS_TEST(tls_set_rejects_kernel_half, "PRE: none | POST: none") {
    static uint64_t g_ret = 0;
    static uint64_t g_field = 0;

    auto *t = run_tls_task([]() {
        g_ret = tls_call(0xFFFF800000000000ULL);
        auto *c = Scheduler::current_task();
        g_field = (c != nullptr) ? c->tls_base_ : 1ULL;
    });
    JARVIS_ASSERT(t != nullptr);
    JARVIS_ASSERT_EQ(tls_invalid_code(), g_ret);
    JARVIS_ASSERT_EQ(0ULL, g_field);
    release_tls_task(t);
    Scheduler::drain_zombie_list();
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: A valid user-half base stores AND live-applies (setter runs
//           on the calling task: §13 crt0 TLS_SET-then-use needs this).
// Input: TLS_SET(k_tls_base) from the running task.
// Expect: Returns 0; tls_base_ reads back; live register equals base.
// Depends: Scheduler::set_tls_base_err live-apply (issue #74)
JARVIS_TEST(tls_set_accepts_user_half, "PRE: none | POST: none") {
    static uint64_t g_ret = 0;
    static uint64_t g_field = 0;
    static uint64_t g_live = 0;

    auto *t = run_tls_task([]() {
        g_ret = tls_call(k_tls_base);
        auto *c = Scheduler::current_task();
        g_field = (c != nullptr) ? c->tls_base_ : 0ULL;
        g_live = read_live_tls();
    });
    JARVIS_ASSERT(t != nullptr);
    JARVIS_ASSERT_EQ(0ULL, g_ret);
    JARVIS_ASSERT_EQ(k_tls_base, g_field);
    JARVIS_ASSERT_EQ(k_tls_base, g_live);
    write_live_tls(0);
    release_tls_task(t);
    Scheduler::drain_zombie_list();
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: clone() inherits the parent's TLS base (userspace re-sets).
// Input: Dispatched parent sets base, clones, reads child field.
// Expect: Child tls_base_ == parent base.
// Depends: TaskControlBlock::clone inherit (issue #74)
JARVIS_TEST(tls_clone_inherits, "PRE: none | POST: none") {
    static uint64_t g_set_ret = 0;
    static uint64_t g_child_base = 0;

    auto *t = run_tls_task([]() {
        g_set_ret = tls_call(k_tls_base);
        // clone() builds the child iret frame from regs[] — pass a
        // synthetic per-arch frame (test_sched_helpers pattern), never null.
        // Frame shape is per-arch (issues #104/#204/#215): clone() reads up
        // to regs[21] on x86_64, regs[33] on aarch64, regs[36] on riscv64 —
        // undersizing over-reads the stack. Content is irrelevant here
        // (only tls_base_ inheritance is asserted).
#if defined(CONFIG_ARCH_X86_64)
        uint64_t regs[22] = {};
        regs[17] = 0x1000;
        regs[18] = arch::SEG_USER_CODE;
        regs[19] = arch::RFLAGS_DEFAULT;
        regs[20] = 0x80000000;
        regs[21] = arch::SEG_USER_DATA;
#else
        uint64_t regs[37] = {};
        test::make_synthetic_clone_frame(regs);
#endif
        auto *c = TaskControlBlock::clone(regs);
        if (c != nullptr) {
            g_child_base = c->tls_base_;
            kernel::test::terminate_and_drain(*c);
        }
    });
    JARVIS_ASSERT(t != nullptr);
    JARVIS_ASSERT_EQ(0ULL, g_set_ret);
    JARVIS_ASSERT_EQ(k_tls_base, g_child_base);
    write_live_tls(0);
    release_tls_task(t);
    Scheduler::drain_zombie_list();
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: TaskFields capture/restore round-trips tls_base_ (snapshot
//           parity: the field rides the existing POD machinery).
// Input: Capture all fields, mutate current base, restore, read back.
// Expect: Restored base equals the captured (pre-mutation) value.
// Depends: Scheduler::capture/restore_task_fields (issue #74)
JARVIS_TEST(tls_snapshot_parity, "PRE: none | POST: none") {
    static Scheduler::TaskFields s_fields[CONFIG_MAX_TASKS];
    static uint64_t g_before = 0;
    static uint64_t g_after = 0;

    auto *cur = Scheduler::current_task();
    JARVIS_ASSERT(cur != nullptr);
    g_before = cur->tls_base_;
    Scheduler::capture_task_fields(s_fields);
    cur->tls_base_ = k_tls_base;
    Scheduler::restore_task_fields(s_fields);
    g_after = cur->tls_base_;
    JARVIS_ASSERT_EQ(g_before, g_after);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: TLS_SET stays out of the FAST mask and dispatches FULL.
// Input: Assert bit 85 clear in SYSCALL_FAST_MASK; call via handle().
// Expect: Mask bit clear; handle(TLS_SET, valid) returns 0 (FULL path).
// Depends: Tiered dispatch INV (fastpath §3-4, issue #92)
JARVIS_TEST(tls_not_fast, "PRE: none | POST: none") {
    static uint64_t g_ret = 0;
    static bool g_mask_clear = false;

    g_mask_clear =
        ((Syscall::SYSCALL_FAST_MASK >> 85) & 1U) == 0U;
    auto *t = run_tls_task([]() {
        g_ret = tls_call(k_tls_base);
    });
    JARVIS_ASSERT(t != nullptr);
    JARVIS_ASSERT(g_mask_clear);
    JARVIS_ASSERT_EQ(0ULL, g_ret);
    write_live_tls(0);
    release_tls_task(t);
    Scheduler::drain_zombie_list();
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Site-1 publish observed through REAL dispatch (reschedule()
//           only sets need_resched; the tick arms via switch_to_task).
//           Part A: a synthetic-user task observes its live base after
//           genuine dispatch. Part B: a kernel task carrying a nonzero
//           field must publish 0 — observed at Kk's own dispatch entry.
//           The Kk-entry expectation is arch-shaped (issue #633):
//           x86_64/aarch64 expect X (zero arms a skip, stale FS_BASE /
//           TPIDR_EL0 survives: isr_stubs.asm:451, vectors.S:371);
//           riscv64 expects 0 (tp restored from the fresh Kk frame:
//           syscall_entry.S:474-475,514). The no-leak invariant
//           (live != k_base_b) holds on every arch.
//           The set->observe window runs under IrqGuard (#633): the
//           harness sits below daemon priority, so an untimely tick
//           lets a prio-20 daemon publish over X between tls_call and
//           the read (load-correlated budget exhaustion). Frozen ticks
//           make a non-X read mean a real publish defect, not noise.
//           The leak signature is live==k_base_b at Kk entry.
// Input: Ku (synthetic-user, base B) records live FS on dispatch; then
//        harness sets live X and dispatches kernel Kk (field B).
// Expect: Ku observed B; Kk entry reads k_partb_expected (X except
//         riscv64, where 0); live != k_base_b on every arch;
//         x86_64 GS_BASE unchanged.
// Depends: switch_to_task publish via tick path (issue #74)
JARVIS_TEST(tls_publish_applies, "PRE: none | POST: none") {
    static uint64_t g_user_live = 0;
    static uint64_t g_live_after = 0;
    static uint64_t g_gs_same = 0;

    // Part-B bases must pass the TLS_SET user-half gate on every arch
    // (sys_tls_set: x86_64 canonical + 47-bit limit; riscv64 Sv39
    // bits[63:39]==0 + limit — the old 0x7A7x values are non-canonical
    // under Sv39 so the rv64 call failed closed; mirrors the per-arch
    // k_tls_base convention above).
#if defined(CONFIG_ARCH_RISCV64)
    constexpr uint64_t k_base_b = 0x0000007E00000000ULL;
    constexpr uint64_t k_base_x = 0x0000007F00000000ULL;
#else
    constexpr uint64_t k_base_b = 0x00007A7400000000ULL;
    constexpr uint64_t k_base_x = 0x00007A7500000000ULL;
#endif
    // Part-B expectation is arch-shaped (issue #633): zero-publish is
    // universal, but only the restore differs. x86_64/aarch64 arm a skip
    // on zero, so stale FS_BASE/TPIDR_EL0 (=X) survives the kernel-task
    // entry (isr_stubs.asm:451 jz .tls_done, vectors.S:371 cbz x3, 8f);
    // riscv64 tp is a GPR restored from the fresh Kk trap frame
    // (syscall_entry.S:474-475 beqz + :514 ld), which carries TP = 0.
    // Forcing X on rv64 would preserve a user tp across a kernel
    // dispatch (leak direction), so 0 is correct there. The universal
    // no-leak invariant (live != k_base_b) holds on every arch.
#if defined(CONFIG_ARCH_RISCV64)
    constexpr uint64_t k_partb_expected = 0;
#else
    constexpr uint64_t k_partb_expected = k_base_x;
#endif
#if defined(CONFIG_ARCH_X86_64)
    uint64_t gs_before = arch::rdmsr(arch::MSR_GS_BASE);
#endif
    // JARVIS_ASSERT is a bare return: zero live TLS on every exit.
    auto tls_hygiene = ScopeGuard([&]() { write_live_tls(0); });
    auto *ku = TaskControlBlock::create(
        []() {
            g_user_live = read_live_tls();
        },
        12, 10);
    JARVIS_ASSERT(ku != nullptr);
    ku->is_user_ = true;
    ku->tls_base_ = k_base_b;
    Scheduler::add_task(*ku);
    kernel::test::wait_for_termination_safe(ku);
    JARVIS_ASSERT_EQ(k_base_b, g_user_live);
    ku->is_user_ = false;
    release_tls_task(ku);

    // Higher number wins: daemons at prio 20 outranked Kk at 12, so
    // the daemon's user dispatch published its base before Kk ran.
    // Kk now runs at k_partb_kk_priority (above the daemon band)
    // and the observation is taken at Kk's own dispatch entry;
    // anything after that read is irrelevant. live==k_base_b is a
    // deterministic leak; anything else (incl. 0 = never
    // dispatched) is daemon noise.
    static uint64_t g_live_at_kk = 0;
    g_live_after = 0;
    g_live_at_kk = 0;
    const uint64_t partb_tick0 = arch::Timer::ticks();
    unsigned partb_attempts = 0;
    uint64_t partb_first_noise = 0;
    unsigned partb_noise_iters = 0;
    while (partb_attempts < k_partb_max_attempts &&
           (arch::Timer::ticks() - partb_tick0) < k_partb_tick_cap) {
        ++partb_attempts;
        // #633: publish->observe under frozen ticks. tls_call stages X
        // and the check must see it: with IRQs held no timer tick can
        // dispatch a daemon in between, so a non-X read is a genuine
        // publish defect (or a never-dispatched 0), never load noise.
        // The pre-existing retry loop stays as defense in depth.
        bool partb_quiet = false;
        {
            arch::IrqGuard partb_guard{};
            JARVIS_ASSERT_EQ(0ULL, tls_call(k_base_x));
            partb_quiet = (read_live_tls() == k_base_x);
            if (!partb_quiet && partb_first_noise == 0)
                partb_first_noise = read_live_tls();
        }
        if (!partb_quiet) {
            ++partb_noise_iters;
            continue;
        }
        g_live_at_kk = 0;
        auto *kk = TaskControlBlock::create(
            []() {
                __atomic_store_n(&g_live_at_kk, read_live_tls(),
                                 __ATOMIC_RELEASE);
            },
            k_partb_kk_priority, 10);
        JARVIS_ASSERT(kk != nullptr);
        kk->tls_base_ = k_base_b;
        Scheduler::add_task(*kk);
        kernel::test::wait_for_termination_safe(kk);
        g_live_after =
            __atomic_load_n(&g_live_at_kk, __ATOMIC_ACQUIRE);
        release_tls_task(kk);
        if (g_live_after == k_partb_expected || g_live_after == k_base_b)
            break;
        if (partb_first_noise == 0)
            partb_first_noise = g_live_after;
        ++partb_noise_iters;
    }
    if (partb_noise_iters > 0 && g_live_after == k_partb_expected)
        Logger::raw_write("[TLS-RETRY] absorbed daemon noise\n");
    if (g_live_after != k_partb_expected) {
        Logger::raw_write("[TLS-PARTB] live=");
        Logger::print_hex(g_live_after);
        Logger::raw_write(" expected=");
        Logger::print_hex(k_partb_expected);
        Logger::raw_write(" leak=");
        Logger::print_hex(k_base_b);
        Logger::raw_write(" first_noise=");
        Logger::print_hex(partb_first_noise);
        Logger::raw_write(" attempts=");
        Logger::print_dec(partb_attempts);
        Logger::raw_write(" ticks=");
        Logger::print_dec(arch::Timer::ticks() - partb_tick0);
        Logger::raw_write(" after=");
        Logger::print_hex(read_live_tls());
        Logger::raw_write("\n");
    }
#if defined(CONFIG_ARCH_X86_64)
    uint64_t gs_after = arch::rdmsr(arch::MSR_GS_BASE);
    g_gs_same = (gs_before == gs_after) ? 1ULL : 0ULL;
#else
    g_gs_same = 1ULL;
#endif
    Scheduler::drain_zombie_list();
    JARVIS_ASSERT_EQ(k_partb_expected, g_live_after);
    JARVIS_ASSERT(g_live_after != k_base_b);
    JARVIS_ASSERT_EQ(1ULL, g_gs_same);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: ACCEPTANCE — preemption ping-pong between two TLS-distinct
//           synthetic-user tasks: each always observes its own live base.
// Input: Tasks A/B (distinct bases) loop {assert live==own; YIELD} x4.
// Expect: Zero cross-observations across all preemptions.
// Depends: Publish + epilogue apply on every dispatch (issue #74)
JARVIS_TEST(tls_preemption_ping_pong, "PRE: none | POST: none") {
    static uint64_t g_mismatch = 0;
    static constexpr uint64_t k_base_a = 0x00007AA000000000ULL;
    static constexpr uint64_t k_base_b = 0x00007BB000000000ULL;

    auto *a = TaskControlBlock::create(
        []() {
            tls_ping_body(k_base_a, g_mismatch);
        },
        12, 10);
    auto *b = TaskControlBlock::create(
        []() {
            tls_ping_body(k_base_b, g_mismatch);
        },
        11, 10);
    JARVIS_ASSERT(a != nullptr);
    JARVIS_ASSERT(b != nullptr);
    a->is_user_ = true;
    a->tls_base_ = k_base_a;
    b->is_user_ = true;
    b->tls_base_ = k_base_b;
    Scheduler::add_task(*a);
    Scheduler::add_task(*b);
    kernel::test::wait_for_termination_safe(a);
    kernel::test::wait_for_termination_safe(b);
    JARVIS_ASSERT_EQ(0ULL, g_mismatch);
    a->is_user_ = false;
    b->is_user_ = false;
    write_live_tls(0);
    release_tls_task(a);
    release_tls_task(b);
    Scheduler::drain_zombie_list();
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Every cancel path leaves no stale TLS slot behind.
// Input: Publish a nonzero slot, drive cancel_pending_switch_cpu(0).
// Expect: Slot reads back 0.
// Depends: Cancel-path clears beside CR3 clears (issue #74, S2)
JARVIS_TEST(tls_cancel_clears_slot, "PRE: none | POST: none") {
    static uint64_t g_slot = 0;

    {
        arch::IrqGuard ig{};
        __atomic_store_n(&Scheduler::SwSlots::load_tls_from(),
                         0x00007A7400000000ULL, __ATOMIC_RELEASE);
        Scheduler::cancel_pending_switch_cpu(0);
        g_slot = __atomic_load_n(&Scheduler::SwSlots::load_tls_from(),
                                 __ATOMIC_ACQUIRE);
    }
    JARVIS_ASSERT_EQ(0ULL, g_slot);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: The second publish site (switch_away_from_terminating tick
//           path) publishes TLS end-to-end: a terminating driver arms to
//           a synthetic-user task that observes its live base.
//           NOTE (hang lesson): the driver must NOT return after arming —
//           the trampoline terminate() re-arms off a dying current task,
//           which would clobber this arm and strand the armed target
//           (marked RUNNING, never dispatched). The sanctioned sys_exit
//           never returns either. So D blocks itself post-arm (BLOCKED +
//           dequeued per §11.2, hlt) and is terminated from outside.
// Input: Driver D (prio 12) arms-away to V (prio 11, base B), then
//        self-blocks; V reads the live register on dispatch.
// Expect: V observed exactly B; slot consumed (0) afterwards.
// Depends: switch_away_from_terminating publish (issue #74)
JARVIS_TEST(tls_second_publish_site, "PRE: none | POST: none") {
    static constexpr uint64_t k_base_v = 0x00007CC000000000ULL;
    static uint64_t g_observed = 0;
    static uint64_t g_slot = 0;

    auto *v = TaskControlBlock::create(
        []() {
            // Tolerate pre-arm dispatch (V may run before D arms): retry
            // boundedly until the applied base appears. Bound is small:
            // same-prio FIFO guarantees D runs on V's first yield, so
            // the arm lands within a couple of rounds (a large bound
            // burns minutes under TCG with zero added coverage).
            for (uint64_t i = 0; i < 20; ++i) {
                uint64_t live = read_live_tls();
                if (live == k_base_v) {
                    g_observed = live;
                    return;
                }
                Syscall::handle(
                    static_cast<uint64_t>(SyscallNumber::YIELD), 0, 0,
                    0, 0, nullptr);
            }
        },
        11, 10);
    JARVIS_ASSERT(v != nullptr);
    v->is_user_ = true;
    v->tls_base_ = k_base_v;
    Scheduler::add_task(*v);

    auto *d = TaskControlBlock::create(
        []() {
            auto *self = Scheduler::current_task();
            JARVIS_ASSERT(self != nullptr);
            Scheduler::switch_away_from_terminating(*self);
            // Never return (see note above): self-block, terminated
            // from outside at teardown.
            {
                arch::IrqGuard ig{};
                self->state = TaskState::BLOCKED;
                Scheduler::dequeue_ready(*self);
            }
            for (;;)
                arch::hlt();
        },
        12, 10);
    JARVIS_ASSERT(d != nullptr);
    Scheduler::add_task(*d);
    kernel::test::wait_for_termination_safe(v);
    g_slot = __atomic_load_n(&Scheduler::SwSlots::load_tls_from(),
                             __ATOMIC_ACQUIRE);
    JARVIS_ASSERT_EQ(k_base_v, g_observed);
    JARVIS_ASSERT_EQ(0ULL, g_slot);
    v->is_user_ = false;
    write_live_tls(0);
    release_tls_task(d);
    release_tls_task(v);
    Scheduler::drain_zombie_list();
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Arch-portable stale-slot pin: publish nonzero via the C++
//           accessor, clear_switch_globals() must zero it (pins the
//           publish+arm atomicity invariant on non-x86 builds too; live
//           epilogue coverage awaits #28-family real-arch execution).
// Input: Store nonzero to load_tls_from, call clear_switch_globals().
// Expect: Slot reads back 0.
// Depends: clear_switch_globals TLS clear (issue #74)
JARVIS_TEST(tls_no_stale_slot_after_cancel, "PRE: none | POST: none") {
    static uint64_t g_slot = 0;

    {
        arch::IrqGuard ig{};
        __atomic_store_n(&Scheduler::SwSlots::load_tls_from(),
                         0x00007A7400000000ULL, __ATOMIC_RELEASE);
        Scheduler::clear_switch_globals();
        g_slot = __atomic_load_n(&Scheduler::SwSlots::load_tls_from(),
                                 __ATOMIC_ACQUIRE);
    }
    JARVIS_ASSERT_EQ(0ULL, g_slot);
    JARVIS_TEST_PASS();
}

#if defined(CONFIG_ARCH_X86_64)
// Issue #338 Ring-3 proof: the in-tree errno-probe ELF (embedded,
// x86_64 only — the initrd is not mounted in test boot) runs crt0's
// TLS_SET + the errno macro from userspace. A faulting TP (FSGSBASE
// off, unregistered block) dies before printing, so the exact marker
// plus clean exit proves the whole chain. Dispatched twice: the
// second task must also observe a zero-initialized cell (no
// cross-task contamination).
extern "C" {
extern const uint8_t _binary_errno_probe_img_start[];
extern const uint8_t _binary_errno_probe_img_end[];
}

namespace {

constexpr const char *kErrnoImagePath = "/tmp/errno_probe.elf";
constexpr const char *kErrnoStdoutPath = "/tmp/errno_stdout.txt";
constexpr uint64_t kErrnoJoinSpins = 10000000ULL;

uint64_t write_errno_image() {
    kernel::test::mark_vfs_touched();
    size_t size = static_cast<size_t>(_binary_errno_probe_img_end -
                                      _binary_errno_probe_img_start);
    if (size == 0)
        return 0;
    if (vfs::create(kErrnoImagePath, 0) != 0)
        return 0;
    vfs::Vnode *file = vfs::resolve(kErrnoImagePath);
    if (file == nullptr || file->ops == nullptr ||
        file->ops->write == nullptr) {
        vfs::unlink(kErrnoImagePath);
        return 0;
    }
    size_t off = 0;
    while (off < size) {
        size_t chunk = size - off;
        if (chunk > 4096)
            chunk = 4096;
        int64_t written = file->ops->write(
            *file, _binary_errno_probe_img_start + off, chunk, off);
        if (written <= 0) {
            vfs::unlink(kErrnoImagePath);
            return 0;
        }
        off += static_cast<size_t>(written);
    }
    return (off == size) ? size : 0ULL;
}

void cleanup_errno_files() {
    kernel::test::mark_vfs_touched();
    vfs::unlink(kErrnoImagePath);
    vfs::unlink(kErrnoStdoutPath);
}

bool errno_contains(const char *buf, const char *needle) {
    for (size_t i = 0; buf[i] != '\0'; ++i) {
        size_t j = 0;
        for (; needle[j] != '\0'; ++j) {
            if (buf[i + j] != needle[j])
                break;
        }
        if (needle[j] == '\0')
            return true;
    }
    return false;
}

// One dispatch: stage, load, wire stdout to a tmpfs capture, run to
// EXIT, read the marker back. Returns true on clean exit (code 0);
// fills capture (NUL-terminated, possibly truncated).
bool run_errno_probe(char *capture, size_t cap) {
    if (write_errno_image() == 0)
        return false;
    elf::ElfLoader::reset();
    if (elf::ElfLoader::request_load(kErrnoImagePath) !=
        elf::LoadResult::OK) {
        cleanup_errno_files();
        return false;
    }
    elf::ElfLoader::wait_loader_idle();
    TaskControlBlock *t = elf::ElfLoader::take_completed();
    if (t == nullptr || t->get_page_table() == 0 || !t->is_user_) {
        if (t != nullptr)
            elf::ElfLoader::destroy_completed_tcb(t);
        cleanup_errno_files();
        return false;
    }
    if (!t->fd_table.fds[1].used) {
        elf::ElfLoader::destroy_completed_tcb(t);
        cleanup_errno_files();
        return false;
    }
    kernel::test::mark_vfs_touched();
    if (vfs::create(kErrnoStdoutPath, 0) != 0) {
        elf::ElfLoader::destroy_completed_tcb(t);
        cleanup_errno_files();
        return false;
    }
    vfs::Vnode *stdout_vnode = vfs::resolve(kErrnoStdoutPath);
    if (stdout_vnode == nullptr) {
        elf::ElfLoader::destroy_completed_tcb(t);
        cleanup_errno_files();
        return false;
    }
    t->fd_table.fds[1].vnode = stdout_vnode;
    t->fd_table.fds[1].offset = 0;
    t->fd_table.fds[1].flags = 0;
    t->priority = 11;
    t->base_priority = 11;
    {
        arch::IrqGuard ig{};
        Scheduler::add_task(*t);
    }
    Scheduler::reschedule();
    for (uint64_t i = 0;
         i < kErrnoJoinSpins && t->state != TaskState::TERMINATED; ++i)
        arch::pause();
    bool clean = (t->state == TaskState::TERMINATED && t->exit_code == 0);
    size_t pos = 0;
    {
        vfs::Vnode *cap_file = vfs::resolve(kErrnoStdoutPath);
        if (cap_file != nullptr && cap_file->ops != nullptr &&
            cap_file->ops->read != nullptr) {
            while (pos + 1 < cap) {
                int64_t rd = cap_file->ops->read(
                    *cap_file, reinterpret_cast<uint8_t *>(capture + pos),
                    1, pos);
                if (rd <= 0)
                    break;
                pos += static_cast<size_t>(rd);
            }
        }
    }
    capture[pos] = '\0';
    if (TaskControlBlock::is_valid(t) &&
        (t->state != TaskState::TERMINATED || t->exit_code == 0))
        Scheduler::terminate(*t, 0);
    Scheduler::drain_zombie_list();
    cleanup_errno_files();
    return clean;
}

} // namespace
#endif // CONFIG_ARCH_X86_64

// Runmode: kernel
// Testidea: Issue #338 — thread-local errno works from Ring 3: crt0
//           publishes the block (TLS_SET), errno reads TP+0. The same
//           dispatch also covers issue #339 (in-tree strtok/strtok_r
//           from Ring 3 via the STRTOK_PROBE marker).
// Input: Dispatch the embedded probe twice; each run prints
//        ERRNO_PROBE: <fresh> <roundtrip> <cleared> + STRTOK_PROBE.
// Expect: Both runs exit 0 with "ERRNO_PROBE: 0 42 0" (fresh cell,
//        42 round-trips, write-back clears; second task unaffected
//        by the first) and "STRTOK_PROBE: 1" (a/b/c tokenized).
// Depends: CR4.FSGSBASE + crt0 TLS_SET + errno macro (issue #338);
//          strtok/strtok_r (issue #339)
JARVIS_TEST(tls_errno_ring3_cell, "PRE: vfsd | POST: none") {
#if defined(CONFIG_ARCH_X86_64)
    char first[64]{};
    char second[64]{};
    bool clean_first = run_errno_probe(first, sizeof(first));
    bool clean_second = run_errno_probe(second, sizeof(second));
    JARVIS_ASSERT(clean_first);
    JARVIS_ASSERT(clean_second);
    JARVIS_ASSERT(errno_contains(first, "ERRNO_PROBE: 0 42 0"));
    JARVIS_ASSERT(errno_contains(second, "ERRNO_PROBE: 0 42 0"));
    JARVIS_ASSERT(errno_contains(first, "STRTOK_PROBE: 1"));
    JARVIS_ASSERT(errno_contains(second, "STRTOK_PROBE: 1"));
#else
    // x86_64-only image (RDFSBASE proof runs on TCG-x86_64).
#endif
    JARVIS_TEST_PASS();
}

void register_tls_tests() {
    Logger::info("Registering TLS tests");
    JARVIS_REGISTER_TEST(tls_set_zero_clears);
    JARVIS_REGISTER_TEST(tls_set_rejects_noncanonical);
    JARVIS_REGISTER_TEST(tls_set_rejects_kernel_half);
    JARVIS_REGISTER_TEST(tls_set_accepts_user_half);
    JARVIS_REGISTER_TEST(tls_clone_inherits);
    JARVIS_REGISTER_TEST(tls_snapshot_parity);
    JARVIS_REGISTER_TEST(tls_not_fast);
    JARVIS_REGISTER_TEST(tls_publish_applies);
    JARVIS_REGISTER_TEST(tls_preemption_ping_pong);
    JARVIS_REGISTER_TEST(tls_cancel_clears_slot);
    JARVIS_REGISTER_TEST(tls_second_publish_site);
    JARVIS_REGISTER_TEST(tls_no_stale_slot_after_cancel);
#if defined(CONFIG_ARCH_X86_64)
    JARVIS_REGISTER_TEST(tls_errno_ring3_cell); // issue #338
#endif
}
