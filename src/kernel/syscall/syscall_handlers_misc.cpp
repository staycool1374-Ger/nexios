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

/// @file syscall_handlers_misc.cpp
/// @brief Syscall handlers for miscellaneous operations: yield, print,
/// get_ticks, exit, etc.

#include <kernel/proc/proc_svc.hpp>
#include <kernel/syscall/syscall.hpp>
#include <kernel/syscall/syscall_errors.hpp>
#include <kernel/kernel.hpp>
#include <kernel/syscall/syscall_helpers.hpp>
#include <kernel/log/dmesg.hpp>
#include <kernel/random.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/memory/checked_ptr.hpp>
#include <kernel/arch/timer.hpp>
#include <kernel/entropy/entropy_srv.hpp>
#include <kernel/log/log_srv.hpp>
#include <string.hpp>

// (The saved-stack accessor that fed the waitpid RAX override is gone:
// issue #614 moved that store into Scheduler::deliver_wait_status, whose
// shared wait_pid_slot proof owns the per-arch frame offsets.)
#include <kernel/arch/io.hpp>
#include <kernel/arch/rtc.hpp>
#include <kernel/time/rtc_client.hpp>
#include <kernel/time/timer_srv.hpp>
#include <kernel/sync/spinlock.hpp>
#include <kernel/sync/spinlock_guard.hpp>
#include <kernel/memory/checked_ptr.hpp>
#include <kernel/memory/pmm.hpp>
#include <kernel/memory/vmm.hpp>
#include <string.hpp>
#include <version.hpp>
#include <constants.hpp>

namespace kernel {

struct Timeval {
    int64_t tv_sec;
    int64_t tv_usec;
};

struct Utsname {
    char sysname[65];
    char nodename[65];
    char release[65];
    char version[65];
    char machine[65];
    char domainname[65];
};

uint64_t Syscall::sys_yield(uint64_t, uint64_t, uint64_t, uint64_t,
                            uint64_t *) {
    arch::io_wait();
    Scheduler::reschedule();
    return static_cast<uint64_t>(errors::SYS_ERR_OK);
}

uint64_t Syscall::sys_print(uint64_t, uint64_t, uint64_t, uint64_t,
                            uint64_t *) {
    return static_cast<uint64_t>(errors::SYS_ERR_OK);
}

uint64_t Syscall::sys_get_ticks(uint64_t, uint64_t, uint64_t, uint64_t,
                                uint64_t *) {
    return arch::Timer::ticks();
}

uint64_t Syscall::sys_getpid(uint64_t arg0, uint64_t arg1, uint64_t arg2,
                             uint64_t arg3, uint64_t *regs) {
    return proc::ProcSvc::getpid(arg0, arg1, arg2, arg3, regs);
}

uint64_t Syscall::sys_exit(uint64_t arg0, uint64_t, uint64_t, uint64_t,
                           uint64_t *) {
    auto *t = syscall_task();
    if (t) {
        t->state = TaskState::TERMINATED;
        t->exit_code = arg0;
        // User task-end report (user request): clean exit with return
        // code on dmesg + serial + framebuffer.  Gated inside on user
        // tasks outside test mode.
        report_user_task_end(*t, true, arg0, 0);

        // Issue #53: join-rendezvous handoff for terminating threads
        // (before the task leaves the CPU — the joiner may be anywhere).
        // No-ops for non-threads (checked inside).
        TaskControlBlock::thread_join_note_termination(*t);

        // M1/F6 (issue #559): latch the death record synchronously.  The
        // self-exit path never calls release_zombie, so without this the
        // record would wait for the deferred complete_teardown backstop.
        // Idempotent: the terminate_err leg below re-enters publish
        // harmlessly (ACTIVE→PENDING is the exactly-once mechanism).
        Scheduler::publish_task_death(*t, kernel::ipc::DeathCause::Exit);

        // If the exiting task is the current running task (the normal case for
        // sys_exit), we must switch the CPU off it BEFORE returning to user
        // space, otherwise the syscall epilogue iret's back into a TERMINATED
        // task and executes freed/garbage code (#UD -> SIGILL loop).  Use the
        // ISR-safe switch (publishes the deferred-switch slot with the exiting
        // task's own context.rsp as a dead save target); do NOT call
        // Scheduler::terminate, which invokes switch_to_task and resolves the
        // live ISR RSP as the save owner, corrupting a live task's context.
        if (Scheduler::current_task() == t) {
            Scheduler::switch_away_from_terminating(*t);
        } else {
            // Issue #197: a target running on another CPU cannot be
            // freed — map the refusal instead of falling through to
            // child-reparent/wait logic that assumes TERMINATED.
            const errors::SchedulerError exit_err =
                Scheduler::terminate_err(*t, arg0);
            if (exit_err != errors::SCHED_ERR_OK) {
                return static_cast<uint64_t>(
                    errors::from_sched_error(static_cast<uint64_t>(exit_err)));
            }
        }

        if (t->first_child) {
            TaskControlBlock *init_task = Scheduler::task_at(0);
            if (init_task) {
                auto *child = t->first_child;
                while (child) {
                    auto *next = child->next_sibling;
                    t->remove_child(child);
                    init_task->add_child(child);
                    child = next;
                }
            }
        }

        if (t->parent_id) {
            // Issue #590 INV-WAIT-3: pair the waiter's publish fence
            // (same contract as wake_waiting_parent — both fences are
            // required; release/acquire alone does not forbid the
            // both-miss on weak models).
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            uint64_t count = Scheduler::task_count();
            for (uint64_t i = 0; i < count; ++i) {
                auto *p = Scheduler::task_at(i);
                // Single observation (issue #590): one load feeds both
                // comparisons so a concurrent publish/clear cannot
                // half-match.
                const uint64_t waited = p ? p->waiting_child_pid : 0;
                if (p && p->id == t->parent_id &&
                    (waited == t->id ||
                     // Any-child wildcard (waitpid pid -1), not a failure
                     // code — deliberately raw, see H6 note #257.
                     waited == static_cast<uint64_t>(-1))) {
                    // Write exit code to parent's user-space status pointer
                    // (issue #588: fault-armed shared helper — same contract
                    // as wake_waiting_parent; the slot was certified mapped
                    // AND writable at waitpid entry but the store stays armed
                    // against remap races and uncertified kernel-task slots).
                    // Issue #614: the helper also delivers the child PID into
                    // the parent's saved return-value slot (shared frame
                    // proof, kernel-task parents included), so the call is
                    // unconditional.
                    (void)Scheduler::deliver_wait_status(*p, t->exit_code,
                                                         t->id);
                    // Issue #590 INV-WAIT-5: the parent owns this corpse;
                    // no zombie path and no deferred kill may free it
                    // while the owner lives.
                    __atomic_store_n(&t->wait_collect_pending_, true,
                                     __ATOMIC_RELEASE);
                    p->waiting_child_pid = 0;
                    // Issue #221: leave the child linked when the parent is
                    // actively waiting — it collects the zombie itself via
                    // waitpid rescan (status + free).  Orphaning here would
                    // make the rescan miss (parent_id cleared) and fail an
                    // already-satisfied wait.  Orphan only when no waiter
                    // claims it, so reap_orphans can still clean up.
                    if (p->state == TaskState::BLOCKED) {
                        // Waiter hlt-waits in-trap (user) or self-loops
                        // (kernel test): it will collect; keep linkage.
                    } else if (!t->is_thread() || t->join_detached_) {
                        // Orphan the child so reap_orphans can clean it up.
                        // Threads stay parented so a later JOIN can collect
                        // them (issue #53: EXIT-before-JOIN must converge;
                        // detached threads auto-reap via the reaper, so
                        // they orphan like regular tasks).
                        p->remove_child(t);
                        t->parent_id = 0;
                    }
                    // Wake the parent.  Issue #614: the PID override of
                    // its saved return slot is done by deliver_wait_status
                    // above (shared wait_pid_slot proof); the old inline
                    // is_user_ store is gone.
                    if (p->state != TaskState::TERMINATED) {
                        Scheduler::set_task_ready(*p);
                    }
                    break;
                }
            }
        }
    }
    return static_cast<uint64_t>(errors::SYS_ERR_OK);
}

uint64_t Syscall::sys_gettod(uint64_t arg0, uint64_t, uint64_t, uint64_t,
                             uint64_t *) {
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto tv_ptr = checked(reinterpret_cast<Timeval *>(arg0));
    if (syscall_is_user_task() && !tv_ptr.valid())
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);

    uint64_t secs = 0;
#if CONFIG_TIMER_SRV
    // Issue #194 flip: RTC is PD-owned; the wall value comes from the
    // published anchor cell (boot fallback retained inside the cell).
    secs = time::timer_srv::anchor_realtime_ns() / 1000000000ULL;
#else
    // #476 S1: runtime RTC consumers go through rtc_client (rtc-pd read
    // in task context when RTC PD owns the device; ISR/early cache only).
    secs = time::rtc_client::read_seconds();
#endif
    Timeval tv = {};
    tv.tv_sec = static_cast<int64_t>(secs);
    tv.tv_usec = 0;
    // MP-4 (SMAP): local + safe_copy_to_user (stac-wrapped).  A successful
    // user copy must NOT fall through to the direct write below: it runs
    // with AC=0 and faults on the user page under SMAP (issue #143).
    if (syscall_is_user_task()) {
        if (!safe_copy_to_user(tv_ptr.unsafe_ptr(), &tv, 1))
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    } else {
        *tv_ptr.unsafe_ptr() = tv;
    }
    return static_cast<uint64_t>(errors::SYS_ERR_OK);
}

uint64_t Syscall::sys_uname(uint64_t arg0, uint64_t, uint64_t, uint64_t,
                            uint64_t *) {
    // v0.4.0 MP-1 hardening: a null buffer must be rejected for ANY caller —
    // pre-MP-1 the boot identity map masked the write to address 0x0.
    if (arg0 == 0)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto uts_ptr = checked(reinterpret_cast<Utsname *>(arg0));
    if (syscall_is_user_task() && !uts_ptr.valid())
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);

    Utsname uts{};
    strlcpy(uts.sysname, "NexIOS", sizeof(uts.sysname));
    strlcpy(uts.nodename, "nexios", sizeof(uts.nodename));
    strlcpy(uts.release, Version::string(), sizeof(uts.release));
    strlcpy(uts.version, Version::build_date(), sizeof(uts.version));
    strlcpy(uts.machine, "x86_64", sizeof(uts.machine));
    strlcpy(uts.domainname, "(none)", sizeof(uts.domainname));
    // MP-4 (SMAP): local + safe_copy_to_user (stac-wrapped).  A successful
    // user copy must NOT fall through to the direct write below: it runs
    // with AC=0 and faults on the user page under SMAP (issue #143).
    if (syscall_is_user_task()) {
        if (!safe_copy_to_user(uts_ptr.unsafe_ptr(), &uts, 1))
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    } else {
        *uts_ptr.unsafe_ptr() = uts;
    }
    return static_cast<uint64_t>(errors::SYS_ERR_OK);
}

uint64_t Syscall::sys_reboot(uint64_t, uint64_t, uint64_t, uint64_t,
                             uint64_t *) {
    // #476 S1 final system-reset emergency exception: quiesce IRQs and
    // stop preemptive scheduling before the 0x64/0xFE controller reset.
    Scheduler::set_preemptible(false);
    arch::cli();
    // PS/2 controller CPU reset: write 0xFE to port 0x64
    arch::outb(0x64, 0xFE);
    arch::io_wait();
    for (;;) {
        arch::hlt();
    }
}

uint64_t Syscall::sys_halt(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t *) {
    arch::cli();
    for (;;) {
        arch::hlt();
    }
}

uint64_t Syscall::sys_brk(uint64_t arg0, uint64_t, uint64_t, uint64_t,
                          uint64_t *) {
    static sync::SpinLock brk_lock{};
    SpinLockGuard<sync::SpinLock> guard(brk_lock);
    auto *t = syscall_task();
    if (!t)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);

    // Query mode
    if (arg0 == 0)
        return t->program_break;

    // Cannot shrink below start
    if (arg0 < t->program_break_start)
        return t->program_break;

    // Cannot expand beyond stack area
    if (arg0 > mem::STACK_VADDR)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    // v0.4.0 MP-2: the guard page at STACK_VADDR must never become the heap
    // end — brk(STACK_VADDR) would make the next heap page the unmapped
    // guard, so reject it explicitly.
    if (arg0 == mem::STACK_VADDR)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);

    uint64_t old_break = t->program_break;

    // Expand: map new pages
    if (arg0 > old_break) {
        uint64_t start_page =
            (old_break + arch::PAGE_SIZE - 1) & ~(arch::PAGE_SIZE - 1);
        uint64_t end_page =
            (arg0 + arch::PAGE_SIZE - 1) & ~(arch::PAGE_SIZE - 1);
        for (uint64_t vaddr = start_page; vaddr < end_page;
             vaddr += arch::PAGE_SIZE) {
            // Check if already mapped
            if (VMM::virt_to_phys_in_pml4(vaddr, t->get_page_table()) != 0)
                continue;
            uint64_t phys = PMM::alloc_user_page();
            if (!phys)
                return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
            // Issue #325-D: brk heap is data (never executable).
            VMM::map_page_in_pml4(vaddr, phys, true, false, t->get_page_table());
            // NOLINTNEXTLINE(performance-no-int-to-ptr)
            __builtin_memset(reinterpret_cast<void *>(arch::HHDM_OFFSET + phys),
                             0, arch::PAGE_SIZE);
        }
    }

    // Contract: could unmap pages but it's optional — leave them mapped
    t->program_break = arg0;

    // v0.4.0 MP-3: re-arm the heap-after canary at the new break top.
    {
        const uint64_t heap = TaskControlBlock::SEG_HEAP;
        if (t->canary_installed & (1u << heap)) {
            uint64_t new_top =
                ((arg0 + arch::PAGE_SIZE - 1) & ~(arch::PAGE_SIZE - 1)) - 8;
            if (new_top >= mem::HEAP_VADDR) {
                t->canary_after[heap] = new_top;
                canary_write_at(new_top,
                                TaskControlBlock::CANARY_MAGIC ^ (heap + 1),
                                t->get_page_table());
            }
        }
    }
    return t->program_break;
}

struct Rlimit {
    uint64_t rlim_cur;
    uint64_t rlim_max;
};

enum RlimitResource : uint8_t {
    RLIMIT_DATA = 0,
    RLIMIT_STACK = 1,
    RLIMIT_NOFILE = 2,
};

uint64_t Syscall::sys_getrlimit(uint64_t arg0, uint64_t arg1, uint64_t,
                                uint64_t, uint64_t *) {
    auto *t = syscall_task();
    if (!t)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);

    Rlimit rl = {};
    switch (arg0) {
    case RLIMIT_DATA:
        rl.rlim_cur = mem::STACK_VADDR - t->program_break_start;
        rl.rlim_max = mem::STACK_VADDR - t->program_break_start;
        break;
    case RLIMIT_STACK:
        rl.rlim_cur = mem::STACK_SIZE;
        rl.rlim_max = mem::STACK_SIZE;
        break;
    case RLIMIT_NOFILE:
        rl.rlim_cur = cap::kMaxFds;
        rl.rlim_max = cap::kMaxFds;
        break;
    default:
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }

    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto rl_ptr = checked(reinterpret_cast<Rlimit *>(arg1));
    if (syscall_is_user_task() && !rl_ptr.valid())
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    // MP-4 (SMAP): local + safe_copy_to_user (stac-wrapped).  A successful
    // user copy must NOT fall through to the direct write below: it runs
    // with AC=0 and faults on the user page under SMAP (issue #143).
    if (syscall_is_user_task()) {
        if (!safe_copy_to_user(rl_ptr.unsafe_ptr(), &rl, 1))
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    } else {
        *rl_ptr.unsafe_ptr() = rl;
    }
    return static_cast<uint64_t>(errors::SYS_ERR_OK);
}

uint64_t Syscall::sys_setrlimit(uint64_t arg0, uint64_t arg1, uint64_t,
                                uint64_t, uint64_t *) {
    auto *t = syscall_task();
    if (!t)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);

    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto rl_ptr = checked(reinterpret_cast<const Rlimit *>(arg1));
    if (syscall_is_user_task() && !rl_ptr.valid())
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    // MP-4 (SMAP): safe_copy_from_user (stac-wrapped).
    Rlimit rl{};
    if (syscall_is_user_task()) {
        if (!safe_copy_from_user(&rl, rl_ptr.unsafe_ptr(), 1))
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    } else {
        rl = *rl_ptr.unsafe_ptr();
    }
    (void)rl;
    (void)arg0;
    return static_cast<uint64_t>(errors::SYS_ERR_OK);
}

uint64_t Syscall::sys_getrandom(uint64_t arg0, uint64_t arg1, uint64_t arg2,
                                uint64_t, uint64_t *) {
    // arg0 = buffer, arg1 = length, arg2 = flags (reserved, must be 0)
    if (arg2 != 0)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    if (arg1 == 0)
        return static_cast<uint64_t>(errors::SYS_ERR_OK); // zero-length request: zero bytes produced (count).
    // v0.4.0 MP-1 hardening: reject a null buffer for ANY caller (the boot
    // identity map previously masked writes to address 0x0).
    if (arg0 == 0)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);

    if (syscall_is_user_task()) {
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        auto buf = checked(reinterpret_cast<uint8_t *>(arg0), arg1);
        if (!buf.valid())
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
#if CONFIG_ENTROPY_SRV
        // Entropy-srv routing (issue #566, F13): strictly before the SMAP
        // window and before g_user_access_recover_ip is armed. The PD's
        // own seed draw (is_self) stays on the kernel leg.
        kernel::entropy::entropy_srv::EntropyKey ekey{};
        bool keyed = false;
        if (!kernel::entropy::entropy_srv::is_self()) {
            const auto verdict =
                kernel::entropy::entropy_srv::draw(arg1, ekey);
            if (verdict ==
                kernel::entropy::entropy_srv::EntropyVerdict::DENY)
                return static_cast<uint64_t>(
                    errors::SYS_ERR_GENERIC_FAIL);
            keyed = (verdict ==
                     kernel::entropy::entropy_srv::EntropyVerdict::KEYED);
        }
#endif
        // MP-4 (SMAP): random_fill is generic (kernel buffers elsewhere); the
        // user write is stac-wrapped with fault recovery.
        g_user_access_recover_ip =
            reinterpret_cast<uint64_t>(&&recover_rand);
        NEXIOS_FAULT_RECOVERY_KEEP(recover_rand);
        arch::stac();
#if CONFIG_ENTROPY_SRV
        if (keyed) {
            kernel::entropy::entropy_srv::expand(
                ekey, buf.unsafe_ptr(), static_cast<size_t>(arg1));
        } else
#endif
        {
            random_fill(buf.unsafe_ptr(), static_cast<size_t>(arg1));
        }
        arch::clac();
        g_user_access_recover_ip = 0;
    } else {
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        random_fill(reinterpret_cast<uint8_t *>(arg0),
                    static_cast<size_t>(arg1));
    }
    return arg1;

recover_rand:
    arch::clac();
    g_user_access_recover_ip = 0;
    return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
}

uint64_t Syscall::sys_klog(uint64_t arg0, uint64_t arg1, uint64_t arg2,
                           uint64_t, uint64_t *) {
    // arg0 = buffer, arg1 = size, arg2 = flags (0=read, 1=clear)
    if (arg2 == 1) {
        kernel::log::DmesgService::instance().clear();
        return static_cast<uint64_t>(errors::SYS_ERR_OK);
    }
    if (arg0 == 0 || arg1 == 0)
        return static_cast<uint64_t>(errors::SYS_ERR_OK); // empty read: zero bytes produced (count, not status).

    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    char *user_buf = reinterpret_cast<char *>(arg0);
    size_t user_size = static_cast<size_t>(arg1);
    size_t written = 0;

    if (syscall_is_user_task()) {
#if CONFIG_LOG_SRV
        // F16 (#569): log-srv read verdict, strictly BEFORE the SMAP window
        // and before g_user_access_recover_ip is armed. The PD's own read
        // (is_self) stays on the kernel leg. Restrictive-only: the verdict
        // can only narrow user_size, never widen it (S9).
        if (!kernel::log_srv::is_self()) {
            uint64_t admitted = user_size;
            const auto verdict =
                kernel::log_srv::admit_read(user_size, admitted);
            if (verdict == kernel::log_srv::LogVerdict::DENY)
                return static_cast<uint64_t>(
                    errors::SYS_ERR_GENERIC_FAIL);
            if (verdict == kernel::log_srv::LogVerdict::KERNEL ||
                admitted >= user_size)
                admitted = user_size;
            user_size = static_cast<size_t>(admitted);
        }
#endif
        auto buf = checked(user_buf, user_size);
        if (!buf.valid())
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
        user_buf = buf.unsafe_ptr();
        // MP-4 (SMAP): arm fault recovery for the user writes inside the
        // for_each callback below.
        g_user_access_recover_ip = reinterpret_cast<uint64_t>(&&recover_klog);
        NEXIOS_FAULT_RECOVERY_KEEP(recover_klog);    }

    kernel::log::DmesgService::instance().for_each(
        [&](const kernel::log::LogEntry &e) {
        if (written >= user_size)
            return;
        // Canonical issue-#234 line format via the single renderer
        // (replaces the bespoke TS/TASK/ERR formatter). The SMAP guard
        // below still covers only the user-memory copy.
        char entry_buf[kernel::log::DMESG_RENDER_CAP];
        size_t entry_len =
            kernel::log::format_dmesg_entry(entry_buf, sizeof(entry_buf), e);
        size_t copy_len = (written + entry_len <= user_size)
                              ? entry_len
                              : (user_size - written);
        if (copy_len > 0) {
            // MP-4 (SMAP): user write inside a generic for_each callback.
            // stac/recover armed for the whole walk; a fault redirects to
            // recover_klog with AC cleared and returns the partial count.
            arch::stac();
            memcpy(user_buf + written, entry_buf, copy_len);
            arch::clac();
            written += copy_len;
        }
    });

    // Clear the armed recovery on the success path.
    g_user_access_recover_ip = 0;
    return written;

recover_klog:
    arch::clac();
    g_user_access_recover_ip = 0;
    return written;
}

/// @brief Fail-closed placeholder for table slots whose handlers land
/// later (80–83 with issue #76, 85 with issue #74). Linux ENOSYS = 38,
/// inside the §2 errno window; never success (S2 wrong-stub-forges).
uint64_t Syscall::sys_unimplemented(uint64_t, uint64_t, uint64_t, uint64_t,
                                    uint64_t *) {
    return static_cast<uint64_t>(-38);
}

/// @brief ABI version query (issue #70, ABI v1.0): returns
/// (NEXIOS_ABI_MAJOR << 16) | NEXIOS_ABI_MINOR, currently 0x10000.
/// Lock-free, read-only, ignores all args/regs, always succeeds.
/// NOTE: the value intentionally duplicates the NEXIOS_ABI_* macros in
/// src/libc/syscall.h (kernel TUs lack -I src/libc so the header cannot
/// be included here); the staged syscall_abi drift test asserts
/// ABI_VERSION == macros, which is the binding anti-drift guard.
uint64_t Syscall::sys_abi_version(uint64_t, uint64_t, uint64_t, uint64_t,
                                  uint64_t *) {
    return (static_cast<uint64_t>(1) << 16) | static_cast<uint64_t>(0);
}

} // namespace kernel
