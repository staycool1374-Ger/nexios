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

/// @file proc_svc.cpp
/// @brief Proc-mgr service layer bodies (F11 Stage A, #564): the process
///        syscall mechanisms, moved statement-identical from
///        syscall_handlers_process.cpp (fork/waitpid/exec/kill/signal/
///        sigreturn) and syscall_handlers_misc.cpp (getpid). The
///        Syscall::sys_* wrappers keep their exact signatures and delegate
///        here — with CONFIG_PROC_MGR=0 the kernel path runs unchanged
///        (INV-PROC-7 behavior identity). No trap frame, TCB pointer or
///        kernel stack address ever crosses a PD boundary (INV-PROC-1):
///        these bodies run in the invoking client's context with the
///        caller's regs; Stage B adds a verdict-only proxy call, never a
///        mechanism move.

#include <kernel/proc/proc_svc.hpp>
#include <kernel/arch/hal/irq_guard.hpp>
#include <kernel/syscall/syscall.hpp>
#include <kernel/syscall/syscall_errors.hpp>
#include <kernel/syscall/syscall_helpers.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/task/sched_context.hpp>
#include <kernel/ipc/vfs_client.hpp>
#include <kernel/ipc/vfs_channel_client.hpp>
#include <kernel/cap/fd_table.hpp>
#include <kernel/elf/elf.hpp>
#include <kernel/elf/boot_image.hpp>
#include <initrd/initrd.hpp>
#include <kernel/arch/pci.hpp>
#include <kernel/health/health_status.hpp>
#include <kernel/memory/pmm.hpp>
#include <kernel/memory/mempool.hpp>
#include <kernel/memory/checked_ptr.hpp>
#include <kernel/log/dmesg.hpp>
#include <kernel/test/test_isolate.hpp>
#if defined(CONFIG_DEBUG)
#include <kernel/test/wait_publish_seam.hpp>
#endif
#include <signal.hpp>
#include <constants.hpp>
#include <string.hpp>
#include <kernel/nexios_config.h>
#if CONFIG_PROC_MGR
#include <kernel/proc/proc_mgr_proxy.hpp>
#include <kernel/proc/proc_tcb_caps.hpp>
#endif
#if CONFIG_PROC_MGR_CARVE_FORK
#include <kernel/proc/proc_fork_carve.hpp>
#endif
// Issue #791: VMM acknowledged-shootdown helpers, deferred-release gate and
// x86 ShootdownBatch method definitions live in this pinned-growth TU.
#include <kernel/memory/vmm.hpp>
#include <kernel/arch/cpu_context.hpp>
#include <kernel/arch/hal/ipi.hpp>
#include <kernel/arch/hal/irq_guard.hpp>
#include <kernel/arch/hal/timer.hpp>
#include <kernel/arch/io.hpp>
#include <kernel/arch/page_table.hpp>
#include <kernel/sync/irq_spinlock_guard.hpp>
#include <kernel/sync/spinlock_order.hpp>
#include <assert.hpp>
#if defined(CONFIG_ARCH_X86_64)
#include <kernel/arch/x86_64/hal/shootdown_ipi.hpp>
#include <kernel/arch/x86_64/hal/page_table_impl.hpp>
#include <kernel/arch/x86_64/hal/smp.hpp>
#include <kernel/arch/x86_64/hal/percpu.hpp>
#elif defined(CONFIG_ARCH_AARCH64)
#include <kernel/arch/aarch64/hal/smp.hpp>
#include <kernel/arch/aarch64/hal/gic.hpp>
#elif defined(CONFIG_ARCH_RISCV64)
#include <kernel/arch/riscv64/hal/smp.hpp>
#include <kernel/arch/riscv64/hal/io_impl.hpp>
#include <kernel/arch/riscv64/hal/percpu.hpp>
#endif
#include <kernel/sync/spinlock.hpp>

namespace kernel::proc {

#if CONFIG_PROC_MGR
namespace {

// Issue #564 F11 Stage B: one verdict RPC per syscall (never per
// waitpid loop iteration), in caller context with no lock held
// (INV-PROC-1/2/3). The mechanism below each verdict is unchanged; a
// non-OK verdict fails the op closed with the generic boundary code.
errors::ProcError ask_proc_verdict(ProcMgrOp op, uint64_t arg0, uint64_t arg1,
                                   uint64_t arg2) noexcept {
    return proc_mgr_proxy::proc_mgr_verdict(op, arg0, arg1, arg2);
}

bool proc_verdict_denied(errors::ProcError err) noexcept {
    return err != errors::PROC_ERR_OK;
}

/// @brief Drain parked proc-mgr hold reclaims after a child reap (#795).
void reclaim_proc_mgr_holds() noexcept {
    if (auto *holder = proc_mgr_proxy::proc_mgr_holder()) {
        proc_tcb_caps::reclaim_pending(*holder);
    }
}

} // namespace
#endif

uint64_t ProcSvc::fork(uint64_t, uint64_t, uint64_t, uint64_t,
                       uint64_t *regs) {
    if (!regs)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
#if CONFIG_PROC_MGR
    // Q-B2 deny-only (INV-PROC-11): the proxy may refuse the fork; the
    // quota/ownership mechanism below still runs on OK.
    if (proc_verdict_denied(
            ask_proc_verdict(ProcMgrOp::FORK, 0, 0, 0))) {
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
#endif
    // Issue #564, F11 Stage C: carve-composed fork (retype + VSpace
    // map + foreign-frame map + carved-root activation, no kernel deep
    // copy) under CONFIG_PROC_MGR_CARVE_FORK; the knob-OFF leg is the
    // statement-identical kernel-composed clone (INV-CARVE-3: the sole
    // user-task publication path — unpublished until add_task_err
    // either way; the hold + add_task_err + release-then-destroy tail
    // below is shared verbatim, INV-CARVE-10).
    auto *child =
#if CONFIG_PROC_MGR_CARVE_FORK
        carve_fork(regs);
#else
        TaskControlBlock::clone(regs);
#endif
    if (!child)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
#if CONFIG_PROC_MGR
    // INV-PROC-12 (pre-publication hold): the hold is installed before
    // Scheduler::add_task_err publishes the child. The target is
    // caller-owned and cannot be published yet (`id_table_insert` happens
    // at `add_task_err`), so the hold resolves it by pointer with the same
    // liveness checks (issue #627). Hold failure destroys the child
    // pre-publication (no publish_task_death, no death record, no waiter
    // wake — mirrors the admission-denial destroy below).
    auto *holder = proc_mgr_proxy::proc_mgr_holder();
    if (holder == nullptr) {
        TaskControlBlock::destroy(child);
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
    errors::ProcError hold_err = errors::PROC_ERR_OK;
    if (proc_tcb_caps::hold_unpublished(*holder, *child, &hold_err) < 0) {
        TaskControlBlock::destroy(child);
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
#endif
    // Issue #20: fork goes through the enforced admission gate.  On denial
    // the child was never registered, so destroy() teardown is safe
    // (remove paths no-op on absent entries); the parent is unaffected and
    // the caller sees -1 (fail-closed, no zombie birth, no parent wake).
    errors::SchedulerError adm = Scheduler::add_task_err(*child);
    if (adm != errors::SCHED_ERR_OK) {
#if CONFIG_PROC_MGR
        (void)proc_tcb_caps::release(*holder, child->id, child->generation);
#endif
        TaskControlBlock::destroy(child);
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
    return child->id;
}

namespace {

/// @brief Scan-predicate helpers (issue #590 step 1): identical semantics
///        to the inlined scan they replace.  find_wait_child_by_id is the
///        only way the publish re-verify re-resolves the child — a carried
///        pointer never crosses the publication window.
TaskControlBlock *find_wait_child(TaskControlBlock &parent,
                                  uint64_t target_pid) noexcept {
    uint64_t count = Scheduler::task_count();
    for (uint64_t i = 0; i < count; ++i) {
        auto *t = Scheduler::task_at(i);
        if (t && t->parent_id == parent.id) {
            // Issue #53: a thread with a registered joiner is owned by
            // that joiner (which reaps it on collect) — waitpid skips
            // it instead of racing the join.  Non-threads and
            // join-less threads are unaffected.
            if (t->is_thread() &&
                __atomic_load_n(&t->join_waiter_, __ATOMIC_ACQUIRE) !=
                    nullptr) {
                continue;
            }
            // (uint64_t)-1 is the any-child wildcard (waitpid pid -1),
            // not a failure code — deliberately raw, see H6 note #257.
            if (target_pid == static_cast<uint64_t>(-1) ||
                t->id == target_pid) {
                return t;
            }
        }
    }
    return nullptr;
}

TaskControlBlock *find_wait_child_by_id(TaskControlBlock &parent,
                                        uint64_t child_id) noexcept {
    uint64_t count = Scheduler::task_count();
    for (uint64_t i = 0; i < count; ++i) {
        auto *t = Scheduler::task_at(i);
        if (t && t->parent_id == parent.id && t->id == child_id) {
            if (t->is_thread() &&
                __atomic_load_n(&t->join_waiter_, __ATOMIC_ACQUIRE) !=
                    nullptr) {
                continue;
            }
            return t;
        }
    }
    return nullptr;
}

/// @brief Bounded revive-retry cap (issue #590 §6): the undo leg gives up
///        after this many TERMINATED re-observations and falls through to
///        the normal block with the publication intact (never undo — a
///        real wake must not fight the re-verify).
constexpr uint64_t kWaitReverifyRetryMax = 4;

} // namespace

uint64_t ProcSvc::waitpid(uint64_t arg0, uint64_t arg1, uint64_t arg2,
                          uint64_t, uint64_t *) {
    uint64_t target_pid = arg0;
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto status = checked(reinterpret_cast<uint64_t *>(arg1));
    auto *status_ptr = (!syscall_is_user_task() || status.valid())
                           ? status.unsafe_ptr()
                           : nullptr;
    auto *cur = syscall_task();
    if (!cur)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
#if CONFIG_PROC_MGR
    // Issue #564 F11 Stage B: exactly one verdict per waitpid call (the
    // ownership predicate), resolved before the blocking loop — no RPC
    // inside the loop. The find/collect/block/reap machinery below stays
    // statement-identical (INV-PROC-1). Kernel-task callers bypass the
    // verdict (proc-mgr owns only user processes); otherwise
    // scheduler_reap_respects_parent_wait fails under ON.
    if (syscall_is_user_task() &&
        proc_verdict_denied(
            ask_proc_verdict(ProcMgrOp::WAITPID, target_pid, 0, 0))) {
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
#endif
    // Issue #221: a user trap must not return to userspace until the wait
    // resolves — returning -1 immediately fails single-shot waiters (the
    // fork-marker parent prints WAITPID-FAILED).  Kernel callers hlt-loop
    // themselves (see scheduler_waitpid_wakes_parent); user traps wait
    // in-trap (hlt, preemptible) and re-scan on wake, mirroring the
    // sys_receive blocked-wait pattern.
    uint64_t reverify_retries = 0;
    for (;;) {
        TaskControlBlock *child = find_wait_child(*cur, target_pid);
        if (!child) {
            // Issue #590 second residence: the corpse may have left the
            // live tables inside the publication window (released to the
            // zombie list) — collect it there before failing closed.
            uint64_t zid = 0;
            uint64_t zcode = 0;
            if (Scheduler::collect_zombie_child(*cur, target_pid, zid,
                                                zcode)) {
#if CONFIG_PROC_MGR
                reclaim_proc_mgr_holds();
#endif
                if (status_ptr) {
                    // MP-4 (SMAP): user write via safe_copy_to_user
                    // (stac-wrapped); kernel-task callers write directly.
                    if (syscall_is_user_task()) {
                        if (!safe_copy_to_user(status.unsafe_ptr(), &zcode,
                                               1))
                            return static_cast<uint64_t>(
                                errors::SYS_ERR_GENERIC_FAIL);
                    } else {
                        *status_ptr = zcode;
                    }
                }
                return zid;
            }
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
        }
        // Issue #593 (INV-593-5): a corpse still current on any CPU is
        // unfreeable — its stack is live until the trap epilogue applies
        // the standing arm.  Falling through is safe: observing the child
        // in all_tasks_ proves release_zombie has not run yet, so the
        // funnel's later wake still matches this parent's publication (no
        // lost wake), and a WNOHANG caller correctly reports nothing ready.
        if (child->state == TaskState::TERMINATED &&
            !Scheduler::is_current_on_any_cpu(child)) {
            if (child->is_thread() &&
                !TaskControlBlock::thread_join_try_claim(*child)) {
                // Lost the collect race to a concurrent joiner/detach/
                // reaper collect: re-scan instead of double-reaping.
                // (waitpid skips joined threads above, so the winner here
                // can only be a detach-consume or the reaper.)
                continue;
            }
            if (status_ptr) {
                // MP-4 (SMAP): user write via safe_copy_to_user
                // (stac-wrapped); kernel-task callers write directly.
                uint64_t code = child->exit_code;
                if (syscall_is_user_task()) {
                    if (!safe_copy_to_user(status.unsafe_ptr(), &code, 1))
                        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
                } else {
                    *status_ptr = code;
                }
            }
            uint64_t cid = child->id;
            uint32_t child_gen = child->generation;
            cur->remove_child(child);
            child->cleanup();
            Scheduler::remove_task(*child);
            delete child;
#if CONFIG_PROC_MGR
            // release() drains all parked holds first (including this
            // child's parked entry), then clears a still-occupied hold.
            if (auto *holder = proc_mgr_proxy::proc_mgr_holder()) {
                (void)proc_tcb_caps::release(*holder, cid, child_gen);
            }
#endif
            (void)child_gen;
            return cid;
        }
        if (arg2 & 1)
            return static_cast<uint64_t>(errors::SYS_ERR_OK); // WNOHANG with nothing reaped: zero pids ready
                      // (POSIX waitpid count, not status — keep numeric).
        // Issue #588: two-cert contract BEFORE any wait-state publication
        // (INV-WAIT-2 — a rejected pointer must leave no stale
        // waiting_child_pid behind): range (checked() above) → mapped →
        // writable over the whole 8-byte window, fail closed with the typed
        // fault code.  The wake-path armed store (deliver_wait_status) is
        // the TOCTOU backstop for remaps while BLOCKED.
        if (syscall_is_user_task() && status.unsafe_ptr()) {
            const uint64_t status_va =
                reinterpret_cast<uint64_t>(status.unsafe_ptr());
            if (VMM::virt_to_phys_in_pml4(status_va, cur->get_page_table()) ==
                0)
                return static_cast<uint64_t>(errors::SYS_ERR_FAULT);
            if (!VMM::user_write_window_writable(status_va, sizeof(uint64_t),
                                                 cur->get_page_table()))
                return static_cast<uint64_t>(errors::SYS_ERR_FAULT);
        }
        // Issue #590 INV-WAIT-4: publish order is status → dequeue →
        // BLOCKED → pid, pid LAST.  The wake gate is state==BLOCKED +
        // pid, and the fence below pairs them — a terminator that
        // observes the pid also observes BLOCKED.
        //
        // Issue #607: the whole publication is ONE IRQ-atomic unit.
        // It used to inherit whatever IF the caller held — 0 for an
        // int $0x80 user trap (interrupt gate 0xEE), but 1 for a
        // kernel-task caller (:390 leg) and for a CONFIG_PROC_MGR=1
        // build (ask_proc_verdict's blocking IPC returns with sti,
        // ipc.cpp:1475/1507).  A tick landing mid-sequence there
        // dequeues the parent before the pid is published, the
        // terminator's wake_waiting_parent reads waited != child.id,
        // returns NO_WAITER, and the parent blocks with no waker.
        // Closing it also removes the undeclared dependence on
        // trap-entry IF that irq-preemption-contract.md:13 forbids.
        // Boundedness: no lock (dequeue_ready is lock-free); fixed-
        // bound loops only (128 ready levels, 8 CPU arms); no
        // alloc/log/IPC and no reschedule/park in this scope.  The
        // #590 seam guard inside fire_wait_publish nests (depth 2)
        // and cannot emit a stray sti (irq_was_=false there).
        if (sched_context_forbids_blocking_wait(cur))
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
        const uint64_t child_id = child->id;
        {
            arch::IrqGuard publish_guard{};
            cur->waiting_child_status = status_ptr;
            Scheduler::dequeue_ready(*cur);
            cur->state = TaskState::BLOCKED;
            Scheduler::note_block_transition("proc_waitpid_wait", cur);
            cur->waiting_child_pid = target_pid;
            // Issue #590 INV-WAIT-3: pair the terminator-side fence.
            // Both fences are required — release/acquire is not
            // sufficient here (store buffering would let both sides
            // miss on weak models).  Placed before the kernel-caller
            // return so the kernel-caller path is fenced as well.
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
#if defined(CONFIG_DEBUG)
            kernel::test::fire_wait_publish(*cur);
#endif
        }
        // Issue #590 INV-WAIT-6 (consumption precedence): after the
        // fence, a pid that no longer matches what was just published
        // proves a wake consumed the publication (the wake's clear is
        // the only other writer of this field on a live parent).  A
        // delivered wake always wins: do NOT undo, never return −1,
        // never block — resolution happens at the top of the loop via
        // the normal collect.  Undoing here would turn a delivered wake
        // into −1 and strand a parented zombie.  Compared against
        // target_pid (not 0) so a pathological target 0 cannot alias
        // the sentinel; waiting_child_status is NOT the indicator
        // (deliver_wait_status clears it on both the delivered and the
        // faulted path).
        if (__atomic_load_n(&cur->waiting_child_pid, __ATOMIC_ACQUIRE) !=
            target_pid)
            continue;
        // Re-resolve by id (never a carried pointer across the window):
        // child_id was captured in the scan epoch above.
        TaskControlBlock *re = find_wait_child_by_id(*cur, child_id);
        if (re != nullptr && re->state == TaskState::TERMINATED) {
            if (reverify_retries < kWaitReverifyRetryMax) {
                ++reverify_retries;
                // Undo order is status first, pid last: a concurrent
                // wake holding the old slot pointer must never see a
                // half-cleared publication.
                cur->waiting_child_status = nullptr;
                cur->waiting_child_pid = 0;
                Scheduler::set_task_ready(*cur);
                continue;
            }
            // Retry-cap exhaustion (only reachable when the rescan keeps
            // observing TERMINATED while ownership is lost): log once
            // and fall through to the normal block — do NOT undo, the
            // publication must stay intact for a real wake.
            log::dmesg_push_sev(log::ErrorSubsystem::SCHED,
                                log::kDmesgBase_SCHED + 23,
                                log::LogSeverity::WARN,
                                "Sched: waitpid re-verify cap exhausted",
                                cur->id);
        } else if (re == nullptr) {
            // The corpse left the live tables inside the window: resolve
            // via the second residence (collect_zombie_child).  On a
            // miss the pre-INV-WAIT-4 hole made the hlt loop exit on
            // pid == 0 and the rescan miss the orphaned child —
            // spurious −1 with a lost status (never an indefinite
            // block).  That leg now warns once and fails closed.
            uint64_t zid = 0;
            uint64_t zcode = 0;
            if (Scheduler::collect_zombie_child(*cur, target_pid, zid,
                                                zcode)) {
#if CONFIG_PROC_MGR
                reclaim_proc_mgr_holds();
#endif
                if (status_ptr) {
                    if (syscall_is_user_task()) {
                        if (!safe_copy_to_user(status.unsafe_ptr(), &zcode,
                                               1))
                            return static_cast<uint64_t>(
                                errors::SYS_ERR_GENERIC_FAIL);
                    } else {
                        *status_ptr = zcode;
                    }
                }
                return zid;
            }
            log::dmesg_push_sev(log::ErrorSubsystem::SCHED,
                                log::kDmesgBase_SCHED + 23,
                                log::LogSeverity::WARN,
                                "Sched: waitpid unrecoverable wait",
                                cur->id);
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
        }
        if (!syscall_is_user_task())
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
        // User trap: wait in-trap until woken (waiting flag cleared and
        // state changed by the wake path), then re-scan — the child is
        // TERMINATED and collected above (the reaper defers parented
        // zombies, issue #221, so it cannot vanish in between).  Spurious
        // resumes re-enter the wait; ticks preempt via sti/hlt/cli.
        Scheduler::reschedule();
        while (cur->state == TaskState::BLOCKED &&
               __atomic_load_n(&cur->waiting_child_pid, __ATOMIC_ACQUIRE) !=
                   0) {
            arch::sti();
            arch::hlt();
            arch::cli();
        }
    }
}

// VULN-H4/W1: hard bounds on the exec argv/envp scan.  Without these, a
// malicious task can place a non-NUL-terminated string abutting an unmapped
// page to trigger an unvalidated kernel-side page fault (DoS), or pass an
// unbounded entry count that stalls the syscall (WCET violation).
static constexpr size_t MAX_EXEC_ARGS = 64;
static constexpr size_t MAX_EXEC_ARG_LEN = SYSCALL_MAX_PATH; // 256

/// @brief Validate a user-space argv/envp array and bound every string.
/// @param ptr User pointer to the null-terminated pointer array.
/// @param is_user_task true if the caller is a Ring-3 task.
/// @param[in,out] out_total_len Accumulates the combined (argv+envp) string
///        byte total incl. terminators, for VULN-U2's stack reservation check.
/// @return true if the whole array (and every string window) is valid.
static bool validate_argv_envp(const char *const *ptr, bool is_user_task,
                               uint64_t *out_total_len = nullptr) {
    if (!ptr)
        return true;
    if (is_user_task) {
        auto arr = checked(ptr, static_cast<size_t>(1));
        if (!arr.valid())
            return false;
        const char *const *p = ptr;
        size_t arg_count = 0;
        g_user_access_recover_ip = reinterpret_cast<uint64_t>(&&recover_exec);
        NEXIOS_FAULT_RECOVERY_KEEP(recover_exec);
        arch::stac();
        while (*p) {
            if (++arg_count > MAX_EXEC_ARGS) {
                arch::clac();
                g_user_access_recover_ip = 0;
                return false;
            }
            // Validate the ENTIRE maximum-length window up front, so every
            // byte touched by the scan below is already certified mapped.
            auto s = checked(*p, static_cast<uint64_t>(MAX_EXEC_ARG_LEN));
            if (!s.valid()) {
                arch::clac();
                g_user_access_recover_ip = 0;
                return false;
            }
            size_t len = 0;
            for (; len < MAX_EXEC_ARG_LEN; ++len) {
                if (s.unsafe_ptr()[len] == '\0')
                    break;
                if (len == MAX_EXEC_ARG_LEN - 1) {
                    arch::clac();
                    g_user_access_recover_ip = 0;
                    return false; // unterminated within the window
                }
            }
            if (out_total_len)
                *out_total_len += len + 1;
            ++p;
            auto next = checked(p, static_cast<size_t>(1));
            if (!next.valid()) {
                arch::clac();
                g_user_access_recover_ip = 0;
                return false;
            }
        }
        arch::clac();
        g_user_access_recover_ip = 0;
        return true;
    }
    return true;

recover_exec:
    arch::clac();
    g_user_access_recover_ip = 0;
    return false;
}

uint64_t ProcSvc::exec(uint64_t arg0, uint64_t arg1, uint64_t arg2,
                       uint64_t, uint64_t *regs) {
    kernel::test::mark_vfs_touched();
    if (!syscall_is_user_task())
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    // Issue #52: a thread shares its address space — exec would swap the
    // shared root out from under its siblings.  Fail closed (threads exit
    // and the group leader re-execs, or spawn a fresh process).
    auto *exec_task = syscall_task();
    if (exec_task != nullptr && exec_task->is_thread())
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    if (exec_task != nullptr && sched_context_task_has_sc(exec_task)) {
        return static_cast<uint64_t>(
            -errors::from_sched_context_error(static_cast<uint64_t>(
                task::SchedContextError::OPERATION_FORBIDDEN)));
    }
    char path_buf[SYSCALL_MAX_PATH];
#if CONFIG_PROC_MGR
    // Issue #564 F11 Stage B: verdict after the early presence gates
    // above and before the first filesystem touch. Validation, read and
    // elf::exec_into_current stay untouched; the id is preserved and the
    // hold is untouched (INV-PROC-1 deny-only).
    if (proc_verdict_denied(
            ask_proc_verdict(ProcMgrOp::EXEC, arg0, arg1, arg2))) {
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
#endif
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    if (!strncpy_from_user(path_buf, reinterpret_cast<const char *>(arg0),
                           SYSCALL_MAX_PATH))
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *argv = reinterpret_cast<const char *const *>(arg1);
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *envp = reinterpret_cast<const char *const *>(arg2);
    // VULN-H4/W1 + VULN-U2: validate both arrays with hard bounds and
    // accumulate the combined string length for the stack-reservation check.
    uint64_t str_total = 0;
    if (!validate_argv_envp(argv, true, &str_total) ||
        !validate_argv_envp(envp, true, &str_total)) {
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
    // #476 S5-A: image read via initrd::find (boot image) or the VFSD
    // channel client; no kernel LocalNode/Vnode engine path.
    uint64_t image_size = 0;
    const initrd::InitrdFile ifile = initrd::find(path_buf);
    if (ifile.data != nullptr) {
        image_size = ifile.size;
    }
#if CONFIG_VFS_SRV
    if (image_size == 0 && exec_task != nullptr) {
        const int64_t ffd = vfs_channel_client::open(
            *exec_task, path_buf, static_cast<uint64_t>(vfs::O_RDONLY));
        if (ffd >= 0) {
            auto *fd = exec_task->fd_table.get(static_cast<int>(ffd));
            vfs::VfsStat st{};
            if (fd != nullptr && vfs_channel_client::fstat(*fd, st)) {
                image_size = st.st_size;
            }
            exec_task->fd_table.free(static_cast<int>(ffd));
        }
    }
#endif
    if (image_size == 0 || image_size > 512_KiB) {
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
    size_t file_pages = (static_cast<size_t>(image_size) + 4095) / 4096;
    uint64_t file_phys = PMM::alloc_contiguous(file_pages);
    if (!file_phys) {
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    uint8_t *file_buf =
        reinterpret_cast<uint8_t *>(arch::HHDM_OFFSET + file_phys);
    bool image_ok = false;
    if (ifile.data != nullptr) {
        const uint64_t off = static_cast<uint64_t>(
            ifile.data - boot_image::initrd_start());
        image_ok = boot_image::copy_initrd(off, file_buf, image_size);
    }
#if CONFIG_VFS_SRV
    if (!image_ok && exec_task != nullptr) {
        const int64_t ffd = vfs_channel_client::open(
            *exec_task, path_buf, static_cast<uint64_t>(vfs::O_RDONLY));
        if (ffd >= 0) {
            auto *fd = exec_task->fd_table.get(static_cast<int>(ffd));
            uint64_t done = 0;
            bool ok = fd != nullptr;
            while (ok && done < image_size) {
                const int64_t got = vfs_channel_client::read(
                    *fd, *exec_task, file_buf + done, image_size - done);
                if (got <= 0) {
                    ok = false;
                    break;
                }
                done += static_cast<uint64_t>(got);
            }
            exec_task->fd_table.free(static_cast<int>(ffd));
            image_ok = ok && done == image_size;
        }
    }
#endif
    if (!image_ok) {
        for (size_t i = 0; i < file_pages; ++i)
            PMM::free_page(file_phys + i * 4096);
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
    auto *hdr = reinterpret_cast<const elf::ELF64Header *>(file_buf);
    // VULN-H2: pass the actual bytes read so validate_segment bounds
    // phdr->offset+filesz against the real file, not a constant.
    if (!elf::exec_into_current(hdr, file_buf, argv, envp, regs,
                                image_size)) {
        for (size_t i = 0; i < file_pages; ++i)
            PMM::free_page(file_phys + i * 4096);
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
    for (size_t i = 0; i < file_pages; ++i)
        PMM::free_page(file_phys + i * 4096);
    return static_cast<uint64_t>(errors::SYS_ERR_OK);
}

uint64_t ProcSvc::kill(uint64_t arg0, uint64_t arg1, uint64_t, uint64_t,
                       uint64_t *) {
    uint64_t target_pid = arg0;
    uint64_t sig = arg1;
    if (sig >= MAX_SIGNAL_HANDLERS)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    // SIG_NONE (signal 0) is the null signal — POSIX existence check, no
    // delivery
    if (sig == static_cast<uint64_t>(kernel::Signal::SIG_NONE))
        return static_cast<uint64_t>(errors::SYS_ERR_OK);
    // Issue #374: fail fast on never-issued IDs without probing.
    if (!Scheduler::validate_id(target_pid))
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    auto *t = Scheduler::find_task(target_pid);
    if (!t)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    // Issue #564 F11 Stage D D3 (INV-PROC-15): self-fatal kill bypasses
    // any proc-mgr verdict/RPC and terminates via the trap funnel; all
    // other kill paths (self non-fatal, other-target) consult the verdict.
    // Verdict never blocks suicide; fatal classification stays kernel-owned.
    const bool self_fatal =
        (t == syscall_task() &&
         (signal_is_fatal(sig) || !t->has_signal_handler(sig)));
    if (!self_fatal) {
#if CONFIG_PROC_MGR
        // Issue #564 F11 Stage B (Q-B2 deny-only, INV-PROC-11); #819
        // INV-PROC-11-KS: proc-mgr owns only user processes, so kernel-task
        // callers bypass the verdict (mirrors waitpid at :258). The proxy
        // supplies deny vs allow only — it never reclassifies fatal vs
        // handler. Delivery stays pending_signals + the #593 trap-funnel leg
        // in the invoking client's context below, and the gate is called as
        // the client (the unchanged parent_id branch decides).
        if (syscall_is_user_task() &&
            proc_verdict_denied(
                ask_proc_verdict(ProcMgrOp::KILL, target_pid, sig, 0))) {
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
        }
#endif
    }
    if (t == syscall_task()) {
        if (self_fatal) {
            // Issue #593: the self-fatal leg runs the trap funnel
            // (terminate_err_from_trap) instead of marking TERMINATED
            // inline — the funnel dequeues, marks, zombie-lists, then wakes
            // the waitpid parent, and the arm below is the trap-return gate
            // on all three arches (x86 isr_stubs.asm depth-1 epilogue for
            // int 0x80; aarch64 syscall_entry.S applies on any non-zero
            // arm; riscv64 applies via the force_apply bit that
            // switch_away_from_terminating sets).  terminate_err is
            // deliberately not used (INV-593-1): its scope-B switch_to_task
            // resolves the live ISR RSP as the save owner (see sys_exit's
            // warning in syscall_handlers_misc.cpp).  Refusal is impossible:
            // t == current (mirrors the arch EL0-fault legs).
            const errors::SchedulerError trap_term_err =
                Scheduler::terminate_err_from_trap(
                    *t,
                    static_cast<uint64_t>(-static_cast<int64_t>(sig)),
                    signal_is_fault_class(sig)
                        ? kernel::ipc::DeathCause::Fault
                        : kernel::ipc::DeathCause::Kill);
            (void)trap_term_err;
            Scheduler::switch_away_from_terminating(*t);
        } else {
            t->pending_signals |= (1ULL << sig);
        }
    } else {
        t->pending_signals |= (1ULL << sig);
        // Issue #278 (owner review): a wheel-blocked nanosleep parks
        // with no other wake source — deliver the wake here or the
        // signal sleeps until wheel expiry. Sleepers only (other wait
        // channels re-check on their own wakeups); set_task_ready is
        // deferral-safe for wake-while-current.
        if (t->state == TaskState::BLOCKED && t->sleep_armed)
            Scheduler::set_task_ready(*t);
    }
    return static_cast<uint64_t>(errors::SYS_ERR_OK);
}

uint64_t ProcSvc::signal(uint64_t arg0, uint64_t arg1, uint64_t, uint64_t,
                         uint64_t *) {
    auto *t = syscall_task();
    if (!t)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    uint64_t sig = arg0;
    if (sig >= MAX_SIGNAL_HANDLERS)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    if (signal_is_fatal(sig))
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    // SIG_NONE cannot be caught or ignored
    if (sig == static_cast<uint64_t>(kernel::Signal::SIG_NONE))
        return static_cast<uint64_t>(errors::SYS_ERR_OK);
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto handler = reinterpret_cast<sighandler_t>(arg1);
#if CONFIG_PROC_MGR
    // Issue #564 F11 Stage B: handler-table decision per-TCB (deny-only);
    // #819 INV-PROC-11-KS: kernel-task callers bypass the verdict (proc-mgr
    // owns only user processes; mirrors waitpid at :258); user-task deny-only
    // is preserved. Installation below is unchanged mechanism.
    if (syscall_is_user_task() &&
        proc_verdict_denied(
            ask_proc_verdict(ProcMgrOp::SIGNAL, sig, arg1, 0))) {
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
#endif
    t->set_signal_handler(sig, handler);
    return static_cast<uint64_t>(errors::SYS_ERR_OK);
}

uint64_t ProcSvc::sigreturn(uint64_t, uint64_t, uint64_t, uint64_t,
                            uint64_t *regs) {    auto *t = syscall_task();
    // Issue #564 F11 Stage B: policy/mechanism split — the trap-frame
    // restore below is mechanism only, so the proxy is not on this path;
    // the handler table it restores is proc-mgr-owned via signal()
    // (deny-only, INV-PROC-11).
    if (!t || !regs)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    uint64_t user_rsp = regs[20];
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *frame = reinterpret_cast<const SignalFrame *>(
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        reinterpret_cast<uint64_t *>(user_rsp));
    auto chk = checked(frame, 1);
    if (!chk.valid())
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    // MP-4 (SMAP): copy the frame to a kernel local (stac-wrapped) instead of
    // dereferencing user memory directly.
    kernel::SignalFrame kf{};
    if (!safe_copy_from_user(&kf, frame, 1))
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    regs[17] = kf.saved_rip;
    regs[20] = kf.saved_rsp;
    regs[19] = kf.saved_rflags;
    regs[18] = kf.saved_cs;
    regs[21] = kf.saved_ss;
    regs[0] = 0;
    return static_cast<uint64_t>(errors::SYS_ERR_OK);
}

uint64_t ProcSvc::getpid(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t *) {
    // Issue #564 F11 Stage B: O(1) read — no RPC on this path (INV-PROC-2
    // holds trivially). Writer discipline: the fork path (alloc_id in
    // clone) is the only producer of a new identity and exec preserves
    // it, so no PD-side replica exists to diverge; GETPID stays a FAST
    // member with no lock, no IPC, no allocation.
    auto *t = syscall_task();
    return t ? t->id : 0;
}

errors::ProcError
ProcSvc::handle_decision(const ProcMgrRpc &decision) noexcept {
    // Stage B verdict validator: reserved fields must be zero (R-INPUT)
    // and the op must name a served op. STOP/RESUME carry a disposition
    // that stays refused (STOP_REFUSED): Stage B verdicts are deny-only
    // (INV-PROC-11) and kill is enforced in invoking-client context via
    // the unchanged Q9 parent_id branch (INV-PROC-6) — the PD never owns
    // a stop disposition, so no verdict can grant one.
    if (decision.rsvd != 0 || decision.rsvd3 != 0) {
        return errors::PROC_ERR_BAD_REQUEST;
    }
    switch (static_cast<ProcMgrOp>(decision.op)) {
    case ProcMgrOp::BIND:
    case ProcMgrOp::LOOPBACK:
    case ProcMgrOp::FORK:
    case ProcMgrOp::EXEC:
    case ProcMgrOp::WAITPID:
    case ProcMgrOp::KILL:
    case ProcMgrOp::GETPID:
    case ProcMgrOp::SIGNAL:
    case ProcMgrOp::SIGRETURN:
        return errors::PROC_ERR_OK;
    case ProcMgrOp::STOP:
    case ProcMgrOp::RESUME:
        return errors::PROC_ERR_STOP_REFUSED;
    }
    return errors::PROC_ERR_BAD_REQUEST;
}


// ---------------------------------------------------------------------------
// Vnode-free procfs renderer (#476 S5-A): the Vnode engine is retired;
// these bounded helpers preserve the /proc content/lookup/readdir contract.
// ---------------------------------------------------------------------------
namespace {

void u64_dec(char *out, size_t cap, size_t &len, uint64_t v) noexcept {
    char tmp[24];
    int n = 0;
    do {
        tmp[n++] = static_cast<char>('0' + (v % 10));
        v /= 10;
    } while (v != 0);
    while (n > 0 && len + 1 < cap) {
        out[len++] = tmp[--n];
    }
}

void append_str(char *out, size_t cap, size_t &len, const char *s) noexcept {
    while (*s != '\0' && len + 1 < cap) {
        out[len++] = *s++;
    }
}

bool normalize_proc_path(const char *path, const char **rel) noexcept {
    if (path == nullptr || rel == nullptr) {
        return false;
    }
    const char *p = path;
    while (*p == '/') {
        ++p;
    }
    if (p[0] != 'p' || p[1] != 'r' || p[2] != 'o' || p[3] != 'c') {
        return false;
    }
    p += 4;
    if (*p == '\0') {
        *rel = p;
        return true;
    }
    if (*p != '/') {
        return false;
    }
    while (*p == '/') {
        ++p;
    }
    *rel = p;
    return true;
}

void render_meminfo(char *out, uint64_t cap, uint64_t &out_len) noexcept {
    size_t len = 0;
    append_str(out, cap, len, "MemTotal: ");
    u64_dec(out, cap, len, PMM::total_memory() / 1024ULL);
    append_str(out, cap, len, " kB\nMemFree: ");
    u64_dec(out, cap, len, PMM::free_memory() / 1024ULL);
    append_str(out, cap, len, " kB\nMemHandover: ");
    u64_dec(out, cap, len, PMM::handover_bytes() / 1024ULL);
    append_str(out, cap, len, " kB\n");
    out[len] = '\0';
    out_len = len;
}

void render_pci(char *out, uint64_t cap, uint64_t &out_len) noexcept {
    out[0] = '\0';
    out_len = 0;
    arch::pci_print_tree(out, static_cast<size_t>(cap));
    size_t len = 0;
    while (len + 1 < cap && out[len] != '\0') {
        ++len;
    }
    out[len] = '\0';
    out_len = len;
}

void render_health(char *out, uint64_t cap, uint64_t &out_len) noexcept {
    size_t len = 0;
    (void)health::format_text(out, static_cast<size_t>(cap), len);
    out_len = len;
}

bool render_stat(char *out, uint64_t cap, uint64_t &out_len) noexcept {
    size_t len = 0;
    append_str(out, cap, len, "cpu 0 0 0 0\n");
    out[len] = '\0';
    out_len = len;
    return true;
}

bool parse_task_stat(const char *rel, uint64_t &pid, bool &watchdog) noexcept {
    // rel is "<pid>" or "<pid>/stat" or "<pid>/watchdog" (self handled
    // by caller).  Parse bounded decimal pid, then optional child name.
    uint64_t id = 0;
    const char *p = rel;
    bool digits = false;
    while (*p >= '0' && *p <= '9') {
        id = id * 10 + static_cast<uint64_t>(*p - '0');
        digits = true;
        ++p;
    }
    if (!digits || id == 0) {
        return false;
    }
    if (*p == '\0') {
        pid = id;
        watchdog = false;
        return true;
    }
    if (*p != '/') {
        return false;
    }
    ++p;
    if (p[0] == 's' && p[1] == 't' && p[2] == 'a' && p[3] == 't' &&
        p[4] == '\0') {
        pid = id;
        watchdog = false;
        return true;
    }
    if (p[0] == 'w' && p[1] == 'a' && p[2] == 't' && p[3] == 'c' &&
        p[4] == 'h' && p[5] == 'd' && p[6] == 'o' && p[7] == 'g' &&
        p[8] == '\0') {
        pid = id;
        watchdog = true;
        return true;
    }
    return false;
}

bool render_task_stat(TaskControlBlock &t, char *out, uint64_t cap,
                      uint64_t &out_len) noexcept {
    size_t len = 0;
    append_str(out, cap, len, "pid=");
    u64_dec(out, cap, len, t.id);
    append_str(out, cap, len, " state=");
    const char *state = "?";
    switch (t.state) {
    case TaskState::READY:
    case TaskState::RUNNING:
        state = "R";
        break;
    case TaskState::BLOCKED:
        state = "B";
        break;
    case TaskState::WAITING:
        state = "W";
        break;
    case TaskState::TERMINATED:
        state = "T";
        break;
    case TaskState::REAPED:
        state = "Z";
        break;
    }
    append_str(out, cap, len, state);
    append_str(out, cap, len, " priority=");
    u64_dec(out, cap, len, t.priority);
    append_str(out, cap, len, " ticks=");
    u64_dec(out, cap, len, t.executed_ticks);
    append_str(out, cap, len, "\n");
    out[len] = '\0';
    out_len = len;
    return true;
}

bool render_task_watchdog(TaskControlBlock &t, char *out, uint64_t cap,
                          uint64_t &out_len) noexcept {
    size_t len = 0;
    append_str(out, cap, len, "armed=");
    u64_dec(out, cap, len, t.wdog_armed ? 1ULL : 0ULL);
    append_str(out, cap, len, " period=");
    u64_dec(out, cap, len, t.wdog_period_ticks);
    append_str(out, cap, len, " last_kick=");
    u64_dec(out, cap, len, t.wdog_last_kick_tick);
    append_str(out, cap, len, " expires=");
    u64_dec(out, cap, len, t.wdog_expiry_tick);
    append_str(out, cap, len, "\n");
    out[len] = '\0';
    out_len = len;
    return true;
}

TaskControlBlock *find_proc_task(uint64_t pid) noexcept {
    const uint64_t n = Scheduler::task_count();
    for (uint64_t i = 0; i < n; ++i) {
        TaskControlBlock *t = Scheduler::task_at(i);
        if (t != nullptr && t->id == pid) {
            return t;
        }
    }
    return nullptr;
}

} // namespace

bool procfs_lookup(const char *path, ProcfsNode &out) noexcept {
    __builtin_memset(&out, 0, sizeof(out));
    const char *rel = nullptr;
    if (!normalize_proc_path(path, &rel)) {
        return false;
    }
    char scratch[256];
    uint64_t len = 0;
    if (*rel == '\0') {
        out.ino = 0;
        out.mode = static_cast<uint16_t>(vfs::S_IFDIR | 0555U);
        out.is_dir = 1;
        return true;
    }
    if (strcmp(rel, "meminfo") == 0) {
        render_meminfo(scratch, sizeof(scratch), len);
        out.ino = 0;
        out.mode = static_cast<uint16_t>(vfs::S_IFREG | 0444U);
        out.size = len;
        return true;
    }
    if (strcmp(rel, "stat") == 0) {
        render_stat(scratch, sizeof(scratch), len);
        out.ino = 4;
        out.mode = static_cast<uint16_t>(vfs::S_IFREG | 0444U);
        out.size = len;
        return true;
    }
    if (strcmp(rel, "self") == 0) {
        out.ino = 1;
        out.mode = static_cast<uint16_t>(vfs::S_IFDIR | 0555U);
        out.is_dir = 1;
        return true;
    }
    if (strcmp(rel, "pci") == 0) {
        render_pci(scratch, sizeof(scratch), len);
        out.ino = 2;
        out.mode = static_cast<uint16_t>(vfs::S_IFREG | 0444U);
        out.size = len;
        return true;
    }
    if (strcmp(rel, "health") == 0) {
        render_health(scratch, sizeof(scratch), len);
        out.ino = 3;
        out.mode = static_cast<uint16_t>(vfs::S_IFREG | 0444U);
        out.size = len;
        return true;
    }
    if (strncmp(rel, "self/", 5) == 0) {
        TaskControlBlock *cur = Scheduler::current_task();
        if (cur == nullptr) {
            return false;
        }
        const char *child = rel + 5;
        const bool wdog = strcmp(child, "watchdog") == 0;
        if (!wdog && strcmp(child, "stat") != 0) {
            return false;
        }
        if (wdog) {
            render_task_watchdog(*cur, scratch, sizeof(scratch), len);
        } else {
            render_task_stat(*cur, scratch, sizeof(scratch), len);
        }
        out.ino = cur->id;
        out.mode = static_cast<uint16_t>(vfs::S_IFREG | 0444U);
        out.size = len;
        out.pid = cur->id;
        return true;
    }
    // Numeric PID directory or one of its stat/watchdog files.
    uint64_t pid = 0;
    const char *p = rel;
    bool digits = false;
    while (*p >= '0' && *p <= '9') {
        pid = pid * 10 + static_cast<uint64_t>(*p - '0');
        digits = true;
        ++p;
    }
    if (!digits || pid == 0) {
        return false;
    }
    if (*p == '/' && p[1] == '\0') {
        return false;
    }
    TaskControlBlock *t = find_proc_task(pid);
    if (t == nullptr) {
        return false;
    }
    if (*p == '\0') {
        out.ino = pid;
        out.mode = static_cast<uint16_t>(vfs::S_IFDIR | 0555U);
        out.is_dir = 1;
        out.pid = pid;
        return true;
    }
    if (*p != '/') {
        return false;
    }
    ++p;
    const bool wdog = strcmp(p, "watchdog") == 0;
    if (!wdog && strcmp(p, "stat") != 0) {
        return false;
    }
    if (wdog) {
        render_task_watchdog(*t, scratch, sizeof(scratch), len);
    } else {
        render_task_stat(*t, scratch, sizeof(scratch), len);
    }
    out.ino = pid;
    out.mode = static_cast<uint16_t>(vfs::S_IFREG | 0444U);
    out.size = len;
    out.pid = pid;
    return true;
}

bool procfs_readdir(uint64_t &pos, vfs::Dirent &dent) noexcept {
    static const char *const kStatic[] = {"meminfo", "self", "pci",
                                          "health"};
    if (pos < 4) {
        const char *n = kStatic[pos];
        size_t i = 0;
        while (n[i] != '\0' && i < sizeof(dent.d_name) - 1) {
            dent.d_name[i] = n[i];
            ++i;
        }
        dent.d_name[i] = '\0';
        dent.d_ino = pos;
        ++pos;
        return true;
    }
    const uint64_t task_count = Scheduler::task_count();
    uint64_t pid_idx = pos - 4;
    uint64_t found = 0;
    for (uint64_t i = 0; i < task_count; ++i) {
        TaskControlBlock *t = Scheduler::task_at(i);
        if (t == nullptr) {
            continue;
        }
        if (found == pid_idx) {
            char pid_str[24];
            size_t len = 0;
            u64_dec(pid_str, sizeof(pid_str), len, t->id);
            pid_str[len] = '\0';
            for (size_t j = 0; j <= len && j < sizeof(dent.d_name); ++j) {
                dent.d_name[j] = pid_str[j];
            }
            dent.d_ino = t->id;
            ++pos;
            return true;
        }
        ++found;
    }
    return false;
}

bool procfs_render_path(const char *path, uint8_t *buf, uint64_t cap,
                        uint64_t &out_len) noexcept {
    out_len = 0;
    if (buf == nullptr || cap < 2) {
        return false;
    }
    ProcfsNode node{};
    if (!procfs_lookup(path, node) || node.is_dir != 0) {
        return false;
    }
    char *out = reinterpret_cast<char *>(buf);
    const char *rel = nullptr;
    if (!normalize_proc_path(path, &rel)) {
        return false;
    }
    if (rel[0] == 'h' && rel[1] == 'e' && rel[2] == 'a') {
        TaskControlBlock *cur = Scheduler::current_task();
        if (cur == nullptr || cur->magic != TaskControlBlock::TCB_MAGIC ||
            !health::task_is_privileged(*cur)) {
            return false;
        }
        render_health(out, cap, out_len);
        return true;
    }
    if (node.size >= cap) {
        return false;
    }
    if (rel[0] == 'm' && rel[1] == 'e') {
        render_meminfo(out, cap, out_len);
        return true;
    }
    if (rel[0] == 's' && rel[1] == 't') {
        return render_stat(out, cap, out_len);
    }
    if (rel[0] == 'p' && rel[1] == 'c') {
        render_pci(out, cap, out_len);
        return true;
    }
    if (rel[0] == 's' && rel[1] == 'e') {
        TaskControlBlock *cur = Scheduler::current_task();
        if (cur == nullptr) {
            return false;
        }
        const char *child = rel + 4;
        if (child[0] != '/') {
            return false;
        }
        ++child;
        if (child[0] == 'w') {
            return render_task_watchdog(*cur, out, cap, out_len);
        }
        return render_task_stat(*cur, out, cap, out_len);
    }
    uint64_t pid = 0;
    bool wdog = false;
    if (!parse_task_stat(rel, pid, wdog)) {
        return false;
    }
    TaskControlBlock *t = find_proc_task(pid);
    if (t == nullptr) {
        return false;
    }
    const char *slash = nullptr;
    for (const char *q = rel; *q != '\0'; ++q) {
        if (*q == '/') {
            slash = q;
        }
    }
    if (slash == nullptr) {
        return false;
    }
    if (wdog) {
        return render_task_watchdog(*t, out, cap, out_len);
    }
    return render_task_stat(*t, out, cap, out_len);
}

} // namespace kernel::proc

// ---------------------------------------------------------------------------
// Issue #791: gated cross-CPU acknowledged shootdown helpers.
// Gate false (CPU0-pinned user roots) keeps every existing release path
// byte-identical; gate true swaps the four release families to the
// acknowledged full shootdown (INV-TLB-ACK-0..5, docs/specs/memory.md §2).
// Hosted in this pinned-growth TU so zero-slack files stay within ceilings.
// ---------------------------------------------------------------------------
namespace kernel {

namespace {

bool g_cross_cpu_user_roots_live = false;
uint64_t g_ack_failures = 0;
uint64_t g_full_seq = 0;
uint64_t g_full_done[CONFIG_MAX_CPUS] = {};

constexpr uint64_t kAckSpinLimit = 50000000ULL;
constexpr uint64_t kAckTickLimit = 100ULL;

[[maybe_unused]] bool ack_wait_done(uint64_t mask, uint64_t token) noexcept {
    if (token == 0)
        return false;
    if (mask == 0)
        return true;
    uint64_t spins = 0;
    const uint64_t start = arch::Timer::ticks();
    while (!VMM::full_seq_done(mask, token)) {
        if (++spins >= kAckSpinLimit ||
            (arch::Timer::ticks() - start) >= kAckTickLimit)
            return false;
        arch::pause();
    }
    return true;
}

} // namespace

bool VMM::cross_cpu_user_roots_live() noexcept {
    return __atomic_load_n(&g_cross_cpu_user_roots_live, __ATOMIC_ACQUIRE);
}

void VMM::set_cross_cpu_user_roots_live_for_test(bool live) noexcept {
    __atomic_store_n(&g_cross_cpu_user_roots_live, live, __ATOMIC_RELEASE);
}

bool VMM::release_context_safe() noexcept {
    return (arch::cpu_index() % CONFIG_MAX_CPUS) == 0 &&
           arch::interrupts_enabled() && !arch::in_syscall_trap_level() &&
           kernel::isr_nesting_own() == 0 &&
           sync::spinlock_held_by_current_count() == 0;
}

uint64_t VMM::shootdown_ack_failures() noexcept {
    return __atomic_load_n(&g_ack_failures, __ATOMIC_RELAXED);
}

bool VMM::tlb_shootdown_acknowledged(uint64_t va, uint16_t context_id,
                                     bool all) noexcept {
    if (!release_context_safe()) {
        __atomic_fetch_add(&g_ack_failures, 1ULL, __ATOMIC_RELAXED);
        panic("VMM: acknowledged shootdown outside release-safe context");
    }
    if (all) {
        arch::ArchPageTable::tlb_flush_all();
    } else {
        arch::ArchPageTable::tlb_flush_va_asid(va, context_id);
    }
    if (!smp_tlb_shootdown_hook(va, context_id, all, true)) {
        __atomic_fetch_add(&g_ack_failures, 1ULL, __ATOMIC_RELAXED);
        panic("VMM: acknowledged shootdown failed");
    }
    return true;
}

void VMM::release_table_shootdown() noexcept {
    if (cross_cpu_user_roots_live()) {
        (void)tlb_shootdown_acknowledged(0, 0, true);
    } else {
        tlb_shootdown(0, 0, true);
    }
}

uint64_t VMM::full_seq_begin() noexcept {
    return __atomic_add_fetch(&g_full_seq, 1ULL, __ATOMIC_ACQ_REL);
}

uint64_t VMM::full_seq_snapshot() noexcept {
    return __atomic_load_n(&g_full_seq, __ATOMIC_ACQUIRE);
}

void VMM::full_seq_commit(uint64_t cpu, uint64_t snap) noexcept {
    uint64_t &slot = g_full_done[cpu % CONFIG_MAX_CPUS];
    uint64_t cur = __atomic_load_n(&slot, __ATOMIC_ACQUIRE);
    while (snap > cur) {
        if (__atomic_compare_exchange_n(&slot, &cur, snap, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            break;
    }
}

bool VMM::full_seq_done(uint64_t mask, uint64_t token) noexcept {
    if (token == 0)
        return false;
    if (mask == 0)
        return true;
    for (uint64_t cpu = 0; cpu < CONFIG_MAX_CPUS; ++cpu) {
        if ((mask & (1ULL << cpu)) == 0)
            continue;
        if (__atomic_load_n(&g_full_done[cpu], __ATOMIC_ACQUIRE) < token)
            return false;
    }
    return true;
}

bool VMM::smp_shootdown_ack_impl(uint64_t va, uint16_t context_id,
                                 bool all) noexcept {
    (void)va;
    (void)context_id;
    (void)all;
#if defined(CONFIG_ARCH_X86_64)
    if (!kernel::smp::scheduler_started() ||
        kernel::smp::ap_count() == 0)
        return true;
    const uint64_t self_cpu = arch::cpu_index() % CONFIG_MAX_CPUS;
    const uint64_t up_count = static_cast<uint64_t>(kernel::smp::ap_count());
    bool have_target = false;
    bool ok = true;
    for (uint64_t cpu = 0; cpu <= up_count && cpu < CONFIG_MAX_CPUS; ++cpu) {
        if (cpu == self_cpu)
            continue;
        have_target = true;
        uint64_t ticket = 0;
        if (!arch::ShootdownBatch::queue_remote_ticket(cpu, va, context_id,
                                                       all, &ticket)) {
            (void)arch::ShootdownBatch::flush_target(cpu);
            if (!arch::ShootdownBatch::queue_remote_ticket(cpu, va, context_id,
                                                           all, &ticket)) {
                arch::ShootdownBatch::note_queue_drop();
                ok = false;
                continue;
            }
        }
        if (!arch::ShootdownBatch::flush_target_ack(cpu, ticket))
            ok = false;
    }
    return have_target && ok;
#elif defined(CONFIG_ARCH_AARCH64)
    if (!kernel::smp::scheduler_started() ||
        kernel::smp::ap_count() == 0)
        return true;
    const uint64_t self_cpu = arch::cpu_index() % CONFIG_MAX_CPUS;
    const uint64_t up_count = static_cast<uint64_t>(kernel::smp::ap_count());
    uint64_t mask = 0;
    for (uint64_t cpu = 0; cpu <= up_count && cpu < CONFIG_MAX_CPUS; ++cpu) {
        if (cpu == self_cpu)
            continue;
        if (kernel::smp::cpu_aff0(static_cast<uint8_t>(cpu)) == 0xFFU)
            continue;
        mask |= (1ULL << cpu);
    }
    if (mask == 0)
        return false;
    asm volatile("dsb ish" ::: "memory");
    const uint64_t token = full_seq_begin();
    asm volatile("dsb ish" ::: "memory");
    for (uint64_t cpu = 0; cpu <= up_count && cpu < CONFIG_MAX_CPUS; ++cpu) {
        if ((mask & (1ULL << cpu)) == 0)
            continue;
        if (!arch::send_shootdown_ipi(cpu)) {
            kernel::smp::note_shootdown_send_failure();
            return false;
        }
    }
    return ack_wait_done(mask, token);
#elif defined(CONFIG_ARCH_RISCV64)
    if (!kernel::smp::scheduler_started() ||
        kernel::smp::ap_count() == 0)
        return true;
    if (kernel::smp::rfence_tlb_shootdown_full(va, all))
        return true;
    const uint64_t self_cpu = arch::cpu_index() % CONFIG_MAX_CPUS;
    const uint64_t up_count = static_cast<uint64_t>(kernel::smp::ap_count());
    uint64_t mask = 0;
    for (uint64_t cpu = 0; cpu <= up_count && cpu < CONFIG_MAX_CPUS; ++cpu) {
        if (cpu == self_cpu)
            continue;
        mask |= (1ULL << cpu);
    }
    if (mask == 0)
        return false;
    asm volatile("fence iorw, iorw" ::: "memory");
    const uint64_t token = full_seq_begin();
    asm volatile("fence iorw, iorw" ::: "memory");
    for (uint64_t cpu = 0; cpu <= up_count && cpu < CONFIG_MAX_CPUS; ++cpu) {
        if ((mask & (1ULL << cpu)) == 0)
            continue;
        if (!kernel::smp::arm_full_fence_token(cpu, token)) {
            kernel::smp::note_shootdown_send_failure();
            return false;
        }
    }
    asm volatile("fence iorw, iorw" ::: "memory");
    for (uint64_t cpu = 0; cpu <= up_count && cpu < CONFIG_MAX_CPUS; ++cpu) {
        if ((mask & (1ULL << cpu)) == 0)
            continue;
        if (!arch::send_shootdown_ipi(cpu)) {
            kernel::smp::note_shootdown_send_failure();
            return false;
        }
    }
    return ack_wait_done(mask, token);
#else
    (void)va;
    (void)context_id;
    (void)all;
    return false;
#endif
}

#if defined(CONFIG_ARCH_X86_64)
} // namespace kernel

namespace arch {

bool ShootdownBatch::queue_remote_ticket(uint64_t cpu, uint64_t va,
                                         uint16_t pcid, bool all,
                                         uint64_t *ticket_out) noexcept {
    if (cpu >= CONFIG_MAX_CPUS || ticket_out == nullptr)
        return false;
    if ((va & (arch::PAGE_SIZE - 1)) != 0)
        return false;
    kernel::sync::IrqSpinLockGuard lock(slot_locks_[cpu]);
    CpuSlot &slot = slots_[cpu];
    uint64_t count = __atomic_load_n(&slot.count, __ATOMIC_ACQUIRE);
    if (count >= BATCH_SLOTS)
        return false;
    uint64_t ticket = __atomic_add_fetch(&slot.issued, 1ULL, __ATOMIC_ACQ_REL);
    uint64_t pos = count;
    while (pos > 0 && slot.entries[pos - 1].va > va) {
        slot.entries[pos] = slot.entries[pos - 1];
        --pos;
    }
    slot.entries[pos].va = va;
    slot.entries[pos].pcid = pcid;
    slot.entries[pos].all = all;
    __atomic_store_n(&slot.count, count + 1ULL, __ATOMIC_RELEASE);
    *ticket_out = ticket;
    return true;
}

bool ShootdownBatch::queue_remote(uint64_t cpu, uint64_t va, uint16_t pcid) {
    return queue_remote(cpu, va, pcid, false);
}

bool ShootdownBatch::queue_remote(uint64_t cpu, uint64_t va, uint16_t pcid,
                                  bool all) {
    uint64_t ticket = 0;
    return queue_remote_ticket(cpu, va, pcid, all, &ticket);
}

uint64_t ShootdownBatch::flush_target(uint64_t cpu) noexcept {
    if (cpu >= CONFIG_MAX_CPUS)
        return 0;
    uint64_t sends = 0;
    CpuSlot &slot = slots_[cpu];
    uint64_t ticket = __atomic_load_n(&slot.issued, __ATOMIC_ACQUIRE);
    while (__atomic_load_n(&slot.applied, __ATOMIC_ACQUIRE) < ticket) {
        if (!arch::send_shootdown_ipi(cpu)) {
            __atomic_fetch_add(&send_failures_, 1ULL, __ATOMIC_RELAXED);
            break;
        }
        __atomic_fetch_add(&sends_, 1ULL, __ATOMIC_RELAXED);
        ++sends;
        uint64_t spins = 0;
        while (__atomic_load_n(&slot.applied, __ATOMIC_ACQUIRE) < ticket) {
            if (++spins > 1000000ULL) {
                __atomic_fetch_add(&drain_timeouts_, 1ULL, __ATOMIC_RELAXED);
                return sends;
            }
            arch::pause();
        }
        if (__atomic_load_n(&slot.count, __ATOMIC_ACQUIRE) == 0)
            break;
        ticket = __atomic_load_n(&slot.issued, __ATOMIC_ACQUIRE);
    }
    return sends;
}

bool ShootdownBatch::flush_target_ack(uint64_t cpu, uint64_t ticket) noexcept {
    if (cpu >= CONFIG_MAX_CPUS || ticket == 0)
        return false;
    CpuSlot &slot = slots_[cpu];
    if (__atomic_load_n(&slot.applied, __ATOMIC_ACQUIRE) >= ticket)
        return true;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (!arch::send_shootdown_ipi(cpu)) {
        __atomic_fetch_add(&send_failures_, 1ULL, __ATOMIC_RELAXED);
        return false;
    }
    __atomic_fetch_add(&sends_, 1ULL, __ATOMIC_RELAXED);
    uint64_t spins = 0;
    const uint64_t start = arch::Timer::ticks();
    while (__atomic_load_n(&slot.applied, __ATOMIC_ACQUIRE) < ticket) {
        if (++spins >= kernel::kAckSpinLimit ||
            (arch::Timer::ticks() - start) >= kernel::kAckTickLimit) {
            __atomic_fetch_add(&drain_timeouts_, 1ULL, __ATOMIC_RELAXED);
            return false;
        }
        arch::pause();
    }
    return true;
}

void ShootdownBatch::handle_cpu(uint64_t cpu) noexcept {
    if (cpu >= CONFIG_MAX_CPUS)
        return;
    CpuSlot &slot = slots_[cpu];
    BatchEntry local[BATCH_SLOTS];
    uint64_t count = 0;
    uint64_t batch_issued = 0;
    {
        kernel::sync::IrqSpinLockGuard lock(slot_locks_[cpu]);
        count = __atomic_load_n(&slot.count, __ATOMIC_ACQUIRE);
        if (count > BATCH_SLOTS)
            count = BATCH_SLOTS;
        for (uint64_t i = 0; i < count; ++i)
            local[i] = slot.entries[i];
        batch_issued = __atomic_load_n(&slot.issued, __ATOMIC_ACQUIRE);
        __atomic_store_n(&slot.count, 0ULL, __ATOMIC_RELEASE);
    }
    for (uint64_t i = 0; i < count; ++i) {
        if (local[i].all) {
            tlb_purge_all();
        } else {
            ArchPageTable::tlb_flush_va_asid(local[i].va, local[i].pcid);
        }
        uint64_t idx = __atomic_load_n(&applied_log_count_, __ATOMIC_RELAXED);
        while (idx < APPLIED_LOG &&
               !__atomic_compare_exchange_n(&applied_log_count_, &idx, idx + 1,
                                            false, __ATOMIC_RELAXED,
                                            __ATOMIC_RELAXED)) {
        }
        if (idx < APPLIED_LOG)
            __atomic_store_n(&applied_log_[idx], local[i].va,
                             __ATOMIC_RELAXED);
    }
    if (count > 0)
        __atomic_fetch_add(&applied_, count, __ATOMIC_RELAXED);
    uint64_t cur = __atomic_load_n(&slot.applied, __ATOMIC_ACQUIRE);
    while (batch_issued > cur) {
        if (__atomic_compare_exchange_n(&slot.applied, &cur, batch_issued,
                                        false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE))
            break;
    }
}

} // namespace arch
#else
} // namespace kernel
#endif
