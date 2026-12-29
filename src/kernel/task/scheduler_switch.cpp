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

/// @file scheduler_switch.cpp
/// @brief Deferred-switch arm machinery for Scheduler (issue #323).
///        Pure move out of scheduler.cpp: no logic changes.

#include <kernel/task/scheduler.hpp>
#include <kernel/task/sched_context.hpp>
#include <kernel/task/scheduler_switch_internal.hpp>
#include <kernel/task/scheduler_queue_internal.hpp> // #718 INV-CLR-2 detach
#include <kernel/task/scheduler_integrity.hpp>
#include <kernel/task/scheduler_debug_internal.hpp> // issue #323 g_diag_switch_count
#include <kernel/task/scheduler_path.hpp>
#include <kernel/task/park_trace.hpp> // issue #647 Phase-2 Dispatch witness
#include <kernel/task/idle_monitor.hpp> // issue #323 idle_note_progress
#include <kernel/core/global_state.hpp>
#include <kernel/memory/vmm.hpp> // issue #323 VMM::get_kernel_pml4 (switch publish path)
#include <kernel/debug/ipc_sched_trace.hpp>
#include <kernel/arch/timer.hpp>
#include <kernel/arch/gdt.hpp>
#include <kernel/arch/io.hpp>
#include <kernel/arch/msr.hpp>
#include <kernel/arch/hal/irq_guard.hpp>
#include <kernel/sync/spinlock_guard.hpp>
#include <kernel/sync/spinlock_order.hpp> // M3: INV-C1 gate for try_direct_switch
#include <kernel/test/park_seam.hpp> // Issue #556: direct-switch seam waiver
#include <lib/logger.hpp>
#include <assert.hpp>
#include <kernel/arch/hal/context_id.hpp>

namespace kernel {

using sched_verify::task_stack_ptr;
using sched_verify::validate_switch;
using sched_verify::is_boot_stack_rsp;
using sched_verify::report_corruption;
using sched_verify::validate_task_ptr;
#if defined(CONFIG_ARCH_X86_64)
using sched_verify::validate_iret_frame;
#endif
// Issue #323 switch strand: current_sp()/IRET_* moved to the shared
// switch-internal home; import them so the moved bodies stay byte-identical.
using sched_switch::current_sp;
using sched_switch::IRET_CS_IDX;
using sched_switch::IRET_RFLAGS_IDX;
using sched_switch::IRET_RIP_IDX;

namespace {
// Issue #513 2.9: discard save area for foreign-frame terminations. When
// the faulting frame lives on a victim task's stack (misattributed trap),
// the epilogue's `mov [save], rsp` must not land in the terminated task's
// context.sp — that would publish a victim-stack address as the dead
// task's resume point (consumed by the RSP-owner scan and wake paths).
// Single-writer per hart (trap-entry fault path only); consumed once.
uint64_t s_discard_rsp[CONFIG_MAX_CPUS] = {};

/// @brief #718 INV-SAVE-OWNER-1: valid window for the live RSP that the
///        next apply will save into the arm's target.  Keyed on the LIVE
///        RSP (not the saved context): while the harness runs on the
///        boot stack its saved context may still sit on its TCB stack.
/// @param t        Save-owner task.
/// @param live_rsp RSP that will be saved at apply.
/// @param base     Out: window base.
/// @param top      Out: window top (exclusive).
void save_window_of(TaskControlBlock &t, uint64_t live_rsp, uint64_t &base,
                    uint64_t &top) noexcept {
    base = reinterpret_cast<uint64_t>(t.kernel_stack);
    top = t.kernel_stack_top;
    if (&t == Scheduler::get_harness_task() && live_rsp != 0 &&
        live_rsp >= reinterpret_cast<uint64_t>(_stack_start) &&
        live_rsp < reinterpret_cast<uint64_t>(_stack_end)) {
        base = reinterpret_cast<uint64_t>(_stack_start);
        top = reinterpret_cast<uint64_t>(_stack_end);
    }
}

#if defined(CONFIG_ARCH_X86_64)
/// @brief Publish the kstack base/top bounds the x86 apply-time RSP-owner
///        check validates against (issue #718, INV-CLR-2).  The harness
///        legitimately runs on the linker boot stack, so when the target is
///        the harness and its saved RSP lies in [_stack_start,_stack_end)
///        publish the boot-stack bounds; otherwise the task's own kernel
///        stack.  Shared by both x86 arm publish sites so the asm range
///        check and the C++ validator always agree.
void publish_x86_kstack_bounds(TaskControlBlock &next) noexcept {
    const uint64_t nsp = task_stack_ptr(&next);
    uint64_t base = reinterpret_cast<uint64_t>(next.kernel_stack);
    uint64_t top = next.kernel_stack_top;
    if (&next == Scheduler::get_harness_task() && nsp != 0 &&
        nsp >= reinterpret_cast<uint64_t>(_stack_start) &&
        nsp < reinterpret_cast<uint64_t>(_stack_end)) {
        base = reinterpret_cast<uint64_t>(_stack_start);
        top = reinterpret_cast<uint64_t>(_stack_end);
    }
    __atomic_store_n(&Scheduler::SwSlots::load_kstack_base(), base,
                     __ATOMIC_RELEASE);
    __atomic_store_n(&Scheduler::SwSlots::load_kstack_top(), top,
                     __ATOMIC_RELEASE);
}
#endif // CONFIG_ARCH_X86_64
} // namespace
using sched_switch::IRET_RSP_IDX;
using sched_switch::IRET_SS_IDX;
using sched_switch::H2_EV_ARM;
using sched_switch::H2_EV_APPLY;
using sched_switch::H2_EV_CLR_RMS;
using sched_switch::H2_EV_CLR_SET;
using sched_switch::H2_EV_CLR_MISC;
using sched_switch::H2_EV_IDLE_ARM;
#if defined(CONFIG_DEBUG)
using sched_debug::g_diag_switch_count;
#endif

/// @brief Clear every deferred-switch arm atom on @p cpu and bump the
///        generation (issue #718, INV-CLR-1).  See the declaration in
///        scheduler_switch_internal.hpp for the full contract.
///
/// Save-first fail-closed order: an epilogue observing non-null
/// save_rsp_to cannot observe the later field clears (x86 TSO FIFO; weak
/// arches pair the stores with acquire fences), and one observing
/// save_rsp_to==0 skips at its first check.  Generation is bumped LAST so
/// any epilogue that captured the pre-clear generation fails its re-check.
///
/// @param cpu Target CPU slot (taken modulo CONFIG_MAX_CPUS).
void sched_switch::clear_pending_switch_atoms(uint64_t cpu) noexcept {
    const uint64_t slot = cpu % CONFIG_MAX_CPUS;
    // Masks the CALLING CPU only (nested in an ISR is a no-op).  Not a
    // lock-rank take - same precedent as republish_entry_kstack.
    arch::IrqGuard irq_guard{};
    __atomic_store_n(&scheduler_save_rsp_to[slot], (uint64_t *)nullptr,
                     __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&scheduler_save_stack_base[slot], (uint64_t)0,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&scheduler_save_stack_top[slot], (uint64_t)0,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&scheduler_load_rsp_from[slot], (uint64_t)0,
                     __ATOMIC_RELEASE);
    __atomic_store_n(&scheduler_load_cr3_from[slot], (uint64_t)0,
                     __ATOMIC_RELEASE);
    __atomic_store_n(&scheduler_load_tls_from[slot], (uint64_t)0,
                     __ATOMIC_RELEASE);
    __atomic_store_n(&scheduler_next_task_id[slot], UINT64_MAX,
                     __ATOMIC_RELEASE);
    // Issue #221: a cleared arm must not leave a standing force-apply
    // behind, or a terminate-era force survives onto the next arm.
    __atomic_store_n(&scheduler_force_apply[slot], (uint64_t)0,
                     __ATOMIC_RELEASE);
    // Issue #718 INV-APPLY-2: every scheduler arm clear also ends this
    // CPU's apply-defer episode and bumps its never-rewound arm epoch
    // before the generation bump LAST.
    kernel::gs::apply_gate_episode_reset_cpu(slot);
    __atomic_fetch_add(&scheduler_switch_generation[slot], 1ULL,
                       __ATOMIC_RELEASE);
}

namespace {
/// @brief #718 INV-SAVE-OWNER-1 re-points (always compiled, relaxed).
uint64_t s_save_owner_rewrite_count = 0;
/// @brief Post-CAS generation changes (accepted bounded residual window).
uint64_t s_save_owner_postcas_gen_mismatch = 0;
} // namespace

uint64_t *sched_switch::discard_save_target(uint64_t cpu) noexcept {
    return &s_discard_rsp[cpu % CONFIG_MAX_CPUS];
}

void sched_switch::validate_pending_save_owner_cpu(uint64_t cpu,
                                                   uint64_t live_rsp) noexcept {
    arch::IrqGuard guard{};
    const uint64_t slot = cpu % CONFIG_MAX_CPUS;
    const uint64_t gen0 = __atomic_load_n(&scheduler_switch_generation[slot],
                                          __ATOMIC_ACQUIRE);
    uint64_t *save = __atomic_load_n(&scheduler_save_rsp_to[slot],
                                     __ATOMIC_ACQUIRE);
    if (save == nullptr)
        return;
    uint64_t *discard = sched_switch::discard_save_target(slot);
    if (save == discard)
        return; // idempotent: already the discard sink
    const uint64_t base = __atomic_load_n(&scheduler_save_stack_base[slot],
                                          __ATOMIC_RELAXED);
    const uint64_t top = __atomic_load_n(&scheduler_save_stack_top[slot],
                                         __ATOMIC_RELAXED);
    const uint64_t gen1 = __atomic_load_n(&scheduler_switch_generation[slot],
                                          __ATOMIC_ACQUIRE);
    if (gen1 != gen0)
        return; // arm cleared or republished in between
    const bool mismatch = base == 0 || top == 0 || base >= top ||
                          live_rsp < base || live_rsp >= top;
    if (!mismatch)
        return; // legitimate save: the window owns the live RSP
    if (!__atomic_compare_exchange_n(&scheduler_save_rsp_to[slot], &save,
                                     discard, false, __ATOMIC_ACQ_REL,
                                     __ATOMIC_ACQUIRE))
        return; // raced: another writer changed the arm
    H2_REC(H2_EV_SKIP, gen0,
           __atomic_load_n(&scheduler_switch_generation[slot],
                           __ATOMIC_ACQUIRE),
           H2_SKIP_SAVE_OWNER);
    __atomic_fetch_add(&s_save_owner_rewrite_count, 1ULL, __ATOMIC_RELAXED);
    if (__atomic_load_n(&scheduler_switch_generation[slot],
                        __ATOMIC_ACQUIRE) != gen0)
        __atomic_fetch_add(&s_save_owner_postcas_gen_mismatch, 1ULL,
                           __ATOMIC_RELAXED);
}

void sched_switch::validate_pending_save_owner_local() noexcept {
    sched_switch::validate_pending_save_owner_cpu(arch::cpu_index(),
                                                  sched_switch::current_sp());
}

uint64_t Scheduler::save_owner_rewrite_count() noexcept {
    return __atomic_load_n(&s_save_owner_rewrite_count, __ATOMIC_RELAXED);
}

uint64_t Scheduler::save_owner_postcas_mismatch_count() noexcept {
    return __atomic_load_n(&s_save_owner_postcas_gen_mismatch,
                           __ATOMIC_RELAXED);
}

/// @brief Clear every deferred-switch atom and bump the switch generation.
///        Any ISR that captured the pre-clear generation fails its re-check
///        (isr_stubs.asm jne .restore); any ISR entering after sees
///        save_rsp_to==0.  Called from the apply-side liveness re-check and
///        from task removal paths.
void Scheduler::cancel_pending_switch() noexcept {
    H2_REC(H2_EV_CLR_MISC,
           __atomic_load_n(&Scheduler::SwSlots::next_task_id(), __ATOMIC_RELAXED),
           0, 0);
    // Issue #718 INV-CLR-1: the single runtime clear path (save-first
    // fail-closed order + generation bump last live in the helper).
    sched_switch::clear_pending_switch_atoms(Scheduler::SwSlots::this_cpu());
    // Issue #513 V2: the continuing task keeps a valid slot instead of a
    // zeroed one — the next U-trap on this hart must not park for a
    // cleared arm. Republish for whoever is current now (writer table).
    // Issue #718: bump-before-republish is safe: the helper cleared
    // save_rsp_to first, so no active arm can observe this republish.
    republish_entry_kstack(3); // site: cancel
}

/// @brief Bill (ns_monotonic() - exec_stamp_ns) into the task's executed-ns
///        totals (issue #21 — feeds admission, WCET validation, SYS_TIMES).
///        Saturating adds (never wrap); always restamps.  A zero stamp means
///        "never stamped" (fresh task): stamp without billing so the first
///        charge never bills creation-to-first-dispatch as execution.
///        Caller must hold scheduler_lock_ (or run IRQ-off on the tick path)
///        so the add+restamp is atomic — never double-charge, never lose.
/// @param t Task to charge (must be the running task or a terminating task).
void charge_exec(TaskControlBlock &t) noexcept {
    const uint64_t now = arch::Timer::ns_monotonic();
    if (t.exec_stamp_ns == 0) {
        t.exec_stamp_ns = now;
        return;
    }
    const uint64_t delta =
        (now >= t.exec_stamp_ns) ? now - t.exec_stamp_ns : 0;
    if (delta > 0) {
        t.exec_ns_total = (t.exec_ns_total > UINT64_MAX - delta)
                              ? UINT64_MAX
                              : t.exec_ns_total + delta;
        t.exec_period_ns = (t.exec_period_ns > UINT64_MAX - delta)
                               ? UINT64_MAX
                               : t.exec_period_ns + delta;
    }
    t.exec_stamp_ns = now;
}

/// @brief Stamp a task being switched in: it starts accruing from now, and
///        any stale stamp (e.g. from a previous quantum) is discarded so no
///        descheduled interval is ever billed (issue #21).
/// @param t Task being dispatched.
static void stamp_exec(TaskControlBlock &t) noexcept {
    t.exec_stamp_ns = arch::Timer::ns_monotonic();
}

void Scheduler::set_current_index(uint64_t idx) noexcept {
    uint64_t i = 0;
    for (auto *t = all_tasks_.first_ptr(); t; t = all_tasks_.next_ptr(t)) {
        if (i++ == idx) {
            set_current_ptr(t);
            // Issue #513: snapshot/test restores repoint current without
            // dispatching. A user task re-identified here may resume via
            // the no-switch path (next == current), which publishes
            // nothing — publish its pair now so its next U-trap does not
            // land on a stale slot. Kernel current leaves the slot alone.
            republish_entry_kstack(6);
            return;
        }
    }
}

void Scheduler::set_current_task(TaskControlBlock *t) noexcept {
    // #718 INV-SAVE-OWNER-1: the runner-change hook runs inside
    // set_current_ptr below (single call site, one record per rewrite).
    if (t && t->magic == TaskControlBlock::TCB_MAGIC) {
        // Issue #172: adoption path publishes placement like a dispatch.
        __atomic_store_n(&t->running_on_cpu, Scheduler::sched_cpu(),
                         __ATOMIC_RELEASE);
        set_current_ptr(t);
        // Issue #513 M1: a bare current publish leaves the trap-entry
        // kstack slot naming whoever ran before. Republish for the new
        // current (no-op while an arm is in flight).
        republish_entry_kstack(1); // site: set_current_task
    }
}

/// #706 INV-1a: repair THIS CPU's published current from its own live RSP.
/// Runs only on the owning CPU (AP tick, timer-ISR context), before the RMS
/// try_lock - no lock, no allocation, bounded scan.
void Scheduler::reconcile_own_current_from_rsp() noexcept {
    const uint64_t live_rsp = sched_switch::current_sp();
    TaskControlBlock *owner = nullptr;
    for (uint64_t ti = 0; ti < Scheduler::task_count(); ++ti) {
        auto *candidate = Scheduler::task_at(ti);
        if (candidate == nullptr ||
            candidate->magic != TaskControlBlock::TCB_MAGIC)
            continue;
        const uint64_t stack_base =
            reinterpret_cast<uint64_t>(candidate->kernel_stack);
        if (candidate->kernel_stack != nullptr &&
            candidate->kernel_stack_top != 0 && live_rsp >= stack_base &&
            live_rsp < candidate->kernel_stack_top) {
            owner = candidate;
            break;
        }
    }
    auto *const cached = current_task();
    if (owner != nullptr) {
        // The RSP owner is the physical runner: adopt it if the cache
        // drifted. Never repoint away from it (INV-197).
        if (owner != cached) {
            set_current_task(owner);
        }
        return;
    }
    // No TCB owns the live RSP.  Only then may the cache be dropped to own
    // idle - and only when the cached task provably does not hold the live
    // RSP either (a boot-stack runner keeps its cache).
    const bool cached_holds_rsp =
        cached != nullptr && cached->magic == TaskControlBlock::TCB_MAGIC &&
        cached->kernel_stack != nullptr && cached->kernel_stack_top != 0 &&
        live_rsp >= reinterpret_cast<uint64_t>(cached->kernel_stack) &&
        live_rsp < cached->kernel_stack_top;
    if (!cached_holds_rsp) {
        set_current_task(own_idle());
    }
}

/// @brief Republish the trap-entry kstack slot for the current task
///        (issue #513 M1 writer-table closure). See scheduler.hpp.
///        Only the no-arm case publishes: with an arm in flight the slots
///        belong to the arm's target, and touching them here would steer
///        the pending apply onto the wrong stack.
void Scheduler::republish_entry_kstack(uint64_t site) noexcept {
    (void)site;
    // No arm-guard: arms no longer publish load_kstack_* (see the arm
    // publish sites), so there is no arm-owned slot state to protect.
    // Publishing current unconditionally (when user) is safe: an
    // in-flight arm republishes next at apply time.
    arch::IrqGuard iguard{};
    auto *c = current_task();
    // Publish current's pair when current is a user task with a valid
    // kstack. Deliberately NO live-RSP check and NO invalidation: the
    // live RSP belongs to the caller (harness setup, tick, drop-arm),
    // not necessarily to current, and zeroing here strands a live
    // user task whose next trap then parks on slot==0 (issue #513
    // face-I stall). A stale-but-plausible slot is policed at trap time
    // instead (validate_trap_frame trips instead of corrupting).
    if (c && c->magic == TaskControlBlock::TCB_MAGIC && c->is_user_ &&
        c->kernel_stack != nullptr && c->kernel_stack_top != 0) {
        __atomic_store_n(&Scheduler::SwSlots::load_kstack_base(),
                         reinterpret_cast<uint64_t>(c->kernel_stack),
                         __ATOMIC_RELEASE);
        __atomic_store_n(&Scheduler::SwSlots::load_kstack_top(),
                         c->kernel_stack_top, __ATOMIC_RELEASE);
    }
}

void Scheduler::set_current(TaskControlBlock &task) noexcept {
    ENSURE(validate_task_ptr(&task, "set_current"));
    auto *old = current_task();
    if (old == &task) {
        // Same-task set_current: a no-op, but a pending deferred-switch arm
        // must not survive — and if the preempted current was set READY +
        // enqueued by switch_to_task (boot-stack harness), restore it to
        // RUNNING so next_task() cannot skip it and fall to idle (INV-4).
        uint64_t armed = __atomic_load_n(&Scheduler::SwSlots::next_task_id(),
                                         __ATOMIC_RELAXED);
        H2_REC(H2_EV_CLR_SET, armed, 0, 0);
        // Issue #718 INV-CLR-1: single clear path (save-first, gen last).
        sched_switch::clear_pending_switch_atoms(Scheduler::SwSlots::this_cpu());
        restore_preempted_current(old, armed);
        return;
    }
    // Invariant: a task that is physically executing (current) must never sit
    // in the ready queue, or next_task() will re-select it.  The idle/harness
    // task runs at priority 0xFFFFFFFF, so leaving it queued makes it always
    // preempt — wedging the `all` suite (e.g. deadlocking at
    // ipc_send_sync_no_cli / test 536).  Remove the previous current so it is
    // no longer eligible; it stays resumable because next_task() returns it as
    // the idle/default task when no other task is ready.
    if (old && old->magic == TaskControlBlock::TCB_MAGIC && old->in_ready_queue_) {
        // remove() unlinks old from the intrusive list AND clears
        // in_ready_queue_/rq_priority_ itself.  Clearing in_ready_queue_ here
        // first would make TaskQueue::remove early-return (it guards on
        // !in_ready_queue_), leaving old physically linked with a stale
        // runq_next_/runq_prev_ — a dangling node that later corrupts the list
        // (pop_front dereferences a freed/reused TCB → #GP) once old is freed.
        rq_own().remove(*old, old->rq_priority_);
    }
    // State symmetry: a pending deferred-switch arm is being discarded here.
    // If the preempted current (the boot-stack harness) was set READY +
    // enqueued by switch_to_task, restore it to RUNNING and re-enqueue the
    // armed target so neither is stranded (INV-4 / INV-2, H2 residual).
    uint64_t armed = __atomic_load_n(&Scheduler::SwSlots::next_task_id(), __ATOMIC_RELAXED);
    H2_REC(H2_EV_CLR_SET, armed, 0, 0);
    // Issue #718 INV-CLR-1: single clear path (save-first, gen last).
    sched_switch::clear_pending_switch_atoms(Scheduler::SwSlots::this_cpu());
    restore_preempted_current(old, armed);

    // Re-enqueue the previous task if it is still runnable but NOT current
    // or idle.  Without this, a higher-priority task that was preempted by a
    // lower-priority one (e.g. IPC receiver after wakeup) cannot be found
    // again — it is not in the ready queue and not current, so the scheduler
    // has no path to dispatch it (lazy rebuild in next_task only runs when
    // dequeue_highest returns null, which never happens while the receiver
    // sits in the queue).  See docs/specs/ipc.md §4 (H2) and
    // docs/specs/scheduler.md §6 (VIOL-1).
    // Issue #250: consume a wake-while-current deferral the same way as
    // switch_to_task (clear-then-inner: enqueue_ready would re-defer
    // since old is still current until set_current_ptr below).
    if (old && old != &task && !is_idle_task(old) &&
        old->magic == TaskControlBlock::TCB_MAGIC &&
        (old->state == TaskState::READY ||
         old->state == TaskState::RUNNING)) {
        // Issue #522: ownership guard (mirrors the H2 guard in
        // enqueue_ready).  The impersonation pattern (ScopedCurrentTask
        // over an unregistered task) linked the outgoing task here; the
        // aarch64 epilogue then applied the resulting arm
        // unconditionally and the CPU resumed an unregistered task with
        // DAIF masked (silent stall in idle_mem_overhead_bounded).  An
        // unowned TCB stays current-resumable via set_current_ptr below
        // but never enters dispatch.
        if (Scheduler::find_task(old->id) != old) {
            // Issue #582 INV-RQ-2: the refusal leaves the TCB byte-identical
            // (no defensive flag write — the TCB is not owned here).  A
            // stale flag trips the typed AlreadyQueued refusal + sweep.
        } else {
            old->ready_deferred_ = false;
            enqueue_ready_inner(*old);
        }
    }

    set_current_ptr(&task);
    // Issue #513: republish the trap-entry slot for the newly published
    // current (writer table). Unconditional: arms no longer publish the
    // slot, so there is no arm-owned state to protect; this keeps a
    // no-switch resume covered.
    republish_entry_kstack(2);
}

/// @brief Restore scheduler state after a deferred-switch arm is cleared
///        WITHOUT being applied (CLR-RMS / CLR-SET / CLR-MISC symmetry).
///
/// switch_to_task() performs two side effects on the preempted current task
/// before publishing the arm (scheduler.cpp:2176-2178): it sets the current
/// task READY and enqueues it (when it was RUNNING or on the boot stack), and
/// sets the target RUNNING.  When the arm is later cleared instead of applied,
/// those side effects must be undone, otherwise the physically-running harness
/// (boot-stack current) is left `state=READY, in_ready_queue_=true` — INV-4 —
/// so next_task() skips it and falls through to idle (the H2 residual hang).
///
/// Caller must hold scheduler_lock_ or have IRQs disabled.  All runq ops used
/// here are lock-free and idempotent (TaskQueue::remove early-returns for a
/// node not physically in the queue; enqueue_ready refuses double-enqueues),
/// matching the drop_arm path (scheduler.cpp:3054-3074).
///
/// @param current        The preempted current task (the physical runner).
/// @param armed_target_id The `scheduler_next_task_id` captured BEFORE the
///                        atoms were cleared; UINT64_MAX if none.
void restore_preempted_current(TaskControlBlock *current,
                                      uint64_t armed_target_id) noexcept {
    if (current && current->magic == TaskControlBlock::TCB_MAGIC) {
        if (current->in_ready_queue_) {
            Scheduler::dequeue_ready(*current);
        }
        // Only undo switch_to_task's publish side effect (READY) — never
        // resurrect a TERMINATED or BLOCKED current (self-terminated trampoline
        // task or a blocked-impersonated peer); forcing those to RUNNING would
        // re-enqueue them at the next switch_to_task and dispatch a zombie.
        if (current->state == TaskState::READY) {
#ifdef CONFIG_DEBUG
            if (current == Scheduler::get_harness_task()) {
                kernel::debug::trace("[H2-RESTORE] harness READY->RUNNING armed=");
                // trace() takes one uint64; format the id into a small buffer.
                char buf[24];
                int p = 0;
                p = kernel::debug::fmt_u64(buf, p, armed_target_id);
                buf[p] = 0;
                kernel::debug::trace(buf);
            }
#endif
            current->state = TaskState::RUNNING;
        }
    }
    // Re-enqueue the armed target (undo switch_to_task's RUNNING + the dequeue
    // next_task() performed when selecting it) so it is not stranded (INV-2).
    if (armed_target_id != UINT64_MAX && armed_target_id != 0) {
        auto *target = Scheduler::find_task(armed_target_id);
        if (target && target != current && !Scheduler::is_idle_task(target) &&
            target->magic == TaskControlBlock::TCB_MAGIC &&
            (target->state == TaskState::READY ||
             target->state == TaskState::RUNNING) &&
            // Issue #718 INV-CLR-2: never double-insert - a target already
            // linked in the bitmap queue or the EDF list stays untouched.
            !target->in_ready_queue_ && !target->in_edf_queue_) {
            Scheduler::set_task_ready(*target);
        }
    }
    // Issue #513: the H2-RESTORE path changed who runs without publishing
    // slots. Republish for the restored current (writer table; no-op while
    // an arm is in flight).
    Scheduler::republish_entry_kstack(4); // site: restore
}

// ---------------------------------------------------------------------------
// switch_to_task
// ---------------------------------------------------------------------------

/// @brief Lazily assign a user context ID at first root publish
///        (issue #352; arch-neutral twin of publish_pcid_for).
///        Same choke-point contract (scheduler_lock_ at both publish
///        sites, once per lifetime, 0 when unsupported).  x86_64
///        delegates to the PCID allocator, aarch64/riscv64 to ASID.
static uint16_t publish_context_id_for(TaskControlBlock &next) noexcept {
    if (next.is_user_ && next.pcid_ == 0 && arch::context_id_supported())
        next.pcid_ = arch::context_id_alloc();
    return next.pcid_;
}

void switch_to_task(TaskControlBlock *current, TaskControlBlock &next,
                    sync::SpinLock *held_lock = nullptr) {
#if defined(CONFIG_DEBUG)
    __atomic_fetch_add(&g_diag_switch_count, 1ULL, __ATOMIC_RELAXED);
#endif
    auto release_lock = [&]() {
        if (held_lock) {
            held_lock->unlock();
            held_lock = nullptr;
        }
    };

    if (!validate_switch(current, &next, "switch")) {
        report_corruption("switch");
        release_lock();
        return;
    }
    if (next.state != TaskState::READY && next.state != TaskState::RUNNING) {
        report_corruption("switch next state");
        release_lock();
        return;
    }
    if (current == &next) {
        release_lock();
        return;
    }
    // Issue #718 INV-CLR-2: normalize the target before arming.  A target
    // that is still linked in the bitmap ready queue or the EDF list (e.g.
    // selected without a dequeue, or reached via the terminate_err
    // self-current peek path) must be detached here: the apply-time
    // validator requires RUNNING && !in_ready_queue_ && !in_edf_queue_,
    // and a queued RUNNING target desynchronizes queue order from state.
    // Every path below that abandons the arm re-enqueues with a
    // both-flag guard, so normalization stays balanced.
    if (next.in_ready_queue_) {
        Scheduler::rq_task(next).remove(next, next.rq_priority_);
    }
    if (next.in_edf_queue_) {
        sched_queue::edf_remove(next, Scheduler::queue_target(next));
    }
    kernel::dispatch_step(kernel::SchedDispatchSteps::Validate); // issue #347
    // Issue #285: dispatch = forward progress for the stall detector.
    // Runs under the caller's scheduler_lock_/IRQ-off discipline.
    idle_note_progress(next, arch::Timer::ticks());

    uint64_t *save_target = &task_stack_ptr(current);
    // #718 INV-SAVE-OWNER-1: save window, computed after owner resolution.
    uint64_t save_base = 0;
    uint64_t save_top = 0;
    bool cur_is_boot_stack = false;
    {
        uint64_t cur_rsp{};
        cur_rsp = current_sp();
        TaskControlBlock *owner = nullptr;
        const uint64_t cbase = reinterpret_cast<uint64_t>(current->kernel_stack);
        const bool cur_in_own_stack =
            current->kernel_stack && current->kernel_stack_top &&
            cur_rsp >= cbase && cur_rsp < current->kernel_stack_top;
        // Stack low-water mark: track the deepest RSP ever observed on this
        // task's kernel stack (grows down).  Sampled on every switch-out so
        // the `tasks` command can report high-water (used) / low-water (free).
        if (cur_in_own_stack &&
            (current->kstack_low_water_ == 0 ||
             cur_rsp < current->kstack_low_water_)) {
            current->kstack_low_water_ = cur_rsp;
        }
        if (is_boot_stack_rsp(cur_rsp)) {
            // H2 (docs/specs/ipc.md §4): the live RSP is on the kernel
            // boot stack — the harness (init/PID 1) runs there in test mode and
            // never switched onto its TCB kernel_stack, so NO TCB kernel_stack
            // covers this RSP.  Owner-resolution must NOT scan peers here: if
            // current_task() has drifted onto a peer TCB, saving into
            // `&task_stack_ptr(current)` would write the boot-stack RSP into the
            // peer's context.rsp (deferred-switch corruption).  Bind the save to
            // the harness TCB explicitly; the boot stack belongs to the harness,
            // not to any peer.
            auto *h = Scheduler::get_harness_task();
            owner = (h && h->magic == TaskControlBlock::TCB_MAGIC) ? h : current;
            cur_is_boot_stack = true;
        } else if (!cur_in_own_stack) {
            // The live RSP is not on the current task's own kernel stack.  Scan
            // all tasks for the real owner (drift correction: current_task()
            // may point at a peer TCB while the CPU actually runs on another
            // task's stack).
            for (uint64_t ti = 0; ti < Scheduler::task_count(); ++ti) {
                auto *tt = Scheduler::task_at(ti);
                if (!tt || tt->magic != TaskControlBlock::TCB_MAGIC)
                    continue;
                uint64_t tb = reinterpret_cast<uint64_t>(tt->kernel_stack);
                if (tt->kernel_stack && tt->kernel_stack_top &&
                    cur_rsp >= tb && cur_rsp < tt->kernel_stack_top) {
                    owner = tt;
                    break;
                }
            }
            if (owner == nullptr) {
                // The RSP sits on a foreign stack owned by NO TCB — the harness
                // (PID 1) running in test mode on a non-TCB boot stack (e.g.
                // outside the linker .boot_stack section).  Bind the save to the
                // harness and mark it for re-enqueue below so it is not stranded
                // (INV-2) when preempted.
                auto *h = Scheduler::get_harness_task();
                owner = (h && h->magic == TaskControlBlock::TCB_MAGIC) ? h
                                                                       : current;
                cur_is_boot_stack = true;
            }
        }
        if (owner && owner != current) {
            current = owner;
            Scheduler::set_current(*owner);
        }
        // Issue #21: bill the outgoing task's quantum, stamp the incoming
        // one - AFTER owner resolution, so a drifted current cache never
        // bills a task that is not the physical runner (issue #722).  Both
        // run under the caller's scheduler_lock_/IRQ-off discipline, so the
        // add+restamp pairs are atomic - no double-charge, no lost quantum:
        // set_current()/restore_preempted_current() never bill, and this is
        // the only charge_exec/stamp_exec site on the switch path.
        charge_exec(*current);
        stamp_exec(next);
        kernel::dispatch_step(kernel::SchedDispatchSteps::ChargeStamp); // #347
        // H2 root fix (ROADMAP §v0.4.0): the owner-resolution above can
        // correct `current` to the PHYSICAL runner while `next` is that same
        // task — a condition that was already checked at entry (see above) but
        // can become true HERE, after the check.  Publishing a deferred switch
        // in this state is a SELF-switch: the ISR would save a fresh RSP into
        // the runner's context.rsp (save_target == &task_stack_ptr(next)) and
        // then iretq the PRE-SAVE (stale) load_rsp_from value, displacing the
        // runner onto a stale/fossil iret frame (docs/specs/ipc.md §4 H2).  No-op
        // instead: the runner keeps executing.  Mirror the bad-frame no-op's
        // queue-membership cleanup (state=RUNNING, out of the runq) so an
        // INV-4 leftover cannot strand it.
        if (current == &next) {
            next.state = TaskState::RUNNING;
            // Issue #582: typed detach (splices when contained, then
            // clears flag+links+prio as one unit) instead of raw field
            // writes — a merely-flag-cleared node would desync.
            Scheduler::rq_task(next).detach(next);
            release_lock();
            return;
        }
        kernel::dispatch_step(kernel::SchedDispatchSteps::OwnerResolve); // #347
        // H2: keep the resolved owner's context.rsp LIVE.  The original
        // scratch-save (layer 2) sent the harness's RSP to
        // s_foreign_rsp_scratch whenever it was not detected on the linker
        // boot stack, permanently freezing context.rsp at the FIRST switch-out
        // frame (e.g. arch_hlt in the daemon wait).  A later deferred switch
        // TO the harness then iretq'd it onto that stale frame, freezing the
        // suite (observed at `all` test 78 / 477, priority_inheritance).  The
        // harness's live RSP IS its true context regardless of which region it
        // runs on — always save it into the owner's own context.rsp.  The
        // apply-side liveness + ownership re-check
        // (scheduler_validate_pending_switch) and the dispatch-guard both
        // reject a stale/foreign arm before it can iretq, so keeping
        // context.rsp current is safe.
        save_target = &task_stack_ptr(current);
        // #718 INV-SAVE-OWNER-1: window for the live RSP saved at apply.
        save_window_of(*current, cur_rsp, save_base, save_top);
#ifdef CONFIG_DEBUG
        // H2 residual-race recorder (debug-only, fires ONLY on the orphaned
        // displacement — the harness physically executing on a non-boot-stack,
        // non-TCB page — never on the normal linker-boot-stack phase).  The
        // iret frame at cur_rsp+136..168 is the CPU-pushed pre-interrupt frame:
        // rip/cs/rflags/rsp/ss of the displaced execution.
        if (cur_is_boot_stack && !is_boot_stack_rsp(cur_rsp)) {
            static bool s_h2w_fired = false;
            if (!s_h2w_fired) {
                s_h2w_fired = true;
                Logger::raw_write("[H2W] orphan-displaced tick=");
                Logger::print_dec(current_cpu().ticks);
                Logger::raw_write(" cur_rsp=0x");
                Logger::print_hex(cur_rsp);
                Logger::raw_write(" ctx_rsp=0x");
                Logger::print_hex(task_stack_ptr(current));
                Logger::raw_write(" callsite=0x");
                Logger::print_hex(
                    reinterpret_cast<uint64_t>(__builtin_return_address(0)));
                Logger::raw_write(" kst=0x");
                Logger::print_hex(
                    reinterpret_cast<uint64_t>(current->kernel_stack));
                Logger::raw_write("-0x");
                Logger::print_hex(current->kernel_stack_top);
                Logger::raw_write("\n");
                const uint64_t *s =
                    reinterpret_cast<const uint64_t *>(cur_rsp);
                for (unsigned i = 0; i < 56; ++i) {
                    Logger::raw_write("  [rsp+");
                    Logger::print_hex(static_cast<uint64_t>(i * 8));
                    Logger::raw_write("]=0x");
                    Logger::print_hex(s[i]);
                    Logger::raw_write("\n");
                }
                // The harness's stored kslot iret frame — the rsp field at
                // +160 is what the NEXT dispatch's iretq would load.
                const uint64_t *cf =
                    reinterpret_cast<const uint64_t *>(task_stack_ptr(current));
                Logger::raw_write("  ctx-frame: rip=0x");
                Logger::print_hex(cf[136 / 8]);
                Logger::raw_write(" cs=0x");
                Logger::print_hex(cf[144 / 8]);
                Logger::raw_write(" rflags=0x");
                Logger::print_hex(cf[152 / 8]);
                Logger::raw_write(" rsp=0x");
                Logger::print_hex(cf[160 / 8]);
                Logger::raw_write(" ss=0x");
                Logger::print_hex(cf[168 / 8]);
                Logger::raw_write("\n");
#if defined(CONFIG_ARCH_X86_64)
                // Walk the harness's kslot stack PTE chain (read via the
                // direct map) to see WHICH phys the kslot VA maps right now.
                // The CR3/PM4L walk is x86_64-specific.
                uint64_t cr3 = 0;
                asm volatile("mov %%cr3, %0" : "=r"(cr3));
                uint64_t kva = reinterpret_cast<uint64_t>(current->kernel_stack);
                const uint64_t HHDM = CONFIG_HHDM_OFFSET;
                uint64_t l4e = *reinterpret_cast<const uint64_t *>(
                    HHDM + (cr3 & 0xFFFFFFFFFF000ULL) +
                    ((kva >> 39) & 0x1FF) * 8);
                uint64_t l3e = *reinterpret_cast<const uint64_t *>(
                    HHDM + (l4e & 0xFFFFFFFFFF000ULL) +
                    ((kva >> 30) & 0x1FF) * 8);
                uint64_t l2e = *reinterpret_cast<const uint64_t *>(
                    HHDM + (l3e & 0xFFFFFFFFFF000ULL) +
                    ((kva >> 21) & 0x1FF) * 8);
                uint64_t l1e = *reinterpret_cast<const uint64_t *>(
                    HHDM + (l2e & 0xFFFFFFFFFF000ULL) +
                    ((kva >> 12) & 0x1FF) * 8);
                uint64_t kphys = l1e & 0xFFFFFFFFFF000ULL;
                Logger::raw_write("  kslot-kva=0x");
                Logger::print_hex(kva);
                Logger::raw_write(" maps-phys=0x");
                Logger::print_hex(kphys);
                Logger::raw_write(" orphan-phys=0x");
                Logger::print_hex(cur_rsp - HHDM);
                Logger::raw_write(" SAME=");
                Logger::print_dec(kphys == (cur_rsp & ~0xFFFULL) ? 1u : 0u);
                Logger::raw_write("\n");
#endif // CONFIG_ARCH_X86_64
            }
        }
#endif
    }

#ifdef CONFIG_DEBUG
    {
        auto &ring = current->debug_switch_ring;
        auto &idx = current->debug_switch_idx;
        auto &rec = ring[idx % TaskControlBlock::DEBUG_SWITCH_RING_SIZE];
        rec.entry_addr =
            reinterpret_cast<uint64_t>(__builtin_return_address(0));
#if defined(CONFIG_ARCH_X86_64)
        rec.exit_rip = current->context.rip;
#elif defined(CONFIG_ARCH_AARCH64)
        rec.exit_rip = current->context.elr_el1;
#endif
        rec.regs = current->context;
        rec.thread_id = current->id;
        rec.consumed_ticks = current->executed_ticks;
        ++idx;
    }
#endif
    {
        uint64_t nsp = task_stack_ptr(&next);
        uint64_t nbase = reinterpret_cast<uint64_t>(next.kernel_stack);
        uint64_t npg = reinterpret_cast<uint64_t>(next.get_page_table());
        // The harness's context.rsp may be a LIVE boot-stack RSP (its genuine
        // test-mode stack, kept current by the boot-stack save in
        // switch_to_task) rather than a TCB kernel-stack address — that is
        // valid, not bad.  Exempt it from the initial nsp-vs-kernel_stack
        // check; frame_ok() below still validates the frame fields (with its
        // own harness boot-stack allowance).
        bool harness_boot_ctx =
            (&next == Scheduler::get_harness_task() && nsp != 0 &&
             nsp >= reinterpret_cast<uint64_t>(_stack_start) &&
             nsp < reinterpret_cast<uint64_t>(_stack_end));
        bool bad =
            (!nsp ||
             (!harness_boot_ctx &&
              (nsp < nbase || nsp >= next.kernel_stack_top)) ||
              (npg != 0 && (npg & 0xFFF) != 0));
        if (!bad) {
            // riscv64 has no frame-validation branch below (x86_64 iret /
            // aarch64 ELR+SPSR only) — the pointer is unused there.
            [[maybe_unused]] const uint64_t *f =
                reinterpret_cast<const uint64_t *>(nsp);
#if defined(CONFIG_ARCH_X86_64)
            uint64_t f_rflags = 0;
            // The iret frame sits above the saved register frame.  Two valid
            // layouts exist: a freshly-created task (task.cpp builds rip first)
            // and a task saved by isr_common (CPU order: ss first).  Both place
            // rflags at +152; rip/cs/rsp/ss are swapped between the two
            // orderings, so validate either one instead of assuming a single
            // fixed order (the wrong order made valid RUN-task frames look
            // corrupt and dropped their switch — wedging the `all` suite).
            uint64_t rip_a = f[IRET_RIP_IDX], cs_a = f[IRET_CS_IDX],
                     rsp_a = f[IRET_RSP_IDX],
                     ss_a = f[IRET_SS_IDX]; // created order (rip first)
            uint64_t rip_b = f[IRET_SS_IDX], cs_b = f[IRET_RSP_IDX],
                     rsp_b = f[IRET_CS_IDX],
                     ss_b = f[IRET_RIP_IDX]; // isr_common/CPU order (ss first)
            f_rflags = f[IRET_RFLAGS_IDX];
            if (!validate_iret_frame(next, nbase, f_rflags, rip_a, cs_a, rsp_a,
                                     ss_a) &&
                !validate_iret_frame(next, nbase, f_rflags, rip_b, cs_b, rsp_b,
                                     ss_b))
                bad = true;
#elif defined(CONFIG_ARCH_AARCH64)
            // AArch64 saved/initial context is the vectors.S save area:
            // x0-x30 (+0..240), sp_el0 (+248), elr_el1 (+256), spsr_el1
            // (+264).  Validate the exception-return state instead of an
            // x86 iret frame: ELR must be non-zero and SPSR must encode a
            // sane AArch64 exception-return mode (EL0t = 0b0000 or
            // EL1h = 0b0101) — a garbage frame (zeroed fresh stack) must
            // never be dispatched.
            uint64_t elr = f[256 / 8];
            uint64_t spsr = f[264 / 8];
            uint64_t mode = spsr & 0xFULL;
            if (elr == 0 || (mode != 0x0 && mode != 0x5)) {
                bad = true;
            }
#endif
        }
        if (bad) {
            // ---- Dispatch guard ----
            // Never iretq into a task whose iret frame is invalid.  This can
            // happen when `next` is the physically-running task but
            // current_task() has drifted onto a peer TCB (the running task
            // was never switched out, so its stack slot at context.rsp+136 is
            // live data, not a CPU-written iret frame).  In that case treat it
            // as a no-op self-switch: keep the physical runner going and correct
            // current_task().  Otherwise skip the dispatch and let the
            // current task continue (the bad task stays queued and is retried
            // once it has a real iret frame).
            uint64_t phys_rsp{};
            phys_rsp = current_sp();
            uint64_t nb = reinterpret_cast<uint64_t>(next.kernel_stack);
            bool next_is_runner =
                (&next == current) ||
                (next.kernel_stack && next.kernel_stack_top &&
                 phys_rsp >= nb && phys_rsp < next.kernel_stack_top);
            if (next_is_runner) {
                // `next` IS the physically-running task (current or a task whose
                // stack the live RSP sits on) but current_task() has drifted
                // onto a peer TCB.  Treat as a no-op self-switch: keep the
                // physical runner going and clear its queue membership so
                // next_task() does not exclude it as `current` and fall through
                // to idle (which would permanently starve the live runner).  A
                // RUNNING task has no valid iret frame (its stack slot at
                // context.rsp+136 is live data), so we must NOT iretq into it —
                // just keep it running.  The cache is NOT updated here (Rule 4):
                // the timer ISR sets it via set_current_task after the real swap
                // lands.
                next.state = TaskState::RUNNING;
                // Issue #582: typed detach (see the owner-resolved
                // no-op above) instead of raw field writes.
                Scheduler::rq_task(next).detach(next);
            } else {
                // D2 fix (INV-2 / VIOL-5): next_task() already dequeued `next`
                // from the runq.  The old comment claimed "the bad task stays
                // queued and is retried", but it is NOT queued anymore — it was
                // dequeued at scheduler.cpp:395.  Without re-enqueueing here it
                // becomes READY + in_ready_queue_=false + not in any bucket and
                // is stranded forever (the next_task() lazy rebuild only runs
                // when dequeue_highest returns null).  Put it back so it stays
                // eligible and is retried once it has a real iret frame.  Never
                // re-enqueue the idle task (it is the default fallback) or the
                // current physical runner.
                if (!Scheduler::is_idle_task(&next) && &next != current &&
                    // Issue #718: never double-insert on the abandon path.
                    !next.in_ready_queue_ && !next.in_edf_queue_) {
                    Scheduler::set_task_ready(next);
                }
            }
            release_lock();
            return; // do not set scheduler_load_rsp_from -> no switch
        }
    }
    kernel::dispatch_step(kernel::SchedDispatchSteps::FrameGuard); // #347
    __atomic_store_n(&Scheduler::SwSlots::load_rsp_from(), task_stack_ptr(&next),
                     __ATOMIC_RELEASE);
    // Issue #513: the trap-entry kstack slot is NOT published here on
    // rv64/aa64. load_rsp_from/cr3/tls are consumed only at apply time
    // (the epilogue or its validator), but the rv64/aa64 kstack slot is
    // consumed by EVERY U-trap — publishing next's pair at arm time
    // leaves a window (arm published, switch not yet applied) in which
    // the still-running current task traps onto the WRONG stack. The
    // slot is published at actual resumption instead: the apply path
    // republishes for next via on_context_switch -> set_current_task ->
    // republish_entry_kstack.
#if defined(CONFIG_ARCH_X86_64)
    // x86 exception: the x86_64 entry never saves via these slots
    // (hardware IST/TSS), but the isr_stubs apply-time RSP-owner check
    // reads them BEFORE on_context_switch republishes. Publish next's
    // pair at arm time so the check sees the arm's target. No M1 window
    // on x86: a pre-apply U-trap of the still-running current task does
    // not consume the slots for saving.
    // Issue #718 INV-CLR-2: harness-aware bounds (shared with the
    // validator's range check) so a legitimate harness boot-stack target
    // is never wrongly aborted by the asm owner-range check.
    publish_x86_kstack_bounds(next);
#endif
    if (next.get_page_table()) {
        // Issue #352: publish tagged (ID 0 = raw phys, full flush).
        // x86_64 tags PCID, aarch64/riscv64 tag ASID; untagged arches
        // and unsupported CPUs publish raw phys (today's behavior).
        uint64_t cr3_value = arch::context_id_tag(
            next.get_page_table(), publish_context_id_for(next));
        __atomic_store_n(&Scheduler::SwSlots::load_cr3_from(), cr3_value,
                         __ATOMIC_RELEASE);
        // Issue #74/#718: the TLS base is published inside the IRQ-guarded
        // arm block (below) from a value captured under scheduler_lock_.
#if defined(CONFIG_DEBUG_IPC_SCHED)
        {
            auto *c = Scheduler::current_task();
            IPC_SCHED_TRACE("[SW]", "cur=", c ? c->id : 0u, "next=", next.id,
                            "rsp=", (uint64_t)task_stack_ptr(&next), "x=", 0u);
        }
#endif
#if defined(CONFIG_ARCH_X86_64)
        // Issue #25 C1: CPU0-gated (shared TSS; AP runs kernel tasks only).
        // (File-static context: arch::cpu_index() directly.)
        // #730: this publish-time bind is the #722 contract for direct
        // switch_to_task probes; the apply validator restores the running
        // task's RSP0 on every non-commit epilogue exit and
        // scheduler_on_context_switch re-binds the target on commit.
        if (arch::cpu_index() == 0)
            arch::GDT::set_tss_rsp0(next.kernel_stack_top);
#endif
    } else {
        // Issue #352: kernel/harness targets publish the kernel root
        // untagged (ID 0) — still through the tag helper so the value
        // carries the arch root encoding (riscv SATP mode bits).
        __atomic_store_n(&Scheduler::SwSlots::load_cr3_from(),
                         arch::context_id_tag(VMM::get_kernel_pml4(), 0),
                         __ATOMIC_RELEASE);
        // Issue #74/#718: kernel/harness targets never carry TLS - the 0 is
        // published in the IRQ-guarded block from the tls_pub capture.
#if defined(CONFIG_DEBUG_IPC_SCHED)
        {
            auto *c = Scheduler::current_task();
            IPC_SCHED_TRACE("[SW]", "cur=", c ? c->id : 0u, "next=", next.id,
                            "rsp=", (uint64_t)task_stack_ptr(&next), "x=", 0u);
        }
#endif
    }

    // Issue #793: the x86 I/O-permission bitmap is applied at switch COMMIT
    // (scheduler_on_context_switch), never here at arm time — an arm that is
    // deferred/skipped/aborted leaves the current task running, and changing
    // the shared TSS bitmap here would #GP its next port-I/O instruction.

    // Re-enqueue the current task if it must remain schedulable.  A task with
    // state RUNNING is always re-queued (normal preemption).  The boot-stack
    // harness is a special case: its TCB state can be READY while it physically
    // runs on the boot stack (it was never dispatched via a switch_to_task that
    // set RUNNING — snapshot restore leaves it READY).  If it is preempted
    // without re-enqueueing, it is stranded (INV-2: live but not in the runq
    // and not current after the switch) and next_task() falls through to idle,
    // freezing the `all` suite.  enqueue_ready() refuses double-enqueues, so
    // this is safe even if the harness is already queued.

#if CONFIG_CANARY_GUARD
    // v0.4.0 MP-3: verify the current task's kernel-stack canary on every
    // context switch — pure read at kernel_stack[0..8), already under the
    // scheduler lock.  A mismatch means the stack base was overwritten (deep
    // stack growth / corruption): controlled panic, never silent corruption.
    // Runs BEFORE the deferred-switch arm (H2) so the panic cannot be masked.
    if (!canary_verify_kernel_stack(current)) {
        kernel::Logger::fatal(
            "CANARY TRIP (kernel stack): task '%s' id=%u top=0x%lx",
            current->name, current->id,
            current->kernel_stack_top);
        panic("kernel-stack canary violated");
    }
#endif

    if ((current->state == TaskState::RUNNING || cur_is_boot_stack) &&
        sched_context_mark_ready_guarded(*current)) {
        current->state = TaskState::READY;
        Scheduler::enqueue_ready(*current);
    }
    // Issue #250: consume a wake-while-current deferral. The task is
    // leaving the CPU here, so linking it cannot recreate the
    // queued-while-current window — but enqueue_ready would re-defer
    // (current is still current until the epilogue updates it), hence the
    // deschedule-side inner routing. Only runnable, unqueued states
    // consume; anything else just drops the stale flag (a concurrent
    // BLOCKED transition already cleared it via dequeue_ready).
    if (current->ready_deferred_) {
        current->ready_deferred_ = false;
        if (!current->in_ready_queue_ && !current->in_edf_queue_ &&
            (current->state == TaskState::READY ||
             current->state == TaskState::RUNNING) &&
            sched_context_mark_ready_guarded(*current)) {
            if (current->state == TaskState::RUNNING)
                current->state = TaskState::READY;
            Scheduler::enqueue_ready_inner(*current);
        }
    }
    next.state = TaskState::RUNNING;
    // Issue #172: snapshot dispatch placement for cpuinfo/top.  Single
    // writer (this CPU dispatching next), release-store; shell readers
    // use acquire loads.  Placed at the single real-dispatch commit
    // point (self-switch no-ops above return early and keep old value).
    __atomic_store_n(&next.running_on_cpu, Scheduler::sched_cpu(),
                     __ATOMIC_RELEASE);
    kernel::dispatch_step(kernel::SchedDispatchSteps::Publish); // issue #347
    // #647 Phase-2: dispatch witness. Recorded after the
    // preempted-current bookkeeping and before the asm transfer arm
    // below; the INV-P6 filter inside keeps the per-tick cost to one
    // atomic load for non-traced targets.
    park_trace_record(ParkTraceKind::Dispatch, next, current->id, 0);

    // Issue #718: capture the TLS publication value while scheduler_lock_
    // is still held; the IRQ-guarded publish block below stores this
    // captured value instead of reading the TCB after release_lock().
    const uint64_t tls_pub = next.is_user_ ? next.tls_base_ : 0;

    {
        arch::IrqGuard ig{};
        // Issue #369 T4b: release stays INSIDE the IRQ-off window on
        // purpose. Releasing before the guard would open an
        // unlocked+unpublished+IRQ-on window where a timer ISR runs a
        // full nested tick (lock is free, so its try_lock succeeds) and
        // publishes its own arm — which this publish then overwrites
        // (stranded nested target + stale ArmSwitch record; the T3a
        // rejected-hoist finding). Generation ordering would keep it
        // correct, but the narrower window avoids the interleaving
        // entirely. Do not hoist without a re-audit.
        release_lock();
        // Issue #718 INV-CLR-1: TLS is stored FIRST inside the IRQ-masked
        // publish block (own-CPU traps masked), before next_task_id, the
        // generation bump and save_rsp_to - so no same-CPU trap observes
        // new-arm TLS with save_rsp_to==0.
        __atomic_store_n(&Scheduler::SwSlots::load_tls_from(), tls_pub,
                         __ATOMIC_RELEASE);
        // H2 ring: an ARM published while a previous arm is still pending
        // (save_rsp_to != 0) strands the previous arm's dequeued target; an
        // IDLE arm aimed at the harness strands the harness itself.
        H2_REC(H2_EV_ARM, next.id,
               __atomic_load_n(&Scheduler::SwSlots::load_rsp_from(), __ATOMIC_RELAXED),
               reinterpret_cast<uint64_t>(save_target));
        if (&next == Scheduler::own_idle() &&
            current == Scheduler::get_harness_task()) {
            H2_REC(H2_EV_IDLE_ARM, current->id, 0, 0);
        }
        __atomic_store_n(&Scheduler::SwSlots::next_task_id(), next.id, __ATOMIC_RELEASE);
#if defined(CONFIG_DEBUG_IPC_SCHED)
        // H2 arm-time liveness audit (cold): dump when a deferred-switch arm
        // is published to a target that is NOT a live id_table member — i.e.
        // the arm is stale at publish time (task already removed).
        {
            auto *tgt = Scheduler::find_task(next.id);
            if (!tgt || tgt != &next) {
                kernel::Logger::raw_write("[H2-ARMDEAD] cur=");
                kernel::Logger::print_dec(current->id);
                kernel::Logger::raw_write(" next=");
                kernel::Logger::print_dec(next.id);
                kernel::Logger::raw_write(" tgt=");
                kernel::Logger::print_hex(reinterpret_cast<uint64_t>(tgt));
                kernel::Logger::raw_write(" st=");
                kernel::Logger::print_dec(
                    static_cast<uint64_t>(next.state));
                kernel::Logger::raw_write(" tick=");
                kernel::Logger::print_dec(arch::Timer::ticks());
                kernel::Logger::raw_write("\n");
            }
        }
#endif
        // Generation-lock: commit the deferred-switch pair.  The generation is
        // bumped only after load_rsp_from / load_cr3_from / load_tls_from /
        // next_task_id are visible (all written before this IRQ-guarded
        // block), and the arm (save_rsp_to) is published after the bump - so
        // any ISR that observes the arm also observes the complete pair and
        // the current generation.  isr_stubs.asm re-verifies this generation
        // before applying, so it never applies a half-written / superseded
        // pair.  Issue #718: the bump is a RELEASE RMW (fetch_add), uniform
        // with every clear path, so no read-modify-write can lose a bump.
        __atomic_fetch_add(&Scheduler::SwSlots::generation(), 1ULL,
                           __ATOMIC_RELEASE);
        // Issue #718 INV-APPLY-2: new arm epoch (never-rewound); any
        // in-flight stale episode key cannot match a later epoch.
        kernel::gs::apply_gate_arm_epoch_bump_cpu(
            Scheduler::SwSlots::this_cpu());
        // #718 INV-SAVE-OWNER-1: window first, then the arm (release).
        __atomic_store_n(&Scheduler::SwSlots::save_stack_base(), save_base,
                         __ATOMIC_RELAXED);
        __atomic_store_n(&Scheduler::SwSlots::save_stack_top(), save_top,
                         __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        __atomic_store_n(&Scheduler::SwSlots::save_rsp_to(), save_target,
                         __ATOMIC_RELEASE);
        kernel::dispatch_step(kernel::SchedDispatchSteps::ArmSwitch); // #347

        // Issue #369 T4b: CR0.TS set stays INSIDE the IRQ-off window on
        // purpose. It arms the lazy-FPU #NM trap for the incoming task.
        // After the guard closes, IRQs are live again: a timer ISR firing
        // before a hoisted TS-set would run with TS in the previous
        // task's state (possibly clear), and any FPU use there — or by
        // the next task before the deferred set — would silently use the
        // wrong registers instead of trapping (no proof exists that no
        // ISR path touches FPU). Do not hoist without a full ISR-FPU
        // audit plus GDB-captured ordering evidence.
        uint64_t cr0 = arch::read_cr0();
        cr0 |= (1ULL << 3);
        arch::write_cr0(cr0);
    }
}

/// @brief Discard-frame variant of switch_away_from_terminating (issue #513
///        2.9). Same arm, except the epilogue's save lands in the per-hart
///        discard word. Caller must hold no scheduler lock (same contract
///        as the plain variant); issue #722 INV-TERM-REL-1 masks IRQs
///        internally across lock release + arm publish and preserves the
///        caller's IRQ state, with deferred hooks after publish.
void Scheduler::switch_away_from_terminating_discard(
    TaskControlBlock &exiting) noexcept {
    switch_away_from_terminating_impl(exiting, true);
}

void Scheduler::switch_away_from_terminating(TaskControlBlock &exiting) noexcept {
    switch_away_from_terminating_impl(exiting, false);
}

/// @brief Shared body of the plain and discard variants (issue #722
///        INV-H2-DISCARD-1). The save-target selection is owned by this
///        invocation - there is no hart-global pending flag that an early
///        return could leave armed for a later termination. Lock release
///        and arm publication run inside one IRQ-off region (INV-TERM-REL-1);
///        deferred park/console hooks run only after publish and caller-IF
///        restore.
/// @param exiting      Terminating task.
/// @param discard_save True: the epilogue's save lands in the per-hart
///                     discard word instead of @p exiting 's context.
void Scheduler::switch_away_from_terminating_impl(TaskControlBlock &exiting,
                                                  bool discard_save) noexcept {

    ENSURE(scheduler_lock_depth_own() == 0); // issue #369 T2b: no reentrant take (non-recursive)
    TaskControlBlock *next;
    // Issue #718: TLS publication value captured under scheduler_lock_ and
    // stored first inside the IRQ-guarded publish block below.
    uint64_t tls_pub = 0;

    // Scope for scheduler_lock_: the lock is released inside this scope
    // under the IRQ guard, immediately before the arm publication.
    {
        SchedulerLockGuard guard(scheduler_lock_);

        // A deferred switch is already published.  Do NOT publish a second.
        // Issue #221: force-apply the standing arm — the terminating
        // task's trap epilogue must not gate-skip it (double-fault park).
        if (__atomic_load_n(&Scheduler::SwSlots::save_rsp_to(), __ATOMIC_ACQUIRE) != 0) {
            __atomic_store_n(&Scheduler::SwSlots::force_apply(), (uint64_t)1,
                             __ATOMIC_RELEASE);
            return;
        }

        next = next_task();
        if (!next || next == &exiting)
            // Issue #25 C1: fall back to the OWN CPU's idle (idle_task_ is
            // the BSP idle — parking an AP on it runs two CPUs on one
            // stack).
            next = own_idle();
        if (!next || next->magic != TaskControlBlock::TCB_MAGIC)
            return;

        // Validate `next`'s iret frame.
        {
            uint64_t nsp = task_stack_ptr(next);
            uint64_t nbase = reinterpret_cast<uint64_t>(next->kernel_stack);
            // Harness boot-stack context.rsp is valid (see switch_to_task).
            bool harness_boot_ctx =
                (next == Scheduler::get_harness_task() && nsp != 0 &&
                 nsp >= reinterpret_cast<uint64_t>(_stack_start) &&
                 nsp < reinterpret_cast<uint64_t>(_stack_end));
            bool bad =
                (!nsp ||
                 (!harness_boot_ctx &&
                  (nsp < nbase || nsp >= next->kernel_stack_top)) ||
                 (next->get_page_table() != 0 &&
                  (next->get_page_table() & 0xFFF) != 0));
            if (!bad) {
                // Unused on riscv64 (no validation branch below).
                [[maybe_unused]] const uint64_t *f =
                    reinterpret_cast<const uint64_t *>(nsp);
#if defined(CONFIG_ARCH_X86_64)
                uint64_t rip_a = f[IRET_RIP_IDX], cs_a = f[IRET_CS_IDX],
                         rsp_a = f[IRET_RSP_IDX], ss_a = f[IRET_SS_IDX];
                uint64_t rip_b = f[IRET_SS_IDX], cs_b = f[IRET_RSP_IDX],
                         rsp_b = f[IRET_CS_IDX], ss_b = f[IRET_RIP_IDX];
                uint64_t f_rflags = f[IRET_RFLAGS_IDX];
                if (!validate_iret_frame(*next, nbase, f_rflags, rip_a, cs_a,
                                         rsp_a, ss_a) &&
                    !validate_iret_frame(*next, nbase, f_rflags, rip_b, cs_b,
                                         rsp_b, ss_b))
                    bad = true;
#elif defined(CONFIG_ARCH_AARCH64)
                // AArch64 saved/initial context is the vectors.S save area:
                // x0-x30 (+0..240), sp_el0 (+248), elr_el1 (+256), spsr_el1
                // (+264).  Validate the exception-return state (mirrors the
                // switch_to_task dispatch guard): ELR must be non-zero and
                // SPSR must encode a sane AArch64 return mode (EL0t = 0b0000
                // or EL1h = 0b0101) — a garbage frame (zeroed fresh stack)
                // must never be dispatched.
                uint64_t elr = f[256 / 8];
                uint64_t spsr = f[264 / 8];
                uint64_t mode = spsr & 0xFULL;
                if (elr == 0 || (mode != 0x0 && mode != 0x5))
                    bad = true;
#endif
            }
            if (bad)
                next = idle_task_;
        }
        if (!next || next->magic != TaskControlBlock::TCB_MAGIC)
            return;

        // Publish the deferred switch globals (load side only under lock).
        // Issue #513: load_kstack_base/top are deliberately NOT published
        // here on rv64/aa64 (see switch_to_task above) — the trap-entry
        // slot always names the last actually-running task until the
        // apply path republishes for next. x86 excepted (apply-time
        // RSP-owner check reads the slots before the republish).
        __atomic_store_n(&Scheduler::SwSlots::load_rsp_from(), task_stack_ptr(next),
                         __ATOMIC_RELEASE);
#if defined(CONFIG_ARCH_X86_64)
        publish_x86_kstack_bounds(*next);
#endif
        if (next->get_page_table()) {
            // Issue #352: tagged publish (same contract as above).
            uint64_t cr3_value = arch::context_id_tag(
                next->get_page_table(), publish_context_id_for(*next));
            __atomic_store_n(&Scheduler::SwSlots::load_cr3_from(), cr3_value,
                             __ATOMIC_RELEASE);
        } else {
            // Issue #352: kernel/harness targets publish the kernel root
            // untagged (ID 0) — but still through the tag helper so the
            // value carries the arch root encoding (riscv SATP mode bits).
            __atomic_store_n(&Scheduler::SwSlots::load_cr3_from(),
                             arch::context_id_tag(VMM::get_kernel_pml4(), 0),
                             __ATOMIC_RELEASE);
        }
        // Issue #718: capture the TLS publication value under the lock
        // (published first inside the IRQ-guarded block below).
        tls_pub = next->is_user_ ? next->tls_base_ : 0;

        if (exiting.state == TaskState::RUNNING &&
            sched_context_mark_ready_guarded(exiting)) {
            exiting.state = TaskState::READY;
            Scheduler::enqueue_ready(exiting);
        }
        next->state = TaskState::RUNNING;

        // Issue #25 C1: CPU0-gated (shared TSS; see above).  #730: the
        // validator restores the running task's RSP0 when this arm is
        // deferred/skipped, and scheduler_on_context_switch re-binds the
        // target on commit.
        if (next->get_page_table() && sched_cpu() == 0)
            arch::GDT::set_tss_rsp0(next->kernel_stack_top);

        // Issue #793: IOPB is applied at commit
        // (scheduler_on_context_switch), not on this arm path.

        // Issue #722 Slice C: keep IRQs masked across the scheduler-lock
        // release and the arm publication.  The IrqGuard is declared AFTER
        // the guard, so on scope exit it is destroyed FIRST (restoring the
        // caller's IF), then the guard destructor runs the deferred
        // park/console hooks.  Without this, a timer ISR could enter the
        // release->publish window, run a nested tick and publish its own arm,
        // which this publish would then overwrite.
        // #718 INV-SAVE-OWNER-1: the RSP saved at apply is the live one.
        const uint64_t live_rsp = sched_switch::current_sp();
        arch::IrqGuard ig{};
        guard.unlock_defer_hooks();
        // IRQ-guarded publish step (lock released).
        // Issue #718 INV-CLR-1: TLS first inside the masked block.
        __atomic_store_n(&Scheduler::SwSlots::load_tls_from(), tls_pub,
                         __ATOMIC_RELEASE);
        __atomic_store_n(&Scheduler::SwSlots::next_task_id(), next->id, __ATOMIC_RELEASE);
        // Generation-lock: bump the generation after the load side is published
        // (written above under the lock) and before arming save_rsp_to.  The
        // ISR epilogue verifies the generation before applying the pair.
        // Issue #718: RELEASE RMW, uniform with every clear path.
        __atomic_fetch_add(&Scheduler::SwSlots::generation(), 1ULL,
                           __ATOMIC_RELEASE);
        // Issue #718 INV-APPLY-2: new arm epoch (never-rewound).
        kernel::gs::apply_gate_arm_epoch_bump_cpu(
            Scheduler::SwSlots::this_cpu());
        // Issue #513 2.9: a foreign-frame termination saves into the
        // discard area instead of the exiting task's context — the live
        // RSP belongs to a victim stack and must never be published as
        // the dead task's resume point (INV-CTX-RSP).
        const uint64_t cpu = Scheduler::sched_cpu();
        uint64_t *save_target = &task_stack_ptr(&exiting);
        // Issue #722 INV-H2-DISCARD-1: invocation-owned save target.  An
        // earlier discard call that returned early (in-flight arm, invalid
        // next) cannot leave a mode behind for this termination.
        if (discard_save && cpu < static_cast<uint64_t>(CONFIG_MAX_CPUS)) {
            save_target = sched_switch::discard_save_target(cpu);
        }
        // #718 INV-SAVE-OWNER-1: window first, then the arm (release).
        {
            uint64_t save_base = 0;
            uint64_t save_top = 0;
            save_window_of(exiting, live_rsp, save_base, save_top);
            __atomic_store_n(&Scheduler::SwSlots::save_stack_base(),
                             save_base, __ATOMIC_RELAXED);
            __atomic_store_n(&Scheduler::SwSlots::save_stack_top(),
                             save_top, __ATOMIC_RELAXED);
            __atomic_thread_fence(__ATOMIC_RELEASE);
        }
        __atomic_store_n(&Scheduler::SwSlots::save_rsp_to(), save_target,
                         __ATOMIC_RELEASE);
        // Issue #582 B.3 / INV-APPLY-3: arm-time detection (detection ONLY).
        // Publishing a terminate-driven arm while a scheduler_lock_ take is
        // outstanding means the B window is open on this path.  Count it
        // with a one-shot line — no recovery (SpinLock::holder_ carries no
        // TCB identity), no fatal here; the apply-side deadline escalation
        // (INV-APPLY-2) owns the bound.
        if (scheduler_lock_depth_own() != 0) {
            gs::note_apply_term_hold();
            if (!gs::apply_term_hold_announced_swap()) {
                kernel::Logger::raw_write("[S582-TERM-HOLD] id=");
                kernel::Logger::print_dec(next->id);
                kernel::Logger::raw_write(" st=");
                kernel::Logger::print_dec(
                    static_cast<uint64_t>(exiting.state));
                kernel::Logger::raw_write(" depth=");
                kernel::Logger::print_dec(scheduler_lock_depth_own());
                kernel::Logger::raw_write(" tick=");
                kernel::Logger::print_dec(arch::Timer::ticks());
                kernel::Logger::raw_write(" ra=0x");
                kernel::Logger::print_hex(reinterpret_cast<uint64_t>(
                    __builtin_return_address(0)));
                kernel::Logger::raw_write("\n");
            }
        }
        // Issue #221: terminate-driven arms force-apply (see SwSlots doc).
        __atomic_store_n(&Scheduler::SwSlots::force_apply(), (uint64_t)1,
                         __ATOMIC_RELEASE);
#if defined(CONFIG_ARCH_X86_64)
        uint64_t cr0 = arch::read_cr0();
        cr0 |= (1ULL << 3);
        arch::write_cr0(cr0);
#endif
    }
}

/// @brief Attempt a direct (synchronous-path) switch to the highest-priority
///        ready task (M3, F3: Call/REPLY_RECV fast path).  The ONLY direct-arm
///        entry point: arms via the single publisher switch_to_task(), never
///        publishes slots itself (H2 single-writer rule).
///        Fail-closed: any unsatisfied precondition returns false and the
///        caller keeps the classic deferred (tick-applied) path.
///        Preconditions (all must hold):
///        - no arm already in flight (save_rsp_to == 0);
///        - no hardware-ISR context: !direct_switch_isr_context_denied(
///          entry_if) - task context, an owner-verified own syscall-trap
///          level (arch::in_syscall_trap_level()) or the IF==1 proof are
///          admitted (shared #583 predicate, INV-DS-10), and no live
///          caller IrqGuard;
///        - the caller holds no tracked spinlock, no scheduler_lock_
///          (INV-C1/INV-4b: the caller is BLOCKED+dequeued here);
///        - a READY (or RUNNING) non-current candidate exists.
///        The arch-specific apply trigger (self-IPI/SGI/SSIP) is the
///        caller's job after a true return; the trap epilogue applies the
///        arm at its own depth - depth 1 at the syscall tail, or depth 2 at
///        a nested timer/self-trigger epilogue (INV-DS-11, INV-MK-5: never
///        applied inline here).  Note aarch64: its isr_nesting counter is
///        identically 0 (INV-NEST-2), so own-frame admission is vacuous
///        there by construction; this predicate aligns x86_64/riscv64 to it.
///        Issue #582 INV-APPLY-1: the arm below is published while this
///        function's own SchedulerLockGuard is alive (the guard must stay
///        taken across switch_to_task's IRQ-off publish — releasing first
///        would open the T4b nested-tick overwrite window).  That window is
///        legal and counted (note_arm_under_lock); the danger is only an
///        ISR applying the arm while the holder is still suspended, which
///        the epilogue gate refuses (defer, never apply).  The guard is
///        released on return, before the caller's sti()/sched_apply_trigger()
///        (INV-DS-12).  Rationale for
///        mark-after-take / clear-before-release: an observer must never
///        see a taken-but-unmarked slot (a same-CPU re-take then trips the
///        entry ENSUREs deterministically instead of deadlocking).
/// @brief Post-decision oracle tick (issue #556, INV-DS-4/INV-DS-5).
/// In DEBUG, atomically bumps the named DirectSwitchOracles counter;
/// in release compiles to a no-op WITHOUT referencing the (absent)
/// storage, so no call site needs its own guard.
#if defined(CONFIG_DEBUG)
#define DS_NOTE(field)                                                         \
    __atomic_fetch_add(&Scheduler::ds_##field##_, 1, __ATOMIC_RELAXED)
#else
#define DS_NOTE(field) ((void)0)
#endif

bool Scheduler::direct_switch_isr_context_denied(bool entry_if) noexcept {
    // Single source of truth for IsrContext (#583): shared with
    // sync::deny_reason() and resched_park_gate_base(). Do not fork a
    // local conjunct here (#645 INV-DS-10/INV-DS-12).
    return arch::isr_context_park_denied(entry_if);
}

bool Scheduler::try_direct_switch(TaskControlBlock &cur) noexcept {
#if defined(CONFIG_DEBUG)
    // Issue #556 (INV-DS-4): entry tick; post-decision by construction.
    __atomic_fetch_add(&ds_attempted_, 1, __ATOMIC_RELAXED);
#endif
    if (__atomic_load_n(&SwSlots::save_rsp_to(), __ATOMIC_ACQUIRE) != 0) {
        DS_NOTE(refused_in_flight);
        return false; // Arm in flight: never publish a second one (H2).
    }
    // #645: hardware-ISR admission is the shared #583 predicate, sampled
    // once here and never re-read inside.  An own syscall-trap level is
    // admitted (INV-DS-10): its arm is applied epilogue-only at the trap's
    // own depth (INV-DS-11).
    const bool entry_if = arch::interrupts_enabled();
    if (direct_switch_isr_context_denied(entry_if)) {
        DS_NOTE(refused_isr);
        return false; // Hardware ISR (or stale nesting): the tick owns dispatch.
    }
    if (arch::irq_guard_depth_own() != 0) {
        // Issue #556 (INV-DS-2/INV-DS-3): in-harness waiver for the
        // single depth conjunct. The publish stays IRQ-off under the
        // guard below; the waiver replaces the #578 IF-based staleness
        // proof with the owner-token proof (foreign/stale scope, never
        // own). All other conjuncts stay hard and evaluate unchanged.
#if defined(CONFIG_DEBUG)
        if (kernel::test::direct_switch_ctx_waivable(cur)) {
            __atomic_fetch_add(&ds_waived_depth_guard_, 1,
                               __ATOMIC_RELAXED);
        } else {
            __atomic_fetch_add(&ds_refused_irq_guard_, 1, __ATOMIC_RELAXED);
            return false; // Caller guard live: arming would widen window.
        }
#else
        return false; // Caller guard live: arming would widen its window.
#endif
    }
    if (scheduler_lock_depth_own() != 0) {
        DS_NOTE(refused_sched_lock);
        return false; // Scheduler lock held: never arm under it.
    }
    if (!sync::spinlock_contract_check_clean("direct switch")) {
        DS_NOTE(refused_lock_contract);
        return false; // INV-C1: a lock holder must never direct-switch.
    }
    SchedulerLockGuard guard(scheduler_lock_);
    TaskControlBlock *next = next_task();
    if (next == nullptr || next == &cur) {
        DS_NOTE(refused_no_candidate);
        return false; // Nothing (new) to switch to: keep the tick path.
    }
    if (next->state != TaskState::READY && next->state != TaskState::RUNNING) {
        DS_NOTE(refused_not_dispatchable);
        return false; // Not dispatchable (BLOCKED/TERMINATED/...).
    }
    switch_to_task(&cur, *next, nullptr);
#if defined(CONFIG_DEBUG)
    __atomic_fetch_add(&ds_armed_, 1, __ATOMIC_RELAXED);
    // Issue #556 (F4, audit S3): this tripwire is PARK-window-scoped by
    // design (#578 OQ3 mirror) — it counts only while a park window is open
    // on this CPU, so it is inert in a direct-seam-only flow (the bench arms
    // DirectSeamScope without ParkSeamScope). The direct-seam equivalent
    // needs no counter: direct_switch_ctx_waivable() requires
    // tcb.park_test_member (park_seam.hpp), so an unmarked caller can never
    // take the waiver — "waived by an unmarked task" is structurally
    // impossible, not merely unobserved. The bench bar
    // unmarked_total_delta == 0 therefore reads: no arm was taken while a
    // park window was open by an unmarked task, and (by the predicate) no
    // waiver was carried by one.
    if (!cur.park_test_member && kernel::test::park_ctx_window_open())
        __atomic_fetch_add(&ds_unexpected_unmarked_, 1, __ATOMIC_RELAXED);
#endif
    // Issue #582 B.3: the arm above was published under this function's
    // guard (depth != 0 here by construction) — count the legal window.
    if (scheduler_lock_depth_own() != 0)
        Scheduler::note_arm_under_lock();
    return __atomic_load_n(&SwSlots::save_rsp_to(), __ATOMIC_ACQUIRE) != 0;
}

/// @brief Lock-free snapshot of all eleven direct-switch oracles
/// (issue #556, test/diagnostic only). Release returns a zero family.
Scheduler::DirectSwitchOracles
Scheduler::read_direct_switch_oracles() noexcept {
#if defined(CONFIG_DEBUG)
    DirectSwitchOracles out{};
    out.attempted = __atomic_load_n(&ds_attempted_, __ATOMIC_RELAXED);
    out.armed = __atomic_load_n(&ds_armed_, __ATOMIC_RELAXED);
    out.refused_in_flight =
        __atomic_load_n(&ds_refused_in_flight_, __ATOMIC_RELAXED);
    out.refused_isr = __atomic_load_n(&ds_refused_isr_, __ATOMIC_RELAXED);
    out.refused_irq_guard =
        __atomic_load_n(&ds_refused_irq_guard_, __ATOMIC_RELAXED);
    out.waived_depth_guard =
        __atomic_load_n(&ds_waived_depth_guard_, __ATOMIC_RELAXED);
    out.refused_sched_lock =
        __atomic_load_n(&ds_refused_sched_lock_, __ATOMIC_RELAXED);
    out.refused_lock_contract =
        __atomic_load_n(&ds_refused_lock_contract_, __ATOMIC_RELAXED);
    out.refused_no_candidate =
        __atomic_load_n(&ds_refused_no_candidate_, __ATOMIC_RELAXED);
    out.refused_not_dispatchable =
        __atomic_load_n(&ds_refused_not_dispatchable_, __ATOMIC_RELAXED);
    out.unexpected_unmarked =
        __atomic_load_n(&ds_unexpected_unmarked_, __ATOMIC_RELAXED);
    return out;
#else
    return DirectSwitchOracles{};
#endif
}

/// @brief Test-only reset of all eleven oracles (issue #556, single
/// rewind; INV-DS-8). Release: no-op.
void Scheduler::reset_direct_switch_oracles_for_test() noexcept {
#if defined(CONFIG_DEBUG)
    __atomic_store_n(&ds_attempted_, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&ds_armed_, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&ds_refused_in_flight_, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&ds_refused_isr_, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&ds_refused_irq_guard_, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&ds_waived_depth_guard_, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&ds_refused_sched_lock_, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&ds_refused_lock_contract_, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&ds_refused_no_candidate_, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&ds_refused_not_dispatchable_, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&ds_unexpected_unmarked_, 0ULL, __ATOMIC_RELAXED);
#endif
}

}  // namespace kernel
