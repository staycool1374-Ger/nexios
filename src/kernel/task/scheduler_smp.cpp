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

/// @file scheduler_smp.cpp
/// @brief Cross-CPU machinery for Scheduler (issue #323): deferred-switch arm
///        cancellation, AP quiesce, the wake mailbox + SCHED-IPI drain, and
///        the AP dispatch tick.  Pure move out of scheduler.cpp.

#include <kernel/task/scheduler.hpp>
#include <kernel/task/sched_context.hpp>
#include <kernel/task/scheduler_integrity.hpp>   // issue #369 T1c validate_task_ptr
#include <kernel/task/scheduler_switch_internal.hpp> // current_sp (#706)
#include <kernel/kernel.hpp>
#include <kernel/arch/hal/irq_guard.hpp>
#include <kernel/arch/hal/ipi.hpp>              // send_resched_ipi (#706)
#include <kernel/arch/hal/tpr_guard.hpp>
#include <kernel/sync/spinlock_guard.hpp>
#include <kernel/arch/apic.hpp>
#if defined(CONFIG_ARCH_X86_64)
#include <kernel/arch/x86_64/hal/percpu.hpp>
#endif
#include <assert.hpp>

namespace kernel {
using sched_verify::validate_task_ptr;

/// @brief #706 lost-dispatch latch (INV-1a), one byte per CPU.
///        Set by the BSP inside cancel_pending_switch_cpu() when a NON-EMPTY
///        deferred-switch arm is cancelled on an AP; cleared only by that AP
///        on its next tick.  Deliberately TU-static: it is not a TCB field,
///        not part of SchedPerCpuPod and not in the snapshot buffer, so
///        capture/restore can never rewind it or resurrect a stale loss.
///        Per-boot lifetime; carries no arm payload (never re-arms a target).
static constinit uint8_t sched_ap_arm_lost_[CONFIG_MAX_CPUS] = {};

void Scheduler::cancel_pending_switch_cpu(uint64_t cpu) noexcept {
    cpu %= CONFIG_MAX_CPUS;
    // #706: a due arm cancelled on an AP is a LOST dispatch - the AP keeps
    // executing the blocked/terminated task's context with its published
    // current unchanged.  Latch it BEFORE the slots are cleared (an AP that
    // races and observes the pre-cancel arm is covered; the generation bump
    // below still makes that apply fail its re-check).  Setters are the
    // cancelling contexts (the BSP quiesce path AND invalidate_pending_switch_to
    // on task removal, which may run on either CPU); only the owning AP clears.
    if (cpu != 0) {
        const bool armed =
            __atomic_load_n(&scheduler_save_rsp_to[cpu], __ATOMIC_ACQUIRE) !=
                nullptr ||
            __atomic_load_n(&scheduler_next_task_id[cpu],
                            __ATOMIC_RELAXED) != UINT64_MAX;
        if (armed) {
            __atomic_store_n(&sched_ap_arm_lost_[cpu], 1, __ATOMIC_RELEASE);
        }
    }
    // Issue #718 INV-CLR-1: single runtime clear path.  Save-first
    // fail-closed order, generation bump last, own-CPU IRQ masking inside
    // the helper (cross-CPU targets keep the quiesce/parked contract: a
    // target epilogue that captured the pre-cancel generation skips, and
    // an already-applying one may still apply onto a live target because
    // nothing is freed before scheduler_lock_ is held).
    sched_switch::clear_pending_switch_atoms(cpu);
}

/// @brief Issue #737: true when a remote CPU's published current is a
///        blocked/waiter task (non-idle) that has no runnable work left.
///        Used by quiesce_enter's pre-freeze drain: such a current called
///        reschedule() (need_resched only, no arm yet), so with quiesce set
///        ap_tick() parks instead of switching it away.
static bool quiesce_remote_nonrun_current(uint64_t cpu) noexcept {
    auto *cur = Scheduler::current_on_cpu(cpu);
    if (cur == nullptr || !TaskControlBlock::is_kernel_pointer(cur))
        return false;
    if (cur->magic != TaskControlBlock::TCB_MAGIC)
        return false;
    if (Scheduler::is_idle_task(cur))
        return false;
    return cur->state == TaskState::BLOCKED ||
           cur->state == TaskState::WAITING;
}

/// @brief Issue #737: classify a remote CPU's published current for the
///        quiesce drain decision.  True when the remote CPU must be allowed
///        to finish its pending switch-away before quiesce cancels its arm:
///        either the current is dead/removed (self-terminated corpse) or the
///        current is a blocked/waiter task with an arm already pending (the
///        arm IS its switch-away; cancelling it would strand a non-RUNNING
///        current under freeze/foreign-task quarantine).
static bool quiesce_remote_wait_needed(uint64_t cpu) noexcept {
    auto *cur = Scheduler::current_on_cpu(cpu);
    if (cur == nullptr || !TaskControlBlock::is_kernel_pointer(cur))
        return false;
    if (cur->magic != TaskControlBlock::TCB_MAGIC)
        return false;
    if (Scheduler::is_idle_task(cur))
        return false;
    const bool dead = cur->state == TaskState::TERMINATED ||
                      cur->state == TaskState::REAPED ||
                      Scheduler::find_task(cur->id) != cur;
    if (dead)
        return true;
    const bool nonrun = cur->state == TaskState::BLOCKED ||
                        cur->state == TaskState::WAITING;
    if (!nonrun)
        return false;
    const bool armed =
        __atomic_load_n(&scheduler_save_rsp_to[cpu], __ATOMIC_ACQUIRE) !=
            nullptr ||
        __atomic_load_n(&scheduler_next_task_id[cpu], __ATOMIC_ACQUIRE) !=
            UINT64_MAX;
    return armed;
}

void Scheduler::quiesce_enter() noexcept {
    // Issue #197: windows nest (an outer test/harness window brackets paths
    // like set_affinity_err that quiesce internally), so count the depth
    // and clear the flag only at the outermost exit — a bool would unpark
    // the AP mid-window.
    const uint64_t quiesce_depth =
        __atomic_fetch_add(&sched_quiesce_depth_, 1, __ATOMIC_RELAXED) + 1;
    __atomic_store_n(&sched_quiesced_, true, __ATOMIC_RELEASE);
    const uint64_t own_cpu = sched_cpu() % CONFIG_MAX_CPUS;
    // Issue #737: drain remote currents parked in a non-runnable state.
    // A task that blocks in a wait sets BLOCKED and calls reschedule()
    // (need_resched hint only, no arm published yet).  If a top-level
    // boundary arrives before the AP tick switches it away, quiesce would
    // park ap_tick() and freeze_remote_currents would classify the foreign
    // current as a quarantined task that can never leave the RUNNING class
    // (next boundary panics).  Temporarily release quiesce and kick the
    // owning AP(s) so ap_tick() dispatches away; bounded wait, then
    // re-assert quiesce and fall through to the arm-resolution pass.
    // Nested entries (a harness SmpQuiesceGuard already parked AP dispatch)
    // must NOT release the outer window: #706 relies on the AP staying on
    // the blocked current across the nested snapshot so admission preserves
    // the live BLOCKED label.
    for (uint64_t attempt = 0; quiesce_depth == 1 && attempt < 8; ++attempt) {
        bool any_nonrun = false;
        for (uint64_t c = 0; c < CONFIG_MAX_CPUS; ++c) {
            if (c != own_cpu && quiesce_remote_nonrun_current(c)) {
                any_nonrun = true;
                break;
            }
        }
        if (!any_nonrun)
            break;
        __atomic_store_n(&sched_quiesced_, false, __ATOMIC_RELEASE);
        for (uint64_t c = 0; c < CONFIG_MAX_CPUS; ++c) {
            if (c != own_cpu && quiesce_remote_nonrun_current(c))
                (void)arch::send_resched_ipi(c);
        }
        bool resolved = false;
        for (uint64_t spin = 0; spin < 500000; ++spin) {
            bool still_nonrun = false;
            for (uint64_t c = 0; c < CONFIG_MAX_CPUS; ++c) {
                if (c != own_cpu && quiesce_remote_nonrun_current(c)) {
                    still_nonrun = true;
                    break;
                }
            }
            if (!still_nonrun) {
                resolved = true;
                break;
            }
            if ((spin & 0x1FFFU) == 0) {
                for (uint64_t c = 0; c < CONFIG_MAX_CPUS; ++c) {
                    if (c != own_cpu && quiesce_remote_nonrun_current(c))
                        (void)arch::send_resched_ipi(c);
                }
            }
            arch::pause();
        }
        __atomic_store_n(&sched_quiesced_, true, __ATOMIC_RELEASE);
        if (resolved)
            break;
    }
    // Issue #730: capture this CPU's in-flight arm before cancelling.  The
    // cancel clears the arm atoms only; without the symmetry restore below
    // the preempted current stays READY+queued and the armed target stays
    // RUNNING+unlinked (timer-tick defer + balancer_tick quiesce left
    // init/reaper an orphaned RUNNING task and wedged early boot).
    const uint64_t armed_own =
        __atomic_load_n(&scheduler_next_task_id[own_cpu], __ATOMIC_ACQUIRE);
    for (uint64_t c = 0; c < CONFIG_MAX_CPUS; ++c) {
        if (c != own_cpu && quiesce_remote_wait_needed(c)) {
            // Issue #737: a remote current that is dead/removed (or a
            // blocked/waiter task with a switch-away arm pending) must be
            // allowed to finish leaving before quiesce cancels any arm.
            // Bounded wait; reschedule IPIs return through the AP ISR
            // epilogue, which applies the pending arm even while dispatch
            // is quiesced.
            for (uint64_t spin = 0; spin < 500000; ++spin) {
                if (!quiesce_remote_wait_needed(c))
                    break;
                if ((spin & 0x1FFFU) == 0)
                    (void)arch::send_resched_ipi(c);
                arch::pause();
            }
        }
        cancel_pending_switch_cpu(c);
    }
    if (armed_own != UINT64_MAX) {
        restore_preempted_current(Scheduler::current_task(), armed_own);
        // Issue #730: arm publication pre-bound TSS.RSP0 to the target;
        // after a no-commit cancel rebind the shared BSP TSS to the
        // still-running current task (CPU0-gated, no-op off x86).
        kernel::gs::scheduler_abort_switch_fixup();
    }
    // Issue #26: a quiesced world must not resume masked — re-assert the
    // calling CPU's class to ACCEPT_ALL (own-CPU only, INV-TPR1).
    // Arch-neutral call: x86 restores shadow + HW; other arches no-op.
    arch::tpr_reassert_accept_all();
}

void Scheduler::quiesce_exit() noexcept {
    uint64_t depth =
        __atomic_load_n(&sched_quiesce_depth_, __ATOMIC_RELAXED);
    ENSURE(depth > 0 && "quiesce_exit without matching enter");
    if (__atomic_sub_fetch(&sched_quiesce_depth_, 1, __ATOMIC_RELEASE) == 0) {
        __atomic_store_n(&sched_quiesced_, false, __ATOMIC_RELEASE);
        // #706: re-drive every AP whose due arm the window cancelled.  The
        // kick takes NO lock and publishes no mailbox payload, so the
        // global->leaf order is untouched even on callers that still hold
        // scheduler_lock_ across quiesce_exit (set_affinity_err's refusal
        // path); the IPI handler drains the empty mailbox and sets
        // need_resched.  Best-effort: a refused send or an AP that cannot
        // take the IPI defers to its next tick - both need_resched and the
        // latch persist.  Never waits (SMP-RESTORE-6).
        for (uint64_t c = 1; c < CONFIG_MAX_CPUS; ++c) {
            if (__atomic_load_n(&sched_ap_arm_lost_[c], __ATOMIC_ACQUIRE) !=
                0) {
                __atomic_store_n(&scheduler_need_resched[c], true,
                                 __ATOMIC_RELEASE);
                (void)arch::send_resched_ipi(c);
            }
        }
    }
    // Same re-assert on the way out: teardown paths must not leak a
    // raised class into the resumed world.
    arch::tpr_reassert_accept_all();
}

void Scheduler::mailbox_publish(uint64_t cpu, TaskControlBlock &task) noexcept {
    ENSURE(validate_task_ptr(&task, "mailbox_publish"));
    cpu %= CONFIG_MAX_CPUS;
    // IF=0 across the publish (internal guard): a same-CPU ISR can never
    // preempt mid-publish, so the blocking leaf take below can only
    // contend with the OTHER CPU (which always progresses) — deadlock-free
    // from both task and ISR context.  Leaf-last order everywhere.
    arch::IrqGuard irq_guard{};
    SpinLockGuard<sync::SpinLock> guard(wake_mailbox_lock_[cpu]);
    uint64_t n = __atomic_load_n(&wake_mailbox_count_[cpu], __ATOMIC_RELAXED);
    if (n >= MAILBOX_SLOTS)
        panic("sched: wake mailbox overflow (fail-closed bound)");
    wake_mailbox_[cpu][n].task = &task;
    wake_mailbox_[cpu][n].id = task.id;
    wake_mailbox_[cpu][n].generation = task.generation;
    __atomic_store_n(&wake_mailbox_count_[cpu], n + 1, __ATOMIC_RELEASE);
}

#if defined(CONFIG_DEBUG)
void Scheduler::mailbox_publish_for_test(uint64_t cpu,
                                         TaskControlBlock &task) noexcept {
    mailbox_publish(cpu, task);
}
#endif

void Scheduler::mailbox_drain() noexcept {
    uint64_t cpu = sched_cpu() % CONFIG_MAX_CPUS;
    // Runs in the SCHED-IPI handler (IF=0).  try_lock the global (a BSP
    // task-context holder may be mid-mutation); skip on contention — the
    // entries stay queued for the next IPI/tick (never dropped here).
    // The leaf is blocking-safe (see publish: same-CPU publishers are
    // IF=0-excluded while we run).
    if (!scheduler_lock_.try_lock())
        return;
    SchedulerLockGuard outer(scheduler_lock_, adopt_lock);
    ENSURE(scheduler_lock_.holder() != nullptr); // issue #369 T2a: adopted global held before the leaf take below
    SpinLockGuard<sync::SpinLock> guard(wake_mailbox_lock_[cpu]);
    for (;;) {
        uint64_t n = __atomic_load_n(&wake_mailbox_count_[cpu], __ATOMIC_RELAXED);
        if (n == 0)
            return;
        --n;
        TaskControlBlock *task = wake_mailbox_[cpu][n].task;
        uint64_t id = wake_mailbox_[cpu][n].id;
        uint64_t generation = wake_mailbox_[cpu][n].generation;
        wake_mailbox_[cpu][n].task = nullptr;
        __atomic_store_n(&wake_mailbox_count_[cpu], n, __ATOMIC_RELEASE);
        // Generation guard (irq_delivery waiter_gen pattern): a task
        // destroyed + block-reused between publish and drain must never
        // dispatch (UAF). Stale entries are dropped, never retried.
        if (!task || task->magic != TaskControlBlock::TCB_MAGIC ||
            task->id != id || task->generation != generation)
            continue;
        if (task->state == TaskState::TERMINATED ||
            task->state == TaskState::REAPED)
            continue;
        // F4 INV-ADM-1 layer a (issue #557): the SCHED-IPI mailbox
        // drain is a wake-decision site (the only READY write in this
        // TU) — absorb before the READY write below.
        if (Scheduler::admin_absorb_wake(*task)) {
            continue;
        }
        if (!sched_context_mark_ready_guarded(*task)) {
            continue;
        }
        task->state = TaskState::READY;
        // Issue #19: route through enqueue_ready so EDF-eligible tasks
        // land in the deadline list (a direct bitmap enqueue here would
        // strand an EDF task in the wrong queue).
        // Issue #582: typed paths (dequeue clears both queues + deferral
        // + stale arms) instead of raw field writes.
        Scheduler::dequeue_ready(*task);
        enqueue_ready(*task);
    }
}

void Scheduler::sched_ipi_handler() noexcept {
    mailbox_drain();
    __atomic_store_n(&Scheduler::SwSlots::need_resched(), true,
                     __ATOMIC_RELEASE);
    // Issue #736: a cross-CPU reschedule IPI on an AP must dispatch the
    // queued target now, not merely latch need_resched for a later timer
    // tick.  The AP tick's scheduler_lock_ try_lock can lose to the BSP, so
    // depending on the timer alone can starve remote enqueue dispatch
    // indefinitely.  ap_tick is the established dispatch-only ISR entry
    // (same try_lock discipline; quiesce parks it fail-closed).  BSP keeps
    // its full tick path unchanged.
    if (sched_cpu() != 0)
        ap_tick();
}

void Scheduler::ap_tick() noexcept {
    // AP dispatch-only tick (spec §3.4.4): quiesce parks everything;
    // otherwise run the standard decision on own state (try_lock inside;
    // loser retries next tick). No accounting/deadlines/watchdogs.
    if (__atomic_load_n(&sched_quiesced_, __ATOMIC_ACQUIRE))
        return;
    // #706 INV-1a: this CPU repairs its OWN published current after a
    // quiesce-cancelled arm, using its own live RSP (the INV-1 authority).
    // Cleared only here, by the owning CPU; the BSP never clears an AP slot.
    const uint64_t own = sched_cpu() % CONFIG_MAX_CPUS;
    if (__atomic_exchange_n(&sched_ap_arm_lost_[own], 0, __ATOMIC_ACQ_REL) !=
        0) {
        reconcile_own_current_from_rsp();
    }
    // #718: a contended IPI drain leaves entries queued (mailbox_drain
    // try_locks the scheduler lock); retry on this tick so a published wake
    // cannot be stranded until the next IPI.
    if (__atomic_load_n(&wake_mailbox_count_[own], __ATOMIC_ACQUIRE) != 0)
        mailbox_drain();
    rate_monotonic_schedule();
}

}  // namespace kernel
