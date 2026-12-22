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

/// @file scheduler_tick.cpp
/// @brief Timer-tick dispatch heart for Scheduler (issue #323).
///        Pure move out of scheduler.cpp: no logic changes.

#include <kernel/task/scheduler.hpp>
#include <kernel/task/sched_context.hpp>
#include <kernel/daemon/supervisor.hpp> // issue #191: owns_restart gate + tick poke
#include <kernel/task/scheduler_tick_internal.hpp>
#include <kernel/task/scheduler_debug_internal.hpp>    // issue #323 tick/dispatch diagnostics
#include <kernel/task/scheduler_queue_internal.hpp>     // issue #323 edf_* dispatch helpers
#include <kernel/task/scheduler_switch_internal.hpp>    // issue #323 current_sp/H2 engine consts
#include <kernel/task/scheduler_lifecycle_internal.hpp> // issue #323 deferred-kill count
#include <kernel/task/scheduler_path.hpp>               // issue #347 dispatch_step
#include <kernel/task/park_trace.hpp>                   // issue #647 Phase-2
#include <kernel/task/sporadic_server.hpp>
#include <kernel/task/idle_monitor.hpp>                 // issue #323 idle_note_* hooks
#include <kernel/core/global_state.hpp>                 // issue #323 H2_REC
#include <kernel/log/dmesg.hpp>
#include <kernel/debug/debug_stop.hpp>
#include <kernel/debug/ipc_sched_trace.hpp>
#include <kernel/time/posix_time.hpp>                   // issue #323 PosixTime
#include <kernel/ipc/pager_registry.hpp>                // issue #323 PagerRegistry
#include <kernel/arch/timer.hpp>
#include <kernel/arch/io.hpp>
#include <kernel/arch/hal/irq_guard.hpp>
#include <kernel/sync/spinlock_guard.hpp>
#include <kernel/sync/spinlock_order.hpp> // M2 §6.2 INV-C1 contract check
#include <kernel/sync/irq_contract.hpp>  // issue #546-A tick lateness + de-gated INV-C1
#include <kernel/task/tick_watchdog.hpp>  // M2 §6.2 item 6
#include <kernel/memory/mem_pressure_notify.hpp> // issue #575 INV-2 poke site
#include <kernel/task/liveness_ledger.hpp>  // issue #546-D age accounting
#include <kernel/health/health_status.hpp> // issue #712 recovery latch
#include <kernel/time/timer_wheel.hpp>
#include <kernel/memory/tlb_shootdown.hpp>
#include <kernel/memory/mempool.hpp>
#include <kernel/test/resource_tracker.hpp>
#include <kernel/test/park_seam.hpp>
#include <kernel/daemon/daemon_mgr.hpp>
#include <signal.hpp>
#include <lib/logger.hpp>
#include <assert.hpp>

namespace kernel {

using sched_queue::edf_eligible;
using sched_queue::edf_peek_valid_own;
using sched_queue::edf_preempt_candidate;
using sched_queue::edf_resort;
using sched_switch::current_sp;
using sched_switch::H2_EV_CLR_RMS;
using sched_lifecycle::s_deferred_kill_count;
using sched_debug::debug_tick_pc_;
using sched_debug::is_poisoned_block;
#if defined(CONFIG_DEBUG)
using sched_debug::g_diag_rms_count;
using sched_debug::g_diag_tick_count;
#endif

namespace {
// Issue #600 Part 2: single bitmap-absence proof shared by the sweep's
// EDF and FIXED branches (one implementation, no duplicated loops).
// True when no level queue of the task's affinity target physically
// contains it. Caller holds scheduler_lock_, so absence is proven.
bool sweep_bitmap_absent(const TaskControlBlock &task) noexcept {
    for (uint64_t prio_idx = 0; prio_idx <= CONFIG_PRIORITY_CEILING;
         ++prio_idx) {
        if (Scheduler::rq_task(task).queue(prio_idx).contains(task))
            return false;
    }
    return true;
}
} // namespace

void Scheduler::on_tick() noexcept {
#if defined(CONFIG_DEBUG)
    __atomic_fetch_add(&g_diag_tick_count, 1ULL, __ATOMIC_RELAXED);
#endif
    // Issue #546-A: always-on tick-arrival lateness sample (INV-IRQOFF-1).
    // One raw_counter read + saturating high-water; identical in both
    // builds. Runs before the AP branch so late AP ticks are visible too.
    irq_contract::note_tick_arrival();
    // Issue #25 C1: APs run dispatch-only ticks (spec §3.4.4).  The full
    // body below is BSP-only (unchanged); the AP skips accounting,
    // deadlines, watchdogs, zombies and sporadic (non-real-time in C1).
    if (sched_cpu() != 0) {
        ap_tick();
        return;
    }
    uint64_t current_tick = arch::Timer::ticks();
#if defined(CONFIG_DEBUG_IPC_SCHED)
    if (all_tasks_.size() >= 6) {
        const bool lk_held = scheduler_lock_.try_lock();
        if (lk_held) {
            SchedulerLockGuard guard(scheduler_lock_, adopt_lock);
            IPC_SCHED_TRACE("[TICK]", "t=", current_tick, "lk=",
                            (uint64_t)lk_held, "h=",
                            (uint64_t)scheduler_lock_.holder(), "nt=",
                            (uint64_t)all_tasks_.size());
        }
    }
    // ==== Lock-contention detector (diagnostic only) ====
    // NOTE: on_tick may be called from task context (e.g. tests calling
    // Scheduler::on_tick() in a loop).  In that case the lock is legitimately
    // held by the *caller's* on_tick body, not by the ISR.  The timer ISR's
    // on_tick then repeatedly finds lk=0 until the caller's on_tick returns.
    // This is NOT a stuck lock — it is temporary contention.  Track the holder
    // address across invocations: if the holder changes, the lock was released
    // and re-acquired — not stuck.
    {
        bool held = scheduler_lock_.try_lock();
        const void *curr_holder = scheduler_lock_.holder();
        if (held) {
            SchedulerLockGuard guard(scheduler_lock_, adopt_lock);
            current_cpu().lk0_count = 0;
            current_cpu().last_holder = nullptr;
        } else {
            if (curr_holder != current_cpu().last_holder) {
                // Holder changed — lock was released and re-acquired
                current_cpu().lk0_count = 1;
                current_cpu().last_holder = curr_holder;
            } else {
                ++current_cpu().lk0_count;
            }
            if (current_cpu().lk0_count >= 200) {
                char buf[128];
                int p = 0;
                kernel::debug::fmt_str(buf, p, "[LK-CONTEND] h=");
                p = kernel::debug::fmt_u64(buf, p,
                    (uint64_t)curr_holder);
                kernel::debug::fmt_str(buf, p, " cur=");
                p = kernel::debug::fmt_u64(buf, p,
                    current_task() ? (uint64_t)current_task()->id : 0u);
                kernel::debug::fmt_str(buf, p, " st=");
                p = kernel::debug::fmt_u64(buf, p,
                    current_task()
                        ? (uint64_t)current_task()->state
                        : 99u);
                kernel::debug::fmt_str(buf, p, " sched=");
                p = kernel::debug::fmt_u64(buf, p,
                    (uint64_t)Scheduler::SwSlots::need_resched());
                buf[p] = 0;
                kernel::debug::trace(buf);
                for (auto *t = all_tasks_.first_ptr(); t;
                     t = all_tasks_.next_ptr(t)) {
                    if (t->magic != TaskControlBlock::TCB_MAGIC) continue;
                    char tb[96];
                    int tp = 0;
                    kernel::debug::fmt_str(tb, tp, "  T");
                    tp = kernel::debug::fmt_u64(tb, tp, t->id);
                    kernel::debug::fmt_str(tb, tp, " st=");
                    tp = kernel::debug::fmt_u64(tb, tp,
                        (uint64_t)t->state);
                    kernel::debug::fmt_str(tb, tp, " inrq=");
                    tp = kernel::debug::fmt_u64(tb, tp,
                        t->in_ready_queue_ ? 1u : 0u);
                    tb[tp] = 0;
                    kernel::debug::trace(tb);
                }
                // Log warning but do NOT halt — high contention is not
                // necessarily a stuck lock (e.g. task-context on_tick).
                kernel::debug::trace("[LK-CONTEND] possible lock contention");
                current_cpu().lk0_count = 0;
                current_cpu().last_holder = nullptr;
            }
        }
    }
#endif

    if (!preempt_enabled_) {
        return;
    }

    bool lock_acquired = scheduler_lock_.try_lock();
    if (lock_acquired) {
        SchedulerLockGuard guard(scheduler_lock_, adopt_lock);
#if defined(CONFIG_DEBUG_IPC_SCHED)
        // Universal hang detector: if no actual context switch has occurred for
        // STALL_LIMIT ticks while a non-idle task is still runnable, the
        // scheduler is frozen (any of: deferred-switch CR3 race, blocked-in-runq
        // live-lock, stale-trigger self-deadlock).  Dump full state and halt so
        // ONE run yields complete evidence.
        {
            const uint64_t now = arch::Timer::ticks();
            if (current_cpu().last_switch_tick == 0)
                current_cpu().last_switch_tick = now; // prime on first tick
            // A stall is only real if a context switch is actually REQUIRED
            // (needs_switch()) but none has occurred.  The previous predicate
            // ("any non-idle task READY/RUNNING") fired during legitimate
            // long-running kernel tests (e.g. PmmExhaustion's 100k-iteration
            // allocation loop) where the current RUNNING task is the highest
            // effective priority and no preemption is due — that is correct
            // scheduler behavior, not a freeze.  Use needs_switch() so only a
            // genuine failure to dispatch a due task is reported.
            bool runnable = needs_switch();
            const uint64_t since_switch =
                (now > current_cpu().last_switch_tick) ? (now - current_cpu().last_switch_tick) : 0;
            if (runnable && since_switch > 300 && current_cpu().wedge_emitted < 8) {
                ++current_cpu().wedge_emitted;
                char wb[128];
                int wp = 0;
                 kernel::debug::fmt_str(wb, wp, "[STALL] ticks_since_switch=");
                 wp = kernel::debug::fmt_u64(wb, wp, since_switch);
                 kernel::debug::fmt_str(wb, wp, " cur=");
                 wp = kernel::debug::fmt_u64(
                     wb, wp,
                     (current_task()
                          ? static_cast<uint64_t>(current_task()->id)
                          : 0u));
                kernel::debug::fmt_str(wb, wp, " bm_lo=");
                wp = kernel::debug::fmt_u64(
                    wb, wp, rq_own().bitmap().raw_lo());
                kernel::debug::fmt_str(wb, wp, " bm_hi=");
                wp = kernel::debug::fmt_u64(
                    wb, wp, rq_own().bitmap().raw_hi());
                wb[wp] = 0;
                kernel::debug::trace(wb);
                for (auto *t = all_tasks_.first_ptr(); t;
                     t = all_tasks_.next_ptr(t)) {
                    if (t->magic != TaskControlBlock::TCB_MAGIC)
                        continue;
                    char tb[128];
                    int tp = 0;
                    kernel::debug::fmt_str(tb, tp, "  T");
                    tp = kernel::debug::fmt_u64(tb, tp, t->id);
                    kernel::debug::fmt_str(tb, tp, " st=");
                    tp = kernel::debug::fmt_u64(
                        tb, tp, static_cast<uint64_t>(t->state));
                    kernel::debug::fmt_str(tb, tp, " inrq=");
                    tp = kernel::debug::fmt_u64(
                        tb, tp, t->in_ready_queue_ ? 1u : 0u);
                    kernel::debug::fmt_str(tb, tp, " rq=");
                    tp = kernel::debug::fmt_u64(tb, tp, t->rq_priority_);
                    kernel::debug::fmt_str(tb, tp, " eff=");
                    tp = kernel::debug::fmt_u64(
                        tb, tp, effective_priority(t));
                    kernel::debug::fmt_str(tb, tp, " pg=");
                    tp = kernel::debug::fmt_u64(tb, tp, t->get_page_table());
                    tb[tp] = 0;
                    kernel::debug::trace(tb);
                }
                kernel::debug::trace("[STALL] HALT");
                arch::cli();
                for (;;)
                    arch::hlt();
            }
        }
        // H2 diagnostic detectors.  Both halt the CPU on catch so a SINGLE run
        // freezes QEMU with the full serial evidence (no brute-forcing).
        {
            uint64_t phys_rsp{};
            phys_rsp = current_sp();
            const uint64_t save_to = reinterpret_cast<uint64_t>(
                __atomic_load_n(&Scheduler::SwSlots::save_rsp_to(), __ATOMIC_ACQUIRE));

            // --- (C) INV-2 desync: a BLOCKED/WAITING task still in the runq
            //     (in_ready_queue_==1).  next_task() will keep selecting it,
            //     producing the live-lock (constant RSP, next=X repeated).
            bool blocked_in_runq = false;
            for (auto *t = all_tasks_.first_ptr(); t;
                 t = all_tasks_.next_ptr(t)) {
                if (t->magic != TaskControlBlock::TCB_MAGIC)
                    continue;
                if (is_idle_task(t))
                    continue;
                if (queue_target(*t) != sched_cpu())
                    continue; // issue #25 C1: own-CPU tasks only (no remote
                              // queue reads — torn metadata false-alarms)
                if (t->state == TaskState::BLOCKED ||
                    t->state == TaskState::WAITING) {
                    if (t->in_ready_queue_) {
                        blocked_in_runq = true;
                        if (current_cpu().wedge_emitted < 8) {
                            char wb[128];
                            int wp = 0;
                            kernel::debug::fmt_str(wb, wp,
                                                  "[WEDGE] blocked-in-runq id=");
                            wp = kernel::debug::fmt_u64(wb, wp, t->id);
                            kernel::debug::fmt_str(wb, wp, " st=");
                            wp = kernel::debug::fmt_u64(
                                wb, wp,
                                static_cast<uint64_t>(t->state));
                            kernel::debug::fmt_str(wb, wp, " inrq=1 phys=");
                            bool phys = false;
                            for (uint64_t p = 0;
                                 p <= CONFIG_PRIORITY_CEILING && !phys; ++p) {
                                if (rq_task(*t).queue(p).contains(*t))
                                    phys = true;
                            }
                            wp = kernel::debug::fmt_u64(wb, wp,
                                                        phys ? 1u : 0u);
                            wb[wp] = 0;
                            kernel::debug::trace(wb);
                        }
                    }
                }
            }

            // --- orphan: READY/RUNNING task flagged in_ready_queue_ but not
            //     physically linked in any priority queue.
            bool orphan_found = false;
            for (auto *t = all_tasks_.first_ptr(); t;
                 t = all_tasks_.next_ptr(t)) {
                if (t->magic != TaskControlBlock::TCB_MAGIC)
                    continue;
                if (is_idle_task(t) || t == current_task())
                    continue;
                if (queue_target(*t) != sched_cpu())
                    continue; // issue #25 C1: own-CPU tasks only
                if (t->state != TaskState::READY &&
                    t->state != TaskState::RUNNING)
                    continue;
                if (!t->in_ready_queue_)
                    continue;
                bool phys = false;
                for (uint64_t p = 0;
                     p <= CONFIG_PRIORITY_CEILING && !phys; ++p) {
                    if (rq_task(*t).queue(p).contains(*t))
                        phys = true;
                }
                if (!phys) {
                    orphan_found = true;
                    if (current_cpu().wedge_emitted < 8) {
                        IPC_SCHED_TRACE(
                            "[WEDGE]", "orphan=", t->id, "st=",
                            static_cast<uint64_t>(t->state), "inrq=",
                            t->in_ready_queue_ ? 1u : 0u, "phys=", 0u);
                    }
                }
            }

            if ((orphan_found || blocked_in_runq) && current_cpu().wedge_emitted < 8) {
                ++current_cpu().wedge_emitted;
                // Full dump then halt so this ONE run is sufficient evidence.
                char wb[128];
                int wp = 0;
                kernel::debug::fmt_str(wb, wp, "[WEDGE] save_to=");
                wp = kernel::debug::fmt_u64(wb, wp, save_to);
                kernel::debug::fmt_str(wb, wp, " cur=");
                wp = kernel::debug::fmt_u64(
                    wb, wp,
                    (current_task()
                         ? static_cast<uint64_t>(current_task()->id)
                         : 0u));
                kernel::debug::fmt_str(wb, wp, " bm_lo=");
                wp = kernel::debug::fmt_u64(
                    wb, wp, rq_own().bitmap().raw_lo());
                kernel::debug::fmt_str(wb, wp, " bm_hi=");
                wp = kernel::debug::fmt_u64(
                    wb, wp, rq_own().bitmap().raw_hi());
                kernel::debug::fmt_str(wb, wp, " physrsp=");
                wp = kernel::debug::fmt_u64(wb, wp, phys_rsp);
                wb[wp] = 0;
                kernel::debug::trace(wb);
                // Per-task summary.
                for (auto *t = all_tasks_.first_ptr(); t;
                     t = all_tasks_.next_ptr(t)) {
                    if (t->magic != TaskControlBlock::TCB_MAGIC)
                        continue;
                    char tb[128];
                    int tp = 0;
                    kernel::debug::fmt_str(tb, tp, "  T");
                    tp = kernel::debug::fmt_u64(tb, tp, t->id);
                    kernel::debug::fmt_str(tb, tp, " st=");
                    tp = kernel::debug::fmt_u64(
                        tb, tp, static_cast<uint64_t>(t->state));
                    kernel::debug::fmt_str(tb, tp, " inrq=");
                    tp = kernel::debug::fmt_u64(
                        tb, tp, t->in_ready_queue_ ? 1u : 0u);
                    kernel::debug::fmt_str(tb, tp, " rq=");
                    tp = kernel::debug::fmt_u64(tb, tp, t->rq_priority_);
                    kernel::debug::fmt_str(tb, tp, " eff=");
                    tp = kernel::debug::fmt_u64(
                        tb, tp, effective_priority(t));
                    kernel::debug::fmt_str(tb, tp, " pg=");
                    tp = kernel::debug::fmt_u64(tb, tp, t->get_page_table());
                    tb[tp] = 0;
                    kernel::debug::trace(tb);
                }
                // Only halt for orphans (INV-2 violation: READY/RUNNING task
                // not physically linked).  BLOCKED+inrq is benign — the
                // scheduler handles it via next_task()'s while loop.
                if (!orphan_found) {
                    kernel::debug::trace("[WEDGE] block-in-runq skipped (benign)");
                } else {
                    kernel::debug::trace("[WEDGE] HALT");
                    arch::cli();
                    for (;;)
                        arch::hlt();
                }
            }
        }
#endif
#if CONFIG_DEADLINE_MONITOR_TASK
        // Harness owns lifecycle (see harness_owns_lifecycle): the reaper
        // must not race test ScopeGuards (double-free UAF otherwise).
        if (!harness_owns_lifecycle()) {
            __atomic_store_n(&s_scan_requested_, 1, __ATOMIC_RELEASE);
            // on_tick already holds scheduler_lock_ (acquired at line 548 and
            // released at line 839).  The monitor's block transition also takes
            // scheduler_lock_ (around both dequeue and the BLOCKED store), so
            // this wake's READY+enqueue is mutually exclusive with the monitor's
            // block — no half-blocked task can be re-enqueued (the [WEDGE] INV-5
            // violation).  Do NOT take the lock again here (non-recursive).
            if (s_monitor_task_ &&
                s_monitor_task_->magic == TaskControlBlock::TCB_MAGIC &&
                s_monitor_task_->state == TaskState::BLOCKED) {
                // G2: magic-guarded, provably live — bind a reference
                // (docs/irqguard-ledger.md §G2-A).
                TaskControlBlock &m = *s_monitor_task_;
                // F4 INV-ADM-1 layer a (issue #557): the monitor is a
                // kernel task (never parkable via authority), but no
                // READY write is exempt from the absorb rule.
                if (!Scheduler::admin_absorb_wake(m) &&
                    sched_context_mark_ready_guarded(m)) {
                    m.state = TaskState::READY;
                    enqueue_ready(m);
                }
            }
        }
#else
#if CONFIG_DEADLINE_MISS_DETECTION
        // O(1) deadline scan via DeadlineList.  Issue #25 C1: skip tasks
        // not affine to this CPU (re-insert + stop: the list is
        // time-ordered, so later entries expire later — another CPU's
        // tick services them; AP-affine tasks are not serviced in C1).
        while (auto *task = deadline_list_.pop_earliest_if_expired()) {
            if (queue_target(*task) != sched_cpu()) {
                deadline_list_.insert(*task);
                break;
            }
            if (task->get_sporadic_server()) {
                task->ss_state_on_deadline_miss =
                    static_cast<uint8_t>(task->get_sporadic_server()->state());
                task->ss_budget_on_deadline_miss =
                    task->get_sporadic_server()->remaining_budget();
            }
            task->deadline_missed = true;
            ++task->deadline_miss_count;
            deadline_miss_handler(*task,
                                  arch::Timer::ticks() - task->deadline_ticks);
        }
#endif
#endif // CONFIG_DEADLINE_MONITOR_TASK

        // Issue #17: event-timer wheel expiries for this CPU. Pure callee
        // of the tick (no timer programming, no source reads): now_ns
        // comes from the #16 monotonic clock. Bounded pop cap; skipped
        // expiries stay armed for the next tick. Callbacks run under the
        // outer scheduler_lock_: they must be non-blocking and must not
        // take scheduler services or reschedule (audit #17 contract).
        time::TimerWheel::on_tick(arch::Timer::ns_monotonic(),
                                  sched_cpu());

        // Issue #18: bounded-receive timeout apply. Wheel callbacks only
        // set recv_timed_out; the wake is applied here under the
        // already-held scheduler_lock_ (deadline-monitor wake precedent —
        // never take the non-recursive lock again). Guards mirror the
        // accounting walk below (magic, liveness, affinity).
        // Level-triggered (not edge): the wake re-applies every tick until
        // the waiter observes it (resume cancel) or dies (cleanup cancel).
        // A silently dequeued waiter is thus re-queued next tick instead
        // of stranding: enqueue_ready refuses duplicates, so re-apply is
        // idempotent. Never clobber a RUNNING state.
        for (auto *task = all_tasks_.first_ptr(); task;
             task = all_tasks_.next_ptr(task)) {
            if (task->magic != TaskControlBlock::TCB_MAGIC)
                continue;
            if (!__atomic_load_n(&task->recv_timeout_armed,
                                 __ATOMIC_ACQUIRE) ||
                !__atomic_load_n(&task->recv_timed_out, __ATOMIC_ACQUIRE))
                continue;
            if (task->generation != task->recv_timeout_gen)
                continue;
            if (queue_target(*task) != sched_cpu())
                continue;
            // F4 INV-ADM-1 layer a (issue #557): absorb before the
            // READY write below — the parked task keeps its waiter.
            if (Scheduler::admin_absorb_wake(*task)) {
                continue;
            }
            if (!sched_context_mark_ready_guarded(*task)) {
                continue;
            }
            if (task->state == TaskState::BLOCKED) {
                task->state = TaskState::READY;
            } else if (task->state == TaskState::READY) {
                if (task->in_ready_queue_) {
                    // #345: already queued — duplicate per-tick re-wake
                    // would starve lower priorities (wdwake 1:1). Skip;
                    // stranded READY (!in_queue) still rescued below.
                    continue;
                }
                // Stranded READY (!in_queue) -> rescue via enqueue
            } else {
                // SIL 3 guard (audit issue #18): never queue RUNNING etc.
                // (current-never-queued invariant).
                continue;
            }
            enqueue_ready(*task);
            __atomic_store_n(&Scheduler::SwSlots::need_resched(), true,
                             __ATOMIC_RELEASE);
        }

        // Issue #47 step-b2: bounded-IRQ-wait timeout apply.  Same contract
        // as the #18 block above (wheel callbacks only set the flag; the
        // wake applies here under the held scheduler_lock_; level-triggered
        // re-apply; never clobber RUNNING).  The woken waiter observes the
        // timeout in sys_irq_wait's resume path and falls back to the
        // bounded device poll.
        for (auto *task = all_tasks_.first_ptr(); task;
             task = all_tasks_.next_ptr(task)) {
            if (task->magic != TaskControlBlock::TCB_MAGIC)
                continue;
            if (!__atomic_load_n(&task->irq_wait_armed,
                                 __ATOMIC_ACQUIRE) ||
                !__atomic_load_n(&task->irq_wait_timed_out,
                                 __ATOMIC_ACQUIRE))
                continue;
            if (task->generation != task->irq_wait_gen)
                continue;
            if (queue_target(*task) != sched_cpu())
                continue;
            // F4 INV-ADM-1 layer a (issue #557): absorb before the
            // READY write below — the parked task keeps its waiter.
            if (Scheduler::admin_absorb_wake(*task)) {
                continue;
            }
            if (!sched_context_mark_ready_guarded(*task)) {
                continue;
            }
            if (task->state == TaskState::BLOCKED) {
                task->state = TaskState::READY;
            } else if (task->state == TaskState::READY) {
                if (task->in_ready_queue_)
                    continue;
            } else {
                continue;
            }
            enqueue_ready(*task);
            __atomic_store_n(&Scheduler::SwSlots::need_resched(), true,
                             __ATOMIC_RELEASE);
        }

        // Issue #76: bounded-nanosleep apply + timerfd waiter wakes. Wheel
        // callbacks only set sleep_expired / waiter_done; the wakes are
        // applied here under the already-held scheduler_lock_ (same
        // contract as the #18 block above). Level-triggered: a missed wake
        // re-applies next tick; enqueue_ready is idempotent. Never clobber
        // a RUNNING state (H2 guard, copied from above).
        for (auto *task = all_tasks_.first_ptr(); task;
             task = all_tasks_.next_ptr(task)) {
            if (task->magic != TaskControlBlock::TCB_MAGIC)
                continue;
            if (!__atomic_load_n(&task->sleep_armed, __ATOMIC_ACQUIRE) ||
                !__atomic_load_n(&task->sleep_expired, __ATOMIC_ACQUIRE))
                continue;
            if (task->generation != task->sleep_gen)
                continue;
            if (queue_target(*task) != sched_cpu())
                continue;
            // F4 INV-ADM-1 layer a (issue #557): absorb before the
            // READY write below — the parked task keeps its waiter.
            const bool scan_absorbed =
                Scheduler::admin_absorb_wake(*task);
            // #647 Phase-2: wake-scan witness. Recorded before the
            // state branch; the enqueue prediction is computable here
            // (BLOCKED always enqueues; READY enqueues iff not queued).
            {
                const uint64_t scan_pre =
                    static_cast<uint64_t>(task->state);
                const bool scan_was_ready =
                    task->state == TaskState::READY;
                const bool scan_enqueues =
                    !scan_absorbed &&
                    (task->state == TaskState::BLOCKED ||
                     (scan_was_ready && !task->in_ready_queue_));
                const bool scan_gen_mismatch =
                    task->generation != task->sleep_gen;
                uint8_t scan_flags = 0;
                if (scan_absorbed) {
                    scan_flags =
                        static_cast<uint8_t>(scan_flags | 0x01);
                }
                if (scan_was_ready) {
                    scan_flags =
                        static_cast<uint8_t>(scan_flags | 0x02);
                }
                if (task->in_ready_queue_) {
                    scan_flags =
                        static_cast<uint8_t>(scan_flags | 0x04);
                }
                if (scan_enqueues) {
                    scan_flags =
                        static_cast<uint8_t>(scan_flags | 0x08);
                }
                if (scan_gen_mismatch) {
                    scan_flags =
                        static_cast<uint8_t>(scan_flags | 0x10);
                }
                park_trace_record(ParkTraceKind::WakeScanHit, *task,
                                  scan_pre, scan_flags);
            }
            if (scan_absorbed) {
                continue;
            }
            if (!sched_context_mark_ready_guarded(*task)) {
                continue;
            }
            if (task->state == TaskState::BLOCKED)
                task->state = TaskState::READY;
            else if (task->state != TaskState::READY)
                continue;
            enqueue_ready(*task);
            __atomic_store_n(&Scheduler::SwSlots::need_resched(), true,
                             __ATOMIC_RELEASE);
        }
        // Timerfd waiter wakes live in the PosixTime registry (slots are
        // not TCB fields): same lock position, leaf posix lock only.
        time::PosixTime::reapply_wakes(sched_cpu());

        // Issue #249: stranded-READY rescue. A non-current, non-idle task
        // that is READY but physically queued nowhere is undispatchable
        // (observed: shell id 6 wedged after an enqueue-while-current was
        // evicted by next_task's candidate==current branch, which pops and
        // clears in_ready_queue_; the unconditional dequeue_ready in
        // Notify::wait cannot repair a loss that happens after the last
        // dequeue, and the orphan detector above requires inrq==1 so it
        // is blind to this signature). Issue #582: the mirror signature
        // (READY + in_ready_queue_==1 + linked nowhere, from a refused
        // re-enqueue on a stale flag) is rescued here too — the physical
        // scan proves absence under scheduler_lock_ before any flag is
        // cleared. Wake paths that strand a task do
        // not recur, so re-apply level-triggered every tick until the
        // task dispatches or dies. Detection-first: count + warn per
        // rescue (H2-ENQDEAD precedent) so a recurring wake-loss can never
        // hide behind the heal. Issue #600 Part 2 (INV-RQ-4): the EDF
        // gate no longer blinds the sweep — EDF-eligible READY tasks
        // with neither chain nor bitmap membership are rescued via
        // enqueue_ready (which routes them to edf_insert), so every
        // READY task owned by this CPU and member of neither list is
        // rescued within one tick. Bounded by
        // STRANDED_RESCUE_SCAN_MAX; no foreign locks, no allocation,
        // never clobbers a non-READY state (H2 guard, copied from #18).
        uint64_t sweep_count = 0;
        for (auto *task = all_tasks_.first_ptr();
             task != nullptr && sweep_count < STRANDED_RESCUE_SCAN_MAX;
             task = all_tasks_.next_ptr(task)) {
            ++sweep_count;
            if (task->magic != TaskControlBlock::TCB_MAGIC)
                continue;
            if (is_idle_task(task) || task == current_task())
                continue;
            if (queue_target(*task) != sched_cpu())
                continue; // issue #25 C1: own-CPU tasks only
            if (task->state != TaskState::READY)
                continue; // never clobber RUNNING/BLOCKED/etc (H2)
            // Issue #600 Part 2: EDF-eligible tasks are chain members —
            // prove bitmap absence (they must be in neither list) and
            // rescue through the single routing point. Chain-flagged
            // tasks stay owned by edf_peek_valid_own (chain-only view).
            if (edf_eligible(*task)) {
                if (task->in_edf_queue_)
                    continue;
                if (!sweep_bitmap_absent(*task))
                    continue; // bitmap-linked — nothing to rescue
                // Non-current + flagged is a lost-consume bug, never a
                // valid deferral (same mirror as the FIXED branch below).
                task->ready_deferred_ = false;
                const uint64_t edf_rescue_no = ++edf_orphan_rescue_count_;
                health::note_recovery();
                if (edf_rescue_no == 1 ||
                    (edf_rescue_no % STRANDED_RESCUE_WARN_EVERY) == 0) {
                    Logger::warn(
                        "sched: EDF-eligible stranded READY rescued "
                        "#%lx id=%lx eff=%lx",
                        edf_rescue_no, task->id,
                        effective_priority(task));
                    if (edf_rescue_no == 1) {
                        sched_debug::sched_runq_trace_dump(task->id, 8);
                    }
                }
                enqueue_ready(*task);
                __atomic_store_n(&Scheduler::SwSlots::need_resched(), true,
                                 __ATOMIC_RELEASE);
                continue;
            }
            if (task->in_edf_queue_)
                continue; // EDF path owns these (edf_peek_valid_own)
            if (!sweep_bitmap_absent(*task))
                continue; // physically queued — nothing to rescue
            // Issue #250: a legitimately-deferred task is always current
            // while flagged (wake-side mirror), and the sweep already
            // skips current — so non-current + flagged is a lost-consume
            // bug, not a valid deferral. Clear and rescue anyway (never
            // skip: skipping on flag would reintroduce the wedge on flag
            // loss). Issue #582: the same holds for flagged-but-unlinked
            // (refused re-enqueue on a stale flag); the physical scan
            // above ran under scheduler_lock_, so absence is proven and
            // clearing the stale flag cannot orphan a linked node.
            task->ready_deferred_ = false;
            uint64_t rescue_no = 0;
            if (task->in_ready_queue_) {
                // Issue #582 §5.4: typed detach (the scan above proved
                // absence under scheduler_lock_, so the splice no-ops and
                // the membership clears as one unit) instead of raw field
                // writes.  First detection also dumps the op-ring for the
                // interleaving that produced the desync.
                rq_task(*task).detach(*task);
                rescue_no = ++orphan_rescue_count_;
                health::note_recovery();
                if (rescue_no == 1 ||
                    (rescue_no % STRANDED_RESCUE_WARN_EVERY) == 0) {
                    Logger::warn(
                        "sched: flagged-orphan READY rescued #%lx id=%lx eff=%lx",
                        rescue_no, task->id, effective_priority(task));
                    if (rescue_no == 1) {
                        sched_debug::sched_runq_trace_dump(task->id, 8);
                    }
                }
            } else {
                rescue_no = ++stuck_rescue_count_;
                health::note_recovery();
                if (rescue_no == 1 ||
                    (rescue_no % STRANDED_RESCUE_WARN_EVERY) == 0) {
                    Logger::warn(
                        "sched: stranded READY rescued #%lx id=%lx eff=%lx",
                        rescue_no, task->id, effective_priority(task));
                    if (rescue_no == 1) {
                        sched_debug::sched_runq_trace_dump(task->id, 8);
                    }
                }
            }
            enqueue_ready(*task);
            __atomic_store_n(&Scheduler::SwSlots::need_resched(), true,
                             __ATOMIC_RELEASE);
        }

#if CONFIG_IPC_WAKE_SWEEP_ENABLE == 1
        // Issue #642: level-triggered IPC wake sweep with busy-defer +
        // persistence backstop.  The sweep samples a level (BLOCKED +
        // recv-wait + non-empty own inbox), but one sample cannot separate
        // a genuine loss from a transient: a sender's push becomes visible
        // before its wake-gate check runs (IPC::send has no early return
        // between push and gate), so a tick landing in between observes a
        // healthy handoff as parked-with-mail — and fixed-tick persistence
        // is not sufficient either, because a preempted waker queued behind
        // higher-priority work stays parked-with-mail for 2+ ticks with its
        // gate merely pending (convicted live: soak client live and queued
        // at every confirming tick).  The net therefore confirms only when
        // the waiter was observed on consecutive ticks AND no dispatchable
        // work is outstanding, or when the defer backstop expires:
        //   busy = exists scanned task with magic OK, non-idle, !=current,
        //   own-CPU, state == READY (same filter position as the own-CPU
        //   gate, so the semantics are shared).  A preempted waker is
        //   re-queued as READY (scheduler_switch.cpp:825-828), so a
        //   gate-pending waker is visible as busy.
        //   First observation arms the stamp (elapsed 0, no count, no
        //   wake); consecutive observations while busy re-arm with elapsed+1
        //   (no count, no wake); idle or backstop (`elapsed + 1 >=
        //   kIpcWakeBackstopTicks`) confirms (count + wake, stamp 0).
        //   Any gap resets the stamp.
        // Heal bounds: idle confirm at T+2 (<= 2 ticks); busy backstop
        // confirm at T+9 (<= N+1 ticks general, N=8).  A refused set_task_ready
        // re-arms, so the heal repeats instead of starving.  Only the first
        // candidate per tick is served (busy is system-global; fairness
        // bound k*(N+1) for k simultaneous stuck waiters — pathological by
        // definition, the gate requires 0 anyway).
        // Per-task stamp `ipc_wake_obs_tick16` packs [elapsed:8 | tick8]:
        // low byte = `current_tick & 0xFF` of the last observation, high
        // byte = consecutive busy-defers since the arm (saturating at N-1,
        // 8-bit tick aliasing is fail-safe (it needs 256 unscanned ticks,
        // i.e. a genuinely persistent condition).  Lock free by
        // construction (is_empty is a relaxed atomic read; no queue lock
        // is ever taken, so the ISR cannot spin behind an interrupted
        // holder) and list-free (recv waiters are never linked anywhere,
        // so set_task_ready is a complete wake: no unlink, no PI restore,
        // nothing to leak).  Spurious wakes are impossible (own inbox:
        // only this task consumes it).
        // Deliberately EXCLUDED channels: (a) reply-wait (has_from needs
        // the queue lock — ParkLockGuard in the tick ISR could spin on
        // the interrupted holder); covered by the death drain plus the
        // publish-side re-checks.  (b) blocked senders: waking a LISTED waiter without unlinking it breaks the
        // waiter-list invariant (stale links, double-link on re-block,
        // priority-order violation — convicted live: the sweep's wake of
        // lo collapsed IpcPriorityOrderedWake and cascaded into a
        // teardown use-after-free), and unlinking needs the queue lock in
        // ISR context; sender-side windows stay closed structurally
        // (link-before-publish reorder, post-publish and post-wake
        // re-checks, IF=0 rollback).  Detection-first:
        // ipc_wake_rescue_count_ counts confirmed losses only and must
        // stay 0 in a healthy run.
        uint64_t ipc_sweep_count = 0;
        const uint16_t sweep_now8 =
            static_cast<uint16_t>(current_tick & 0xFFu);
        bool sweep_busy = false;
        TaskControlBlock *sweep_cand = nullptr;
        uint8_t sweep_cand_elapsed = 0;
        for (auto *task = all_tasks_.first_ptr();
             task != nullptr && ipc_sweep_count < STRANDED_RESCUE_SCAN_MAX;
             task = all_tasks_.next_ptr(task)) {
            ++ipc_sweep_count;
            if (task->magic != TaskControlBlock::TCB_MAGIC)
                continue;
            if (is_idle_task(task) || task == current_task())
                continue;
            if (queue_target(*task) != sched_cpu())
                continue; // issue #25 C1: own-CPU tasks only
            // #642 busy leg: any dispatchable own-CPU work means a waker
            // may still be pending — evaluated in the same pass, before
            // the BLOCKED gate below.
            if (task->state == TaskState::READY) {
                sweep_busy = true;
                continue;
            }
            if (task->state != TaskState::BLOCKED)
                continue; // never clobber non-BLOCKED states (H2)
            if (!task->blocked_in_recv || task->msg_queue.is_empty())
                continue;
            // #642: persistence leg first — a one-tick transient (push
            // visible, sender gate not yet run) arms the stamp but never
            // counts and never wakes.
            if (static_cast<uint16_t>(
                    (task->ipc_wake_obs_tick16 & 0xFFu) + 1u) !=
                sweep_now8) {
                task->ipc_wake_obs_tick16 = sweep_now8;
                continue;
            }
            // First consecutive candidate only; the decision input (busy)
            // is system-global, so serving one per tick loses nothing in
            // the common case.  The scan must complete the full pass —
            // later READY tasks still set sweep_busy above.
            if (sweep_cand == nullptr) {
                sweep_cand = task;
                sweep_cand_elapsed = static_cast<uint8_t>(
                    task->ipc_wake_obs_tick16 >> 8);
            }
        }
        // #642: single post-loop decision (still under the adopted lock).
        // Confirm on idle, or when the defer backstop expires; otherwise
        // re-arm (no count, no wake).
        if (sweep_cand != nullptr) {
            const bool backstop =
                (static_cast<unsigned>(sweep_cand_elapsed) + 1u) >=
                Scheduler::kIpcWakeBackstopTicks;
            if (sweep_busy && !backstop) {
                sweep_cand->ipc_wake_obs_tick16 = static_cast<uint16_t>(
                    ((static_cast<unsigned>(sweep_cand_elapsed) + 1u) << 8) |
                    sweep_now8);
            } else {
                sweep_cand->ipc_wake_obs_tick16 = 0;
                const uint64_t rescue_no = ++ipc_wake_rescue_count_;
                health::note_recovery();
                if (rescue_no == 1 ||
                    (rescue_no % STRANDED_RESCUE_WARN_EVERY) == 0) {
                    Logger::warn("sched: IPC wake rescued (confirmed) #%lx "
                                 "id=%lx backstop=%u el=%u",
                                 rescue_no, sweep_cand->id,
                                 backstop ? 1u : 0u,
                                 static_cast<unsigned>(sweep_cand_elapsed));
                }
                Scheduler::set_task_ready_locked(*sweep_cand);
                sweep_cand->remaining_ticks = sweep_cand->period_ticks;
                __atomic_store_n(&Scheduler::SwSlots::need_resched(), true,
                                 __ATOMIC_RELEASE);
            }
        }
#endif

        // Accounting, WCET, alarms — common to both paths.  Issue #25 C1:
        // only tasks affine to this CPU (AP-affine tasks are not serviced).
        // Issue #154: executed_ticks is execution time — only the
        // interrupted (running) task is charged.  remaining_ticks,
        // deadline re-arm and alarms stay wall-clock for every affine
        // task (a parked READY task still consumes period and alarms).
        TaskControlBlock *const running = current_task();
        sched_context_tick_scan_locked(current_tick);
        for (auto *task = all_tasks_.first_ptr(); task;
             task = all_tasks_.next_ptr(task)) {
            if (task->magic != TaskControlBlock::TCB_MAGIC)
                continue;
            if (task->state == TaskState::TERMINATED)
                continue;
            if (queue_target(*task) != sched_cpu())
                continue;

            if (task == running) {
                ++task->executed_ticks;
                charge_exec(*task); // issue #21: ns billing, running task only
                // Issue #283: lifetime observed-maximum + exceed log live
                // in the idle_monitor seam (M5: unit-testable); the tick
                // path only invokes it for the running task.
                (void)idle_note_exec_sample(*task);
            }

            if ((task->state == TaskState::RUNNING ||
                 task->state == TaskState::READY) &&
                !(task == running && sched_context_running_holds_sc(task))) {
                uint64_t prev_rem = task->remaining_ticks;
                if (task->remaining_ticks > 0)
                    --task->remaining_ticks;
                if (prev_rem == 0 && task->period_ticks > 0) {
                    task->remaining_ticks = task->period_ticks;
                    // Issue #283: clean-boundary meet accounting lives in
                    // the idle_monitor seam (M5: unit-testable). Caveat:
                    // under CONFIG_DEADLINE_MONITOR_TASK the miss flag is
                    // transient (scan_deadlines sets then clears it in one
                    // pass), so meets there count reloads while misses stay
                    // exact in deadline_miss_count — the ratio still trends
                    // correctly; meets are a monitoring aid, never a
                    // safety invariant.
                    idle_note_period_reload(*task);
                    // Issue #21: new period, fresh budget clock (this
                    // tick was already billed into the old period above).
                    task->exec_period_ns = 0;
                    // Issue #331: stamp the new window phase (the
                    // blocked-branch advance below measures from here).
                    task->exec_window_start_tick = current_tick;
                    // Issue #19: the absolute deadline moved — re-sort a
                    // queued EDF task so dispatch order tracks it.
                    edf_resort(*task);
#if CONFIG_DEADLINE_MISS_DETECTION && !CONFIG_DEADLINE_MONITOR_TASK
                    task->deadline_ticks += task->period_ticks;
                    task->deadline_missed = false;
                    if (task->deadline_ticks > 0) {
                         deadline_list_.insert(*task);
                     }
#if CONFIG_WCET_OVERRUN_DETECTION
                    task->wcet_overrun_fired = false;
#endif
#endif
                }
            }

            // Issue #331: advance the PD_USE window for periodic tasks
            // that are neither RUNNING nor READY (e.g. BLOCKED in
            // sys_receive): their window never reloads above, so
            // exec_period_ns would accumulate lifetime exec and read
            // 100% forever. Observability only — no remaining_ticks /
            // deadline / EDF / queue changes (dispatch frozen).
            if (task->state != TaskState::RUNNING &&
                task->state != TaskState::READY &&
                task->period_ticks > 0 &&
                task->period_ticks != TaskControlBlock::NO_PERIOD) {
                const uint64_t elapsed =
                    current_tick - task->exec_window_start_tick;
                if (elapsed >= task->period_ticks) {
                    // Sample-then-reset (#154 binding): the monotonic-max
                    // WCET seam must see the closing window first.
                    (void)idle_note_exec_sample(*task);
                    task->exec_period_ns = 0;
                    idle_note_period_reload(*task);
                    task->exec_window_start_tick +=
                        (elapsed / task->period_ticks) *
                        task->period_ticks;
                }
            }

#if CONFIG_WCET_OVERRUN_DETECTION
            // Issue #154: a starved READY task must never trip the
            // overrun latch — only execution counts toward WCET.
            if (task == running && task->wcet_ticks > 0 &&
                !task->wcet_overrun_fired &&
                task->executed_ticks > task->wcet_ticks) {
                task->wcet_overrun_fired = true;
                wcet_overrun_handler(task,
                                     task->executed_ticks - task->wcet_ticks);
            }
#endif

            // Issue #546-D: liveness age accounting (derived state only —
            // never consulted by dispatch). One increment+branch per
            // visited task; identical debug/release flow (compiled out
            // at CONFIG_LIVENESS_ACTION == 0).
            if (!is_idle_task(task)) {
                const bool covered_wait =
                    task->state == TaskState::BLOCKED &&
                    !task->sleep_armed && !task->admin_parked &&
                    !task->teardown_claimed_ && !task->teardown_completed_;
                kernel::liveness::note_task_tick(
                    task->id, static_cast<uint8_t>(task->state),
                    task->in_ready_queue_, task->admin_parked,
                    task->sleep_armed, covered_wait);
                if (covered_wait) {
                    // Contention gate for the wait-ceiling WARN: the waiter
                    // itself is BLOCKED (never queued), so a non-empty own
                    // ready queue means other runnable work exists — the
                    // wait outlasted available work and the WARN is earned.
                    // On a fully idle machine the crossing is counted
                    // silently (see note_wait_ceiling).
                    const bool contended =
                        rq_own().peek_highest() != nullptr;
                    (void)kernel::liveness::note_wait_ceiling(task->id,
                                                             contended);
                }
            }

            if (task->alarm_armed) {
                if (task->alarm_ticks > 0)
                    --task->alarm_ticks;
                if (task->alarm_ticks == 0) {
                    task->alarm_armed = false;
                    task->pending_signals |=
                        (1ULL << static_cast<uint64_t>(Signal::SIGALRM));
                    // Issue #278: same lost-wakeup hole as sys_kill — a
                    // wheel-blocked sleeper would sit until wheel expiry.
                    // Sleepers only; set_task_ready is deferral-safe.
                    if (task->state == TaskState::BLOCKED &&
                        task->sleep_armed)
                        Scheduler::set_task_ready_locked(*task);
                }
            }
        }

        // Issue #172: load-average decay (top triplet).  Integer EMA of
        // the per-tick non-idle sample at LOADAVG_SCALE precision (the
        // ×1000 display scale alone truncates every step to zero).
        // Runs under the already-held scheduler_lock_; additive only, no
        // alloc/log.  Tickless windows skip decay (stale, bounded —
        // documented, not incorrect).
        {
            const uint64_t instant =
                (running && !is_idle_task(running)) ? LOADAVG_SCALE : 0;
            // N = ticks per window at CONFIG_TICK_HZ (guard: HZ is a
            // non-zero build constant; windows ordered 1m < 5m < 15m).
            constexpr uint64_t kTicks1m =
                60ULL * static_cast<uint64_t>(CONFIG_TICK_HZ);
            constexpr uint64_t kTicks5m = 5ULL * kTicks1m;
            constexpr uint64_t kTicks15m = 15ULL * kTicks1m;
            loadavg_1min_ =
                loadavg_step(loadavg_1min_, instant, kTicks1m,
                             LOADAVG_SCALE);
            loadavg_5min_ =
                loadavg_step(loadavg_5min_, instant, kTicks5m,
                             LOADAVG_SCALE);
            loadavg_15min_ =
                loadavg_step(loadavg_15min_, instant, kTicks15m,
                             LOADAVG_SCALE);
        }
#if !CONFIG_DEADLINE_MONITOR_TASK
        __atomic_fetch_add(&deadline_detection_integrity, 1, __ATOMIC_RELEASE);
#endif
    } else {
        // Issue #582 §4.4 S2b: the :165 try_lock failed, so the held
        // region above was never entered.  Count a covered instant against
        // a live latched runner here (lock-free-safe double-read + rule
        // core).  In task-context on_tick reentrancy (the caller's own
        // body holds the lock) this also fires harmlessly in production;
        // the R7 resets cover the latch and SCHED+16..19 rows.
        gs::lockpark_service_tick_miss();
    }

    // FIX(sched-race): The deferred-kill flush, sporadic budget management,
    // and zombie reap/flush all mutate scheduler state (ready-queue priority
    // buckets via move_priority, sporadic server state read by
    // effective_priority(), zombie list).  on_tick() normally runs from the
    // timer ISR where IRQs are off, but it is ALSO invoked from task context
    // (tests).  When the scheduler lock was not acquired (a task holds it
    // mid-mutation), these tail sections must not run concurrently with the
    // lock holder.  Gate them on lock_acquired and hold IrqGuard so they are
    // atomic against both nested IRQs and the lock holder's partial writes.
    if (lock_acquired) {
        arch::IrqGuard irq_guard{};

#if defined(CONFIG_SNAPSHOT_CANARY_WATCH)
        // Snapshot-buffer canary watchdog: a stray write into the snapshot
        // region (observed as canary corruption at test ~846 in the `all`
        // suite) is otherwise only detected at the next snapshot_restore —
        // long after the corrupting instruction ran.  Polling here (every
        // tick) narrows the window to one tick and lets us dump the current
        // tick + task at the moment of detection.
        // Gated behind CONFIG_SNAPSHOT_CANARY_WATCH (default off): per-tick
        // reads are unnecessary overhead for normal suites; enable with
        // -DCONFIG_SNAPSHOT_CANARY_WATCH for a targeted corruption run.
        if (kernel::test::snapshot_canary_corrupted()) {
            auto *cc = current_task();
            Logger::raw_write("[SNAP-CANARY] corrupted at tick=");
            Logger::print_dec(current_tick);
            Logger::raw_write(" cur=");
            Logger::print_dec(cc ? cc->id : 0u);
            Logger::raw_write(" st=");
            Logger::print_dec(cc ? static_cast<uint64_t>(cc->state) : 99u);
            Logger::raw_write(" nt=");
            Logger::print_dec(all_tasks_.size());
            Logger::raw_write("\n");
        }
        // Per-tick TCB-magic watchdog (DEBUG): a corrupted current-task TCB is
        // otherwise only caught at the next switch/remove_task.  Detect it
        // here so the corrupting test/tick is attributable.  Skip when
        // all_tasks_ is empty: snapshot_restore() transiently points
        // current_task() at a not-yet-restored TCB with magic==0 while it
        // rewinds the task list (nt==0), which is a false positive.
        if (current_task() && all_tasks_.size() > 0 &&
            current_task()->magic != TaskControlBlock::TCB_MAGIC) {
            Logger::raw_write("[TCB-MAGIC] corrupt current at tick=");
            Logger::print_dec(current_tick);
            Logger::raw_write(" ptr=0x");
            Logger::print_hex(reinterpret_cast<uint64_t>(current_task()));
            Logger::raw_write(" magic=0x");
            Logger::print_hex(current_task()->magic);
            Logger::raw_write(" nt=");
            Logger::print_dec(all_tasks_.size());
            Logger::raw_write("\n");
        }
#endif

        // Issue #92 canary relocation: sample the current user task's segment
        // canaries on a bounded tick cadence (CONFIG_CANARY_SAMPLE_TICKS).
        // Catches corruption for FAST-only tasks that never hit a FULL syscall.
        // Pure reads; test-mode latch; production panic.  This runs inside the
        // scheduler_lock_ + IrqGuard window of on_tick, exactly like the
        // snapshot/TCB-magic watchdogs above.
#if CONFIG_CANARY_GUARD
        {
            auto *cc = current_task();
            if (cc && cc->is_user_ &&
                cc->magic == TaskControlBlock::TCB_MAGIC &&
                (current_tick & (CONFIG_CANARY_SAMPLE_TICKS - 1)) == 0) {
                canary_check_in_scheduler_hooks(cc, 0);
            }
        }
#endif

        // Issue #107: external-pager fault watchdog — expire overdue delegated
        // faults (per-fault fail-closed, registration KEPT, VA poison latch).
        // Runs inside the scheduler_lock_ + IrqGuard window; records mid-map
        // (map_in_progress) are deferred this tick.
        kernel::ipc::PagerRegistry::watchdog_scan(current_tick);

        // Issue #41: per-task software watchdog expiry scan — single
        // bounded pass, disarmed/generation-mismatched tasks skipped.
        // Runs lock-free after the dispatch window closes (issue #369 T2a:
        // convicted — no lock held here; the scan loop itself takes no
        // locks, though KILL arms reach wake_waiting_parent -> set_task_ready
        // downstream with nothing held); KILL defers via defer_kill, never
        // inline.
        scan_watchdogs_locked(current_tick);

        if (s_deferred_kill_count > 0)
            Scheduler::process_deferred_kills();

        // Sporadic Server budget management.  Issue #25 C1: only tasks
        // affine here (AP-affine sporadic tasks are not serviced).
        {
        auto *cur = current_task();
        uint64_t found = 0;
        for (auto *t = all_tasks_.first_ptr(); t; t = all_tasks_.next_ptr(t)) {
            if (found >= sporadic_task_count_)
                break;
            if (t->magic != TaskControlBlock::TCB_MAGIC)
                continue;
            if (queue_target(*t) != sched_cpu())
                continue;
            if (t->get_sporadic_server()) {
                found++;
                if (reinterpret_cast<uint64_t>(t->get_sporadic_server()) ==
                    0xFFFFFFFFFFFFFFFFULL) {
                    Logger::raw_write("[BUG] on_tick: sporadic_server=-1\n");
                    continue;
                }
// FIX(ss-race): is_poisoned_block checks for a freed TCB whose
                // sporadic_server field has been poisoned (0xDDDD...) by the
                // MemPool free path.  During daemon teardown the sporadic server
                // object may be destroyed while a terminated task still has a
                // stale pointer.  Without this guard the subsequent
                // process_replenishments() call would dereference freed memory.
                // This check is safe because no active task has a valid pointer
                // that matches the poison pattern — the poison value is chosen
                // to be outside any valid allocation.
                if (is_poisoned_block(t->get_sporadic_server())) {
                    continue;
                }
                // Ownership contract: the getter returns the O(1) read-cache;
                // teardown is serialized against on_tick by scheduler_lock_,
                // and effective_priority() guards the pointer with
                // is_poisoned_block() + the canonical-address check, so no
                // ScopedRef is needed on this hot path (it would add two
                // atomics per sporadic task per tick, perturbing the
                // timing-sensitive H2 race — ROADMAP §v0.3.9).
                task::SporadicServer *ss = t->get_sporadic_server();
                // FIX(rms-o1): Effective priority may change after replenishment
                // (e.g. budget restored → sporadic server priority rises).
                // The O(1) queue does not re-derive position from tcb.priority,
                // so we MUST call move_priority explicitly.  Skipping this leaves
                // the task at its depleted (lower) bucket, starving it until the
                // next reschedule, which may never come if the task is blocked.
                // Skip when t == cur — the current task is not in the ready
                // queue and move_priority on a non-enqueued task is undefined.
                {
                    uint64_t old_eff = effective_priority(t);
                    ss->process_replenishments(current_tick);
                    uint64_t new_eff = effective_priority(t);
                    // Issue #19: route through Scheduler::move_priority so
                    // EDF-queued tasks re-sort instead of bitmap-moving.
                    if (old_eff != new_eff && t != cur)
                        Scheduler::move_priority(*t, old_eff, new_eff);
                }
                if (t == cur && ss->is_active()) {
                    if (!ss->consume(current_tick)) {
#if CONFIG_SPORADIC_SERVER_EXHAUSTION_IS_DEADLINE
                        if (!t->deadline_missed) {
                            t->ss_state_on_deadline_miss =
                                static_cast<uint8_t>(ss->state());
                            t->ss_budget_on_deadline_miss =
                                ss->remaining_budget();
                            t->deadline_missed = true;
                            ++t->deadline_miss_count;
                            deadline_miss_handler(*t, 0);
                        }
#endif
                        uint64_t rsp{};
                        rsp = current_sp();
                        uint64_t base =
                            reinterpret_cast<uint64_t>(cur->kernel_stack);
                        if (cur->kernel_stack && cur->kernel_stack_top &&
                            rsp >= base && rsp < cur->kernel_stack_top) {
                            Scheduler::reschedule();
                        }
                    }
                }
            }
        }
    }

    static constinit uint64_t tick_counter = 0;
    ++tick_counter;
    // Harness owns lifecycle (see harness_owns_lifecycle): the reaper must
    // not race test ScopeGuards (double-free UAF otherwise).  Deferring to
    // snapshot_restore is safe: test tasks are short-lived and few.
        if (tick_counter % 100 == 0) {
            if (!harness_owns_lifecycle())
                reap_orphans();
            // ZombieList watchdog: force-flush ONLY when the zombie list has
            // outgrown the starvation limit (idle hasn't kept up).  Gating on
            // zcount > LIMIT keeps small zombie populations (e.g. 1-2 test
            // tasks still referenced by a test ScopeGuard) alive until the
            // post-test snapshot_restore drains them — flushing them early
            // frees the TCB while the ScopeGuard still holds the pointer,
            // producing a use-after-free (magic corruption) in tests like
            // preemption_under_syscall.
            uint64_t zcount = __atomic_load_n(&zombie_count_, __ATOMIC_RELAXED);
            if (zcount > CONFIG_ZOMBIE_STARVATION_LIMIT) {
                flush_zombies(CONFIG_ZOMBIE_STARVATION_LIMIT / 2);
            }
            // Issue #191 (INV-S1) + #476 S1: the tick tail never runs
            // restart_stale_daemons (compose/rebind/PMM/cap/blocking IPC is
            // task context only).  With the supervisor live, preserve the
            // lock-free Notify poke; otherwise issue the lock-free deferred
            // request flag + safe init-task Notify, drained by the init/
            // reaper task in task context.
            if (!kernel::supervisor::owns_restart()) {
                daemon::request_deferred_restart();
            } else {
                // Backstop cadence (100 ticks, legacy-poll parity): the
                // poke only re-covers a lost death pulse or a
                // never-spawned entry — the death pulse itself wakes the
                // supervisor immediately, so Q4 observability does not
                // depend on this cadence. Matching the legacy envelope
                // keeps supervisor-driven heals out of the synchronous
                // windows the M1 exact-count tests assert (their direct
                // restart_stale_daemons() call wins deterministically,
                // as it did when the tick poll ran here).
                kernel::supervisor::service_pending();
            }
        }
    }  // end: gated tail sections (gated on lock_acquired && IrqGuard;
       // NOTE (issue #369 T2a): gated on the *bool*, but the adopted
       // scheduler_lock_ scope already closed above — the tail runs
       // lock-free (takes no scheduler/zombie/wake locks itself).

    // Harness owns lifecycle (see harness_owns_lifecycle): tests drive
    // balancer_tick() directly so placement asserts stay deterministic.
    static constinit uint64_t balancer_cadence = 0;
    ++balancer_cadence;
    if (!harness_owns_lifecycle() &&
        (balancer_cadence % BALANCER_TICK_PERIOD) == 0) {
        balancer_tick();
    }
    static constinit uint64_t edf_audit_cadence = 0;
    ++edf_audit_cadence;
    if ((edf_audit_cadence % EDF_MEMBERSHIP_AUDIT_PERIOD) == 0) {
        edf_membership_audit();
    }

    // Issue #158: quarantine timeout poll (BSP tick; internally
    // try-locked + bounded, safe to call every tick; no-op when empty).
    TlbShootdown::on_tick(arch::Timer::ticks());

    // Issue #575 (INV-2): R-MEM supervisor poke service — lock-free tail
    // (no scheduler lock is held here; the Notify poke reaches
    // set_task_ready, so it must never run under scheduler_lock_).
    kernel::mem_pressure::service_pending();
    // (Issue #191 poke lives in the %100 gated block above, as the
    // else-branch of the restart gate — same lock-free tail discipline.)

    // Issue #582 §4.4 S2: tick service point — immediately before the
    // RMS call below (same tick => same-tick dispatch after the clear).
    // The pre-RMS core runs rules 1-2, then rule 3 (clear + stash for the
    // post-RMS confirm) when deliverable, else rules 4/5/6.  All actions
    // are lock-free-safe (atomics + re-validated reads).
    gs::lockpark_service_tick_pre();
    rate_monotonic_schedule();
    gs::lockpark_service_tick_post();

    // M2 §6.2 item 6: TSC-domain tick watchdog notes every completed BSP
    // tick.  Lock-free snapshot (atomics only); a no-op until calibrated.
    kernel::tick_watchdog::note_tick();
}

// ---------------------------------------------------------------------------
// Rate-monotonic schedule / reschedule
// ---------------------------------------------------------------------------

void Scheduler::rate_monotonic_schedule() noexcept {
#if defined(CONFIG_DEBUG)
    __atomic_fetch_add(&g_diag_rms_count, 1ULL, __ATOMIC_RELAXED);
#endif
    // Issue #26: RMS never raises TPR itself.  It tolerates preemption
    // only from strictly higher classes (the tick at 0xE0 is above every
    // raised class, INV-TPR5); the try_lock + skip discipline below is
    // unchanged by TPR state.
    if (all_tasks_.size() <= 1)
        return;

    if (!scheduler_lock_.try_lock())
        return;
    SchedulerLockGuard guard(scheduler_lock_, adopt_lock);

    auto *current = current_task();
    if (!current || current->magic != TaskControlBlock::TCB_MAGIC)
        return;

    // Issue #225: debugger deferred-stop park. Runs inside the normal
    // tick decision (lock held) so the battle-tested pick/switch flow
    // below handles the parked task (including empty-queue/idle) exactly
    // like any blocking path — no bespoke ISR switch dance (whose
    // reschedule() arm can legitimately decide there is nothing to
    // switch to yet, stranding a BLOCKED-marked task on CPU). The stop
    // is taken only at a user-mode boundary: stop requested + RUNNING +
    // recorded interrupted PC below the user limit (nested ticks record
    // kernel PCs and skip for a later tick). Consumes the request; marks
    // has_utrap_frame (the tick wrote the U-frame slot). The park is
    // notified via debug_note_requested_park (event + poke, mirroring
    // the trap path): without it a pre-fetch park strands the target —
    // the debugger never learns the stop and sel2 polls empty forever
    // (issue #295). Detached tasks (id 0) never park: nobody could
    // resume them.
    {
        uint64_t cpu = sched_cpu();
        uint64_t tick_pc = (cpu < CONFIG_MAX_CPUS)
                               ? __atomic_load_n(&debug_tick_pc_[cpu],
                                                 __ATOMIC_RELAXED)
                               : CONFIG_USER_SPACE_LIMIT;
        if (cpu < CONFIG_MAX_CPUS &&
            __atomic_load_n(&current->debug_stop_requested,
                            __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&current->debugger_id, __ATOMIC_ACQUIRE) !=
                0 &&
            current->state == TaskState::RUNNING &&
            tick_pc < CONFIG_USER_SPACE_LIMIT) {
            __atomic_store_n(&current->debug_stop_requested, false,
                             __ATOMIC_RELEASE);
            __atomic_store_n(&current->debug_parked, true, __ATOMIC_RELEASE);
            __atomic_store_n(&current->has_utrap_frame, true, __ATOMIC_RELEASE);
            current->state = TaskState::BLOCKED;
            Scheduler::note_block_transition("tick_debug_park", current);
            dequeue_ready(*current);
            kernel::debug::debug_note_requested_park(*current, tick_pc);
        }
    }
    // F4 admin deferred stop (issue #557, INV-ADM-9): same position and
    // preconditions shape as the #225 debugger block above (own CPU,
    // user-mode boundary).  Consumes admin_stop_requested and parks the
    // RUNNING target via the shared park tail (watchdog screened,
    // deadline node removed).  The debugger keeps precedence: a
    // debug-parked target is refused here (suspend refused it at the
    // edge, and debug_park_stop refuses a latched target).
    {
        uint64_t cpu = sched_cpu();
        uint64_t tick_pc = (cpu < CONFIG_MAX_CPUS)
                               ? __atomic_load_n(&debug_tick_pc_[cpu],
                                                 __ATOMIC_RELAXED)
                               : CONFIG_USER_SPACE_LIMIT;
        if (cpu < CONFIG_MAX_CPUS) {
            Scheduler::admin_consume_deferred_stop(*current, tick_pc);
        }
    }

#if CONFIG_CANARY_GUARD
    // v0.4.0 MP-3: per-tick kernel-stack canary check.  Pure read under the
    // scheduler lock; catches a corrupted stack base within one tick.  This
    // per-tick probe also serves as the documented H2-residual timing mask
    // (docs/_archive/ipc_blocking-analysis.md §H2: a single per-tick
    // instruction changed the boot interleaving and masked the residual
    // 25/25 runs).
    if (!canary_verify_kernel_stack(current)) {
        kernel::Logger::fatal(
            "CANARY TRIP (kernel stack, tick): task '%s' id=%u top=0x%lx",
            current->name, current->id,
            current->kernel_stack_top);
        panic("kernel-stack canary violated");
    }
#endif

    // BUGS.md#021: during the test cycle, do NOT preemptively switch away from
    // the harness (init_task, PID 1) while it is RUNNING.  The harness runs the
    // synchronous test bodies; being preempted by lower-priority test tasks
    // orphans it ... (see full comment in original).
    bool harness_nonpreempt =
        (is_test_active() && harness_task_ptr_ != nullptr &&
         current == harness_task_ptr_ &&
         current->state == TaskState::RUNNING);
    // Issue #19: EDF urgency overrides harness protection (same
    // switch_to_task machinery as priority preemption — the harness is
    // requeued to the bitmap and resumes when the EDF queue drains).
    // Without this, an EDF-ready task never preempts a spinning harness
    // once need_resched is clear (bitmap is blind to the EDF queue).
    if (harness_nonpreempt &&
        !__atomic_load_n(&Scheduler::SwSlots::need_resched(), __ATOMIC_ACQUIRE) &&
        edf_preempt_candidate() == nullptr &&
        !Scheduler::edf_yield_release_armed()) {
        uint64_t cur_prio = effective_priority(current);
        uint64_t highest_ready = rq_own().highest_ready_priority();
        if (highest_ready < cur_prio)
            return;
    }

    // Clear any pending deferred switch.  State symmetry: switch_to_task()
    // set the preempted current READY + enqueued it (and the target RUNNING);
    // clearing the arm without applying it must undo BOTH, or the
    // physically-running harness stays READY+queued (INV-4) and next_task()
    // skips it, falling through to idle (H2 residual hang).  This mirrors the
    // drop_arm restore in scheduler_validate_pending_switch (CLR-MISC).
    if (__atomic_load_n(&Scheduler::SwSlots::save_rsp_to(), __ATOMIC_ACQUIRE) != 0) {
        uint64_t armed = __atomic_load_n(&Scheduler::SwSlots::next_task_id(),
                                         __ATOMIC_RELAXED);
        H2_REC(H2_EV_CLR_RMS, armed, 0, 0);
        // Issue #718 INV-CLR-1: the single runtime clear path (save-first
        // fail-closed order, generation bump last, IRQ-guarded internally).
        sched_switch::clear_pending_switch_atoms(Scheduler::SwSlots::this_cpu());
        restore_preempted_current(current, armed);
    }

    // Issue #598: victim-keyed starvation-breaker.  Strict RMS above starves
    // every lower level forever when the top READY level never drains
    // (convicted: two prio-11 never-blocking spinners alternate and the
    // prio-10 harness gets zero CPU over 3001 ticks; then #598: a periodic
    // prio-20 waker with READY window < 20 ticks made 20 identical tops
    // unreachable, so the old top-identity counter sawtoothed 2→5 and never
    // fired, and the old highest-below pick spent the slot on the
    // non-starved prio-11 band).  The observation is keyed to the victim
    // band, not the top level: reset only when NO ready level exists
    // strictly below the current highest ready level (nothing can be
    // denied); otherwise increment, independent of top identity, so a
    // transient upper-level waker can neither reset the count nor divert
    // the forced pick.  A newly-appearing victim inherits starve_ticks_
    // from its predecessor and may fire after only a few ticks of its own
    // waiting — fail direction is strictly early relief (same 1-in-20
    // ceiling, no priority/order mutation), never later denial; do NOT
    // "fix" this into a reset-on-victim-change, which would reintroduce
    // top-identity-style timing sensitivity through the back door.
    // Counter-only (task priorities are never mutated: PI/admission
    // untouched); O(1) bitmap ops; identical debug/release flow; EDF keeps
    // precedence (next_task checks EDF first, and the breaker only overrides
    // a strict bitmap pick, never an EDF one — see below).  Worst-case
    // interference is one forced tick per N = 20 denied ticks
    // (docs/specs/scheduler.md).
    TaskControlBlock *breaker_next = nullptr;
    {
        uint64_t cpu = sched_cpu() % CONFIG_MAX_CPUS;
        uint64_t top = rq_own().highest_ready_priority();
        uint64_t victim = rq_own().bitmap().lowest_starvable_below(top);
        // Issue #667 INV-EDF-4: EDF denial relief shares the single 1-in-20
        // budget with the bitmap breaker. No bitmap victim + no strict
        // preemption + a releasable EDF head means an EDF task is denied by
        // deadline order, not by contention: count the denial; at the shared
        // bound force one dispatch of the head. Any other outcome resets the
        // denial count (fail-closed: no stale accumulation across windows).
        TaskControlBlock *edf_relief = nullptr;
        if (victim == PriorityMap::STARVABLE_NONE &&
            edf_preempt_candidate() == nullptr) {
            edf_relief = sched_queue::edf_release_candidate();
        }
        if (edf_relief == nullptr) {
            edf_deny_ticks_[cpu] = 0;
        }
        if (victim == PriorityMap::STARVABLE_NONE) {
            starve_level_[cpu] = PriorityMap::STARVABLE_NONE;
            starve_ticks_[cpu] = 0;
            if (edf_relief != nullptr &&
                ++edf_deny_ticks_[cpu] >= kEdfReliefDenyTicks) {
                sched_queue::edf_remove(*edf_relief, sched_cpu());
                breaker_next = edf_relief;
                kernel::liveness::note_edf_relief_fire();
                edf_deny_ticks_[cpu] = 0;
            }
        } else {
            starve_level_[cpu] = victim;
            ++starve_ticks_[cpu];
        }
        if (starve_ticks_[cpu] >= kStarvationBreakerTicks) {
            // R-RELIEF (issue #546-D): single shared forced-dispatch
            // budget — one forced dispatch per 20 denied ticks TOTAL
            // across the plain victim pick and the EDF relief pick.
            // The EDF candidate no longer stands the window down: at
            // expiry with an EDF candidate strictly above the victim
            // band, the forced pick targets the victim band (counted);
            // otherwise status quo applies (counted as deferred). With
            // no EDF candidate the existing victim pick is unchanged.
            // edf_preempt_candidate() is safe here: next_task()
            // evaluates it in this same lock/IRQ context.
            auto *edf_next = edf_preempt_candidate();
            if (edf_next != nullptr) {
                if (effective_priority(edf_next) > victim) {
                    breaker_next = next_task_below(top);
                    if (breaker_next != nullptr) {
                        kernel::liveness::note_relief_fire();
                    } else {
                        kernel::liveness::note_relief_deferred();
                    }
                } else {
                    kernel::liveness::note_relief_deferred();
                }
            } else {
                breaker_next = next_task_below(top);
                if (breaker_next != nullptr) {
                    kernel::liveness::note_breaker_fire();
                }
            }
            starve_level_[cpu] = PriorityMap::STARVABLE_NONE;
            starve_ticks_[cpu] = 0;
        }
    }
    auto *next = breaker_next ? breaker_next : next_task();
#if defined(CONFIG_DEBUG_IPC_SCHED)
    if (all_tasks_.size() == 7) {
        auto *r6 = Scheduler::find_task(6);
        IPC_SCHED_TRACE("[RMS]", "cur=", current->id, "next=",
                        next ? next->id : 0u, "t6=",
                        r6 ? (uint64_t)r6->state : 9u, "q6=",
                        r6 ? (uint64_t)r6->in_ready_queue_ : 9u);
    }
#endif
    // Defense-in-depth (H2 residual): never iretq the physically-running test
    // harness into the idle loop.  If the harness were left READY (INV-4) and
    // skipped by next_task(), the guard below would fall through to idle and
    // strand it; the harness must continue as the current task instead.  The
    // state-restore symmetry in the CLR paths above keeps it RUNNING, so this
    // is belt-and-braces for any residual path that still leaves it READY.
    bool harness_current =
        (is_test_active() && harness_task_ptr_ != nullptr &&
         current == harness_task_ptr_);
    if (next && next != current &&
        !(next == own_idle() &&
          (current->state == TaskState::RUNNING || harness_current))) {
        switch_to_task(current, *next, nullptr);
    }

    __atomic_store_n(&Scheduler::SwSlots::need_resched(), false, __ATOMIC_RELEASE);
    // Issue #667 INV-EDF-3: the yield-release latch never survives the tick
    // that armed it — consume-or-clear unconditionally (a lost wake keeps
    // no stale arm for the next tick).
    edf_yield_release_[sched_cpu() % CONFIG_MAX_CPUS] = 0;
}

namespace {
// F1 (#545 wedge hunt, INV-4a): reschedule() park gate + park body.
// reschedule() only arms the deferred switch and returns; a caller that
// marked itself BLOCKED keeps executing until the tick switches it.  Any
// lock taken in that zombie window strands permanently when the tick-tail
// direct switch (which has no INV-C1 check) preempts mid-critical-section
// — nobody will reschedule the stranded task back.  The park closes the
// window: a BLOCKED caller hlt-waits (the timer wakes every tick) until
// dispatched instead of running on while BLOCKED+dequeued.

#if defined(CONFIG_DEBUG)
uint64_t g_resched_park_entries = 0;
uint64_t g_resched_park_wakeups = 0;
// F1 follow-up (#545): gate-denial telemetry.  A BLOCKED caller that is
// denied the park runs on while BLOCKED (status quo ante) — the zombie
// window.  The bitmap records WHICH gate condition denied the last
// BLOCKED caller (bit N = condition N failed), so the exhaustion dump
// can tell a parked waiter from a zombie waiter apart.
uint64_t g_resched_park_denied_count = 0;
uint64_t g_resched_park_denied_why = 0;
// Issue #582 §4.8: BLOCKED reschedule() calls observed holding
// scheduler_lock_ (DEBUG-only log+count, never a panic, no control-flow
// divergence between builds).
uint64_t g_resched_lock_blocked_count = 0;
#endif

// CPU-local gate: no scheduler state, safe to call before the arm.
uint64_t resched_park_gate_base(bool entry_if) noexcept {
    uint64_t why = 0;
    if (CONFIG_RESCHED_PARK_ON_BLOCKED == 0)
        why |= 1ULL << 0;
    if (CONFIG_TICK_HZ == 0)
        why |= 1ULL << 1;
    // #578 test-context waiver: evaluated pre-guard (the arm below takes an
    // IrqGuard, so gate_task can no longer observe the entry depth). The
    // waiver excuses bit 2 (harness-phantom depth) for a marked task under
    // an armed seam — every other bit, and gate_task's task checks
    // (harness/impersonation denials intact), still applies. Bit 4 carries
    // the #583 production IF==1 carve-out via the shared predicate
    // (`arch::isr_context_park_denied`): a stale/rv64 nesting denies only
    // while IF==0 — IF==1 proves task context (INV-MK-4) and is the same
    // proof the lock-park predicate consumes. See park_ctx_waivable() for
    // the full conjunction.
    auto *gate_task_cur = Scheduler::current_task();
    const bool waived =
        gate_task_cur != nullptr &&
        gate_task_cur->magic == TaskControlBlock::TCB_MAGIC &&
        test::park_ctx_waivable(*gate_task_cur);
    if (arch::irq_guard_depth_own() != 0 && !waived)
        why |= 1ULL << 2;
    if (sync::spinlock_held_by_current_count() != 0)
        why |= 1ULL << 3;
    // #583: shared IsrContext predicate — entry_if is the single pre-guard
    // sample (never re-read). `&& !waived` is now redundant (the waiver
    // requires IF==1, which already clears the predicate) but retained so
    // bit 4's fail-closed direction does not couple to the seam's
    // internal conjuncts.
    if (arch::isr_context_park_denied(entry_if) && !waived)
        why |= 1ULL << 4;
    if (!entry_if && !arch::in_syscall_trap_level())
        why |= 1ULL << 5;
    if (why != 0)
        return why;
    return 0;
}

// Task gate: scheduler state, call only inside the arm's IrqGuard
// (IRQ-off makes the size/current reads stable for the decision).
// Denials of a BLOCKED caller are tallied (DEBUG) with the failing
// condition, so the exhaustion dump can tell a parked waiter from a
// zombie waiter that was denied the park.
bool resched_park_gate_task(TaskControlBlock *cur,
                            uint64_t base_why) noexcept {
    uint64_t why = base_why;
    if (cur == nullptr || cur->magic != TaskControlBlock::TCB_MAGIC)
        why |= 1ULL << 9;
    else {
        if (Scheduler::all_tasks().size() <= 1)
            why |= 1ULL << 10;
        if (Scheduler::is_idle_task(cur))
            why |= 1ULL << 11;
        if (Scheduler::is_test_active() &&
            Scheduler::get_harness_task() != nullptr &&
            cur == Scheduler::get_harness_task())
            why |= 1ULL << 12;
        if (Scheduler::is_test_active()) {
            // Impersonation guard: a ScopedCurrentTask runs on the
            // harness stack — its RSP is outside the impersonated TCB's
            // kernel stack.
            const uint64_t sp = current_sp();
            if (sp < reinterpret_cast<uint64_t>(cur->kernel_stack) ||
                sp >= cur->kernel_stack_top)
                why |= 1ULL << 13;
        }
    }
    if (why != 0) {
#if defined(CONFIG_DEBUG)
        if (cur != nullptr && cur->state == TaskState::BLOCKED) {
            __atomic_fetch_add(&g_resched_park_denied_count, 1,
                               __ATOMIC_RELAXED);
            __atomic_store_n(&g_resched_park_denied_why, why,
                             __ATOMIC_RELAXED);
        }
#endif
        return false;
    }
    if (cur->state != TaskState::BLOCKED)
        return false; // RUNNING/READY callers return immediately (C1).
    return true;
}
} // namespace (gate helpers above; park body below needs kernel scope)

// Halt until dispatched (woken).  Never touches task state, the ready
// queue, or any lock: wake bookkeeping stays 100% with the waker and
// the dispatch path.  Bounded by the tick: every hlt exits on the next
// timer interrupt, and a wake delivered inside an ISR is consumed before
// the next hlt (no lost wake, no spin-out).
// Issue #582: at kernel:: scope (not anonymous) so the S1 release hook
// below — which must have external linkage per its scheduler.hpp
// declaration — can park through it.
void resched_park_until_dispatched(TaskControlBlock &t,
                                   bool entry_if,
                                   uint8_t park_why = 0) noexcept {
#if defined(CONFIG_DEBUG_IPC_SCHED)
    IPC_SCHED_TRACE("[RPARK]", "id=", t.id);
#endif
#if defined(CONFIG_DEBUG)
    __atomic_fetch_add(&g_resched_park_entries, 1, __ATOMIC_RELAXED);
    // #578 seam accounting. A marked task parking under an armed seam is
    // the expected waiver (waive count). A park under an open window by
    // an UNMARKED task falsifies the per-TCB narrowing (OQ3) — count it
    // (the park itself stays correct; the counter is the tripwire and
    // must stay 0).
    if (test::park_ctx_waivable(t))
        gs::note_park_test_ctx_waive();
    else if (!t.park_test_member && test::park_ctx_window_open())
        gs::note_park_test_ctx_unexpected();
#endif
    // Issue #546-A W-4: sti/hlt loop below intentionally manipulates IF;
    // declare it so the IRQ contract verifies scope restore. Function
    // scope (not loop scope): the dtor runs after the entry_if restore
    // below, so the triple verifies against the restored state.
    irq_contract::DeclaredWaitScope park_scope("tick:resched_park");
    // #647 Phase-2: resched-park enter witness (arg0 = state, flags =
    // caller-computed gate class; no recompute here).
    park_trace_record(ParkTraceKind::ReschedParkEnter, t,
                      static_cast<uint64_t>(t.state), park_why);
    uint8_t park_exit_why = 0;
    for (;;) {
        if (t.state != TaskState::BLOCKED)
            break; // Woken (possibly after dispatches): return to caller.
        if (Scheduler::current_task() != &t) {
            park_exit_why = 1;
            break; // No longer the runner: someone else proceeds.
        }
        if (t.magic != TaskControlBlock::TCB_MAGIC) {
            park_exit_why = 2;
            break; // Fail-closed: TCB recycled under us.
        }
        arch::sti();
        arch::hlt();
        arch::cli();
        // #647 Phase-2: hlt-iteration witness (after cli, never
        // between sti and hlt — INV-P5).
        park_trace_hlt_iter();
    }
    // #647 Phase-2: resched-park exit witness (flags = exit reason).
    park_trace_record(ParkTraceKind::ReschedParkExit, t,
                      static_cast<uint64_t>(t.state), park_exit_why);
#if defined(CONFIG_DEBUG)
    __atomic_fetch_add(&g_resched_park_wakeups, 1, __ATOMIC_RELAXED);
#endif
    tick_watchdog::checkpoint("resched_park_resume");
    if (entry_if)
        arch::sti();
    else
        arch::cli();
}

// Issue #582 §4.4 S1: release-hook park service.  Called from
// SchedulerLockGuard's dtor/unlock AFTER lock_.unlock(), only when the
// decremented depth reached 0.  Runs the gs rule core; on ParkCurrent
// the current task (re-validated inside) parks in place via the same
// body reschedule() uses.  Every other outcome retains or clears the
// latch for the tick — the hook never spins, never takes a lock.
void scheduler_park_service_latch() noexcept {
    if (gs::lockpark_service_hook() != gs::LockParkAction::ParkCurrent)
        return;
    auto *cur = Scheduler::current_task();
    if (cur == nullptr || cur->magic != TaskControlBlock::TCB_MAGIC)
        return;
    resched_park_until_dispatched(*cur, arch::interrupts_enabled(), 0);
}

void Scheduler::note_block_transition(const char *site,
                                       TaskControlBlock *target) noexcept {
    // Actor derived from the target pointer (INV-BLK-2): SELF when the
    // store hit the current task, FOREIGN otherwise. Runs in the same
    // non-preemptible region as the store by caller contract.
    const bool self =
        target != nullptr && target == current_task();
    irq_contract::check_block_store(site, target, self);
}

void Scheduler::reschedule() noexcept {
#if CONFIG_IRQ_CONTRACT_ASSERT != 0
    // M2 §6.2 item 2 (INV-C1): no tracked spinlock may be held across
    // reschedule() or a BLOCKED transition.  Owner-id matched: a task
    // preempted on this CPU while holding a lock is legal (its waiter
    // continues after the ISR); only the calling context's own holdings
    // trip this.  Boundary: only order-table locks are visible here.
    // scheduler_lock_ takes use the separate per-CPU depth counter with
    // their own no-reentrant-take ENSUREs (issue #369 T2b) — including the
    // on_tick adopted-guard path, which legitimately calls reschedule()
    // with scheduler_lock_ held and must not trip this check.
    // Lock-free check (per-CPU depth reads only) — safe at entry.
    // Issue #546-A: de-gated from CONFIG_DEBUG — identical policy in
    // both builds (log-only at 1, panic at 2); release no longer no-ops.
    if (!sync::spinlock_contract_check_clean("reschedule")) {
#if CONFIG_IRQ_CONTRACT_ASSERT >= 2
        panic("sched: spinlock held across reschedule()");
#else
        // SCHED +15: uncatalogued (SCHED has no catalog array; follows the
        // +1/+14 precedent) — WARN-severity per default_severity_for.
        log::dmesg_push_sev(log::ErrorSubsystem::SCHED,
                            log::kDmesgBase_SCHED + 15, log::LogSeverity::WARN,
                            "lock held across reschedule",
                            current_task() ? current_task()->id : 0);
        kernel::Logger::warn("sched: spinlock held across reschedule");
#endif
    }
#endif
#if defined(CONFIG_DEBUG)
    // Issue #582 §4.8: a BLOCKED caller holding scheduler_lock_ across
    // reschedule() is the SelfLock latch class (INV-PARK-2).  Log-only
    // (SCHED+16) + count — no panic, no control-flow divergence between
    // builds.  The latch + release-hook/tick service below owns the fix.
    if (scheduler_lock_depth_own() != 0) {
        if (auto *diag_cur = current_task();
            diag_cur != nullptr &&
            diag_cur->magic == TaskControlBlock::TCB_MAGIC &&
            diag_cur->state == TaskState::BLOCKED) {
            __atomic_fetch_add(&g_resched_lock_blocked_count, 1ULL,
                               __ATOMIC_RELAXED);
            log::dmesg_push_sev(log::ErrorSubsystem::SCHED,
                                log::kDmesgBase_SCHED + 16,
                                log::LogSeverity::WARN,
                                "sched: BLOCKED reschedule under lock",
                                diag_cur->id);
            kernel::Logger::warn(
                "sched: BLOCKED reschedule under scheduler_lock_ id=%lu",
                diag_cur->id);
        }
    }
#endif
    // F1 (#545 wedge hunt, INV-4a): capture the IRQ state and the park
    // gate BEFORE the arm.  The arm below only publishes the deferred
    // switch and returns; a BLOCKED caller would otherwise keep running
    // while BLOCKED+dequeued (any lock it takes then strands on the
    // tick-tail switch, which has no INV-C1 check).  The park (after the
    // arm's guard closes) hlt-waits until dispatched instead.
    const bool resched_entry_if = arch::interrupts_enabled();
    const uint64_t resched_base_why =
        resched_park_gate_base(resched_entry_if);
    TaskControlBlock *resched_park_candidate = nullptr;
    // do/while(0): the arm's early exits below break to the park gate
    // instead of returning — a BLOCKED caller must park even when there
    // is no better task to switch to (running on while BLOCKED is the
    // F1 bug).  Pre-candidate breaks leave the candidate null (no park).
    do {
    // Single-core UP: read-only ready-queue peek needs only IRQ-safety,
    // not the full scheduler_lock_ (issue #369 T4b: it is IF=0 — not a
    // held lock — that prevents the timer ISR from running at all here,
    // so its try_lock() in rate_monotonic_schedule() never even fires;
    // without this guard an ISR tick between the peek below and the
    // switch_to_task() call could dispatch a different task first,
    // stranding this reschedule's pick for a tick (latency, not
    // corruption — the generation re-verify still orders the applies).
    // Lock-free by design: the ipc_blocking harness spins in
    // `while (state != TERMINATED) reschedule();` — a blocking take here
    // would self-deadlock any holder (see T2b no-reentrant-take rule).
    arch::IrqGuard irq_guard{};

    if (all_tasks_.size() <= 1)
        break;

    auto *current = current_task();
    if (!current || current->magic != TaskControlBlock::TCB_MAGIC)
        break;

    // INV-4a candidate: validated while the guard above keeps the
    // scheduler state stable.  The "nothing to arm" breaks below keep
    // the candidate — a BLOCKED caller must park even when there is no
    // better task to switch to (running on while BLOCKED is the bug).
    if (resched_park_gate_task(current, resched_base_why))
        resched_park_candidate = current;

    // Peek the highest-priority ready task.  We do NOT dequeue here —
    // the switch is deferred (INV-4) and the actual dequeue happens in
    // rate_monotonic_schedule() -> next_task() on the next timer tick.
    auto *next = rq_own().peek_highest();
    // Issue #19: an EDF arrival preempts even when the bitmap peek shows
    // nothing better — the bitmap cannot see the EDF queue.  Arm
    // unconditionally: bitmap-head early returns below (idle/non-READY
    // head) must never swallow EDF urgency.  A spurious arm is harmless —
    // next_task() re-validates on the tick.
    bool edf_preempt = (edf_preempt_candidate() != nullptr);
#if defined(CONFIG_DEBUG_IPC_SCHED)
    {
        IPC_SCHED_TRACE("[RS]", "cur=", current->id, "next=",
                        next ? next->id : 0u, "hi=",
                        (uint64_t)rq_own().highest_ready_priority(),
                        "nt=", (uint64_t)all_tasks_.size());
    }
#endif
    if (edf_preempt) {
        __atomic_store_n(&Scheduler::SwSlots::need_resched(), true,
                         __ATOMIC_RELEASE);
        break;
    }
    // Issue #667 INV-EDF-1: a voluntary yield releases exactly one EDF
    // dispatch when the EDF head is dispatchable but does not preempt
    // (deadline inversion). Set only in task context (no scheduler_lock_
    // take — the adopted on_tick guard path must not arm; INV-EDF-6) for
    // a RUNNING caller. The tick still owns the pick (no deferred arm
    // published here — INV-4 unchanged); the latch is consumed once by
    // next_task() and cleared at the RMS tail.
    {
        const bool edf_release =
            !edf_preempt && current->state == TaskState::RUNNING &&
            scheduler_lock_depth_own() == 0 &&
            sched_queue::edf_release_candidate() != nullptr;
        if (edf_release) {
            edf_yield_release_[sched_cpu() % CONFIG_MAX_CPUS] = 1;
            __atomic_store_n(&Scheduler::SwSlots::need_resched(), true,
                             __ATOMIC_RELEASE);
            break;
        }
    }

    if ((!next || next == current))
        break;

    if (next != nullptr) {
        if (next == own_idle() && current->state == TaskState::RUNNING)
            break;

        if (next->state != TaskState::READY &&
            next->state != TaskState::RUNNING)
            break;
    }

    // IrqGuard destructor re-enables IRQs here, allowing the timer ISR to
    // fire and acquire scheduler_lock_ for rate_monotonic_schedule().
    __atomic_store_n(&Scheduler::SwSlots::need_resched(), true, __ATOMIC_RELEASE);
    kernel::dispatch_step(kernel::SchedDispatchSteps::Arm); // issue #347
    } while (0); // End arm scope: guard closes, IRQs restored.
    // Issue #582 §4.2 (INV-PARK-2): every non-park of a BLOCKED runner
    // latches it for the release hook / tick service points.  Covers all
    // non-park shapes (gate-denied bits, nothing-to-arm, EDF arm,
    // pre-candidate breaks).  Arming is a hint: every decision happens at
    // the service points under the lock with {id, generation, state}
    // re-validated.  current_task() is stable here (no switch applied
    // between the arm scope above and this check).
    uint8_t park_gate_cls = 0;
    if (resched_park_candidate == nullptr) {
        auto *latch_cur = current_task();
        if (latch_cur != nullptr &&
            latch_cur->magic == TaskControlBlock::TCB_MAGIC &&
            latch_cur->state == TaskState::BLOCKED) {
            const uint8_t arm_cls = (scheduler_lock_depth_own() != 0)
                                        ? static_cast<uint8_t>(
                                              gs::LockParkClass::SelfLock)
                                        : static_cast<uint8_t>(
                                              gs::LockParkClass::ExternalDenial);
            gs::lockpark_latch_arm(latch_cur->id, latch_cur->generation,
                                   arm_cls);
            park_gate_cls = arm_cls;
        }
    }
    // INV-4a: a BLOCKED caller must not run on.  The park hlt-waits
    // (timer wakes every tick) until dispatched; RUNNING callers and
    // gate-denied contexts skip it (candidate is null).
    if (resched_park_candidate != nullptr)
        resched_park_until_dispatched(*resched_park_candidate,
                                      resched_entry_if, park_gate_cls);
}

uint64_t Scheduler::resched_park_denied_count() noexcept {
#if defined(CONFIG_DEBUG)
    return __atomic_load_n(&g_resched_park_denied_count, __ATOMIC_RELAXED);
#else
    return 0;
#endif
}

uint64_t Scheduler::resched_park_denied_why() noexcept {
#if defined(CONFIG_DEBUG)
    return __atomic_load_n(&g_resched_park_denied_why, __ATOMIC_RELAXED);
#else
    return 0;
#endif
}

uint64_t Scheduler::resched_park_entries_count() noexcept {
#if defined(CONFIG_DEBUG)
    return __atomic_load_n(&g_resched_park_entries, __ATOMIC_RELAXED);
#else
    return 0;
#endif
}

uint64_t Scheduler::resched_park_wakeups_count() noexcept {
#if defined(CONFIG_DEBUG)
    return __atomic_load_n(&g_resched_park_wakeups, __ATOMIC_RELAXED);
#else
    return 0;
#endif
}

uint64_t Scheduler::resched_lock_blocked_count() noexcept {
#if defined(CONFIG_DEBUG)
    return __atomic_load_n(&g_resched_lock_blocked_count, __ATOMIC_RELAXED);
#else
    return 0;
#endif
}
}  // namespace kernel
