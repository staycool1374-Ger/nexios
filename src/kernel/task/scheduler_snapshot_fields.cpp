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

/// @file scheduler_snapshot_fields.cpp
/// @brief Task-field snapshot/restore for Scheduler (issue #323).
///        Pure move out of scheduler.cpp: no logic changes.

#include <kernel/task/scheduler.hpp>
#include <kernel/task/scheduler_snapshot_fields_internal.hpp>
#include <kernel/task/scheduler_switch_internal.hpp> // issue #323 current_sp (charge_exec is kernel::)
#include <kernel/task/scheduler_queue_internal.hpp>  // issue #323 edf_insert
#include <kernel/task/scheduler_integrity.hpp>       // issue #323 task_stack_ptr
#include <kernel/task/tcb_write_log.hpp>             // issue #323 TCB_WRITE
#include <kernel/daemon/daemon_mgr.hpp>              // issue #323 daemon::is_managed
#include <kernel/arch/hal/irq_guard.hpp>
#include <kernel/sync/spinlock_guard.hpp>
#include <kernel/task/scheduler_debug_internal.hpp> // issue #582 A1 op-ring
#include <kernel/kernel.hpp>                        // #718 panic (fail-closed)
#include <lib/logger.hpp>                            // #718 named dump
#include <assert.hpp>

namespace kernel {

using sched_switch::current_sp;
using sched_queue::edf_detach;
using sched_queue::edf_insert;
using sched_verify::is_boot_stack_rsp;
using sched_verify::task_stack_ptr;
using sched_verify::validate_task_ptr;

void Scheduler::read_times(TaskControlBlock &task, TaskTimes &out) noexcept {

    ENSURE(scheduler_lock_depth_own() == 0); // issue #369 T2b: no reentrant take (non-recursive)
    ENSURE(validate_task_ptr(&task, "read_times"));
    arch::IrqGuard irq_guard{};
    SchedulerLockGuard guard(scheduler_lock_);
    if (&task == current_task())
        charge_exec(task); // charge-before-read: sample includes time to now
    out.exec_ns_total = task.exec_ns_total;
    out.exec_period_ns = task.exec_period_ns;
    out.executed_ticks = task.executed_ticks;
    out.wcet_ticks = task.wcet_ticks;
}

namespace {
// #718: fail-closed snapshot identity-match latch (DEBUG evidence; must
// read 0 in a healthy run).
uint64_t s_snapshot_match_failures = 0;

/// @brief #718 fail-closed handler: latch, bounded named dump, then halt
///        unless the test hook consumes it.  Never writes TCB state.
void snapshot_match_fail(const Scheduler::SnapshotMatchFailure &f) noexcept {
    __atomic_fetch_add(&s_snapshot_match_failures, 1ULL, __ATOMIC_RELAXED);
    Logger::raw_write("[SNAP-MATCH] reason=");
    Logger::print_dec(static_cast<uint64_t>(f.kind));
    Logger::raw_write(" t_idx=");
    Logger::print_dec(f.t_idx);
    Logger::raw_write(" t=");
    Logger::print_dec(f.task_id);
    Logger::raw_write(" magic=0x");
    Logger::print_hex(f.task_magic);
    Logger::raw_write(" gen=");
    Logger::print_dec(f.task_gen);
    Logger::raw_write(" saved_idx=");
    Logger::print_dec(f.saved_idx);
    Logger::raw_write(" sid=");
    Logger::print_dec(f.saved_id);
    Logger::raw_write(" smagic=0x");
    Logger::print_hex(f.saved_magic);
    Logger::raw_write(" sgen=");
    Logger::print_dec(f.saved_gen);
    Logger::raw_write("\n");
    if (snapshot_match_fail_hook(f))
        return;
    panic("snapshot task-field match failed");
}
} // namespace

// #718 weak test seam: default refuses to consume the failure so the
// restore halts.  A deterministic QE test may override, latch and return
// true to observe the zero-write outcome.  Defined at namespace scope so
// the declaration in scheduler.hpp and this default are one entity.
__attribute__((weak)) bool
snapshot_match_fail_hook(const Scheduler::SnapshotMatchFailure &failure) noexcept {
    (void)failure;
    return false;
}

uint64_t Scheduler::snapshot_match_failure_count() noexcept {
    return __atomic_load_n(&s_snapshot_match_failures, __ATOMIC_RELAXED);
}

void Scheduler::reset_snapshot_match_failure_count_for_test() noexcept {
    __atomic_store_n(&s_snapshot_match_failures, 0ULL, __ATOMIC_RELAXED);
}

void Scheduler::restore_task_fields(const TaskFields *saved) {
    // Direction 1 (H2 §4.6): the harness (PID 1, the physically-running test
    // runner) must keep its ACTIVE context.rsp.  restore_task_fields otherwise
    // overwrites every task's context (incl. context.rsp) with the snapshot-time
    // value - for the harness that frame is the stale daemon-wait arch_hlt, so a
    // later deferred-switch resume of the harness iretq's the stale frame and
    // freezes the suite (the residual H2 hang).  Capture the harness's live RSP
    // (only meaningful when the harness is the current task, i.e.
    // snapshot_restore is running on it) and re-apply it after the field
    // restore.
    TaskControlBlock *harness = Scheduler::get_harness_task();
    uint64_t harness_live_rsp = 0;
    if (harness && harness->magic == TaskControlBlock::TCB_MAGIC &&
        harness == Scheduler::current_task()) {
        harness_live_rsp = current_sp();
    }

    // #718 validation pass (NO writes).  Identity is proven, never assumed:
    // a saved entry is accepted only when both magics are valid AND the id
    // AND the generation agree.  The positional fallback of the old
    // magic-skip era (j == t_idx) is gone by design - see the plan and the
    // Known Trap note in AGENTS-KERNEL-BRIEFING.md.
    uint16_t match_idx[MAX_TASKS];
    bool saved_used[MAX_TASKS];
    for (uint64_t i = 0; i < MAX_TASKS; ++i) {
        match_idx[i] = 0xFFFFU;
        saved_used[i] = false;
    }
    uint64_t proved_count = 0;
    for (auto *t = all_tasks_.first_ptr(); t; t = all_tasks_.next_ptr(t)) {
        if (proved_count >= MAX_TASKS) {
            const SnapshotMatchFailure f{
                SnapshotMatchFailureKind::IndexOverflow, proved_count, t->id,
                t->magic, t->generation, 0, 0, 0, 0};
            snapshot_match_fail(f);
            return;
        }
        if (t->magic != TaskControlBlock::TCB_MAGIC) {
            const SnapshotMatchFailure f{
                SnapshotMatchFailureKind::BadTaskMagic, proved_count, t->id,
                t->magic, t->generation, 0, 0, 0, 0};
            snapshot_match_fail(f);
            return;
        }
        uint64_t matches = 0;
        uint64_t found = 0;
        for (uint64_t k = 0; k < MAX_TASKS; ++k) {
            if (saved[k].magic != TaskControlBlock::TCB_MAGIC)
                continue;
            if (saved[k].id != t->id || saved[k].generation != t->generation)
                continue;
            ++matches;
            found = k;
        }
        if (matches == 0) {
            const SnapshotMatchFailure f{
                SnapshotMatchFailureKind::NoMatch, proved_count, t->id,
                t->magic, t->generation, 0, 0, 0, 0};
            snapshot_match_fail(f);
            return;
        }
        if (matches > 1) {
            const SnapshotMatchFailure f{
                SnapshotMatchFailureKind::DuplicateMatch, proved_count, t->id,
                t->magic, t->generation, found, saved[found].id,
                saved[found].generation, saved[found].magic};
            snapshot_match_fail(f);
            return;
        }
        if (saved_used[found]) {
            const SnapshotMatchFailure f{
                SnapshotMatchFailureKind::DuplicateLiveId, proved_count, t->id,
                t->magic, t->generation, found, saved[found].id,
                saved[found].generation, saved[found].magic};
            snapshot_match_fail(f);
            return;
        }
        saved_used[found] = true;
        match_idx[proved_count] = static_cast<uint16_t>(found);
        ++proved_count;
    }
    for (uint64_t k = 0; k < MAX_TASKS; ++k) {
        if (saved[k].magic != TaskControlBlock::TCB_MAGIC || saved_used[k])
            continue;
        const SnapshotMatchFailure f{
            SnapshotMatchFailureKind::UnmatchedSavedEntry, 0, 0, 0, 0, k,
            saved[k].id, saved[k].generation, saved[k].magic};
        snapshot_match_fail(f);
        return;
    }
    if (harness_live_rsp != 0) {
        const uint64_t kbase =
            reinterpret_cast<uint64_t>(harness->kernel_stack);
        const uint64_t ktop = harness->kernel_stack_top;
        const bool in_kstack =
            (kbase != 0 && harness_live_rsp >= kbase && harness_live_rsp < ktop);
        if (!in_kstack && !is_boot_stack_rsp(harness_live_rsp)) {
            const SnapshotMatchFailure f{
                SnapshotMatchFailureKind::HarnessRspOutOfRange, 0, harness->id,
                harness->magic, harness->generation, 0, 0, 0, 0};
            snapshot_match_fail(f);
            return;
        }
    }

    // Pass 2: copy with the proven match.  No positional substitute exists.
    uint64_t t_idx = 0;
    for (auto *t = all_tasks_.first_ptr(); t; t = all_tasks_.next_ptr(t)) {
        const uint64_t j = match_idx[t_idx];
        ++t_idx;
        TCB_WRITE(t, magic, saved[j].magic);
        TCB_WRITE(t, id, saved[j].id);
        t->parent_id = saved[j].parent_id;
        TCB_WRITE(t, state, saved[j].state);
        t->priority = saved[j].priority;
        t->base_priority = saved[j].base_priority;
        t->period_ticks = saved[j].period_ticks;
        t->deadline_ticks = saved[j].deadline_ticks;
        t->deadline_missed = saved[j].deadline_missed;
        t->deadline_miss_count = saved[j].deadline_miss_count;
        t->executed_ticks = saved[j].executed_ticks;
        t->remaining_ticks = saved[j].remaining_ticks;
        t->exec_window_start_tick = saved[j].exec_window_start_tick;
        t->exit_code = saved[j].exit_code;
        // #718: context is copied only after the whole identity map was
        // proven (INV-RESTORE-MATCH-2), so a foreign frame can never be
        // paired with this task's own RSP.
        t->context = saved[j].context;
        // #678: the parked ISR depth travels WITH context (it describes
        // the frames context.rsp holds) - rewinding it here keeps the
        // pair consistent.  The irq_*_save latches above are different:
        // they are ownership state, deliberately not rewound.
        t->isr_depth_save = static_cast<uint16_t>(saved[j].isr_depth_save);
        // Direction 1: keep the harness's ACTIVE context.rsp (see above).
        // The harness is a legitimate deferred-switch resume target and its
        // context.rsp must stay a proper ISR-style frame; the live-RSP
        // re-apply is the kept hardening, now range-validated before use.
        if (t == harness && harness_live_rsp != 0) {
            task_stack_ptr(t) = harness_live_rsp;
        }
        TCB_WRITE(t, kernel_stack,
                  reinterpret_cast<uint8_t *>(saved[j].kernel_stack));
        t->kernel_stack_top = saved[j].kernel_stack_top;
        t->pending_signals = saved[j].pending_signals;
        t->alarm_ticks = saved[j].alarm_ticks;
        t->alarm_armed = saved[j].alarm_armed;
        t->recv_timeout_armed = saved[j].recv_timeout_armed;
        t->recv_timed_out = saved[j].recv_timed_out;
        t->irq_wait_armed = saved[j].irq_wait_armed;
        t->irq_wait_timed_out = saved[j].irq_wait_timed_out;
        t->sleep_armed = saved[j].sleep_armed;
        t->sleep_expired = saved[j].sleep_expired;
        t->wdog_armed = saved[j].wdog_armed;
        t->wdog_period_ticks = saved[j].wdog_period_ticks;
        t->wdog_last_kick_tick = saved[j].wdog_last_kick_tick;
        t->wdog_expiry_tick = saved[j].wdog_expiry_tick;
        t->wdog_gen = saved[j].wdog_gen;
        // Snapshot does not capture SporadicServer state nor PMM page-table
        // pools - clear the pointer and the intrusive object list so a stale
        // UAF (0xDD-poisoned block) from a restored MemPool free-list cannot
        // crash effective_priority().  detach_all_objects() only unlinks
        // (bounded, never releases): the pool restore has already rewound
        // test-allocated blocks, so calling release() here would double-free.
        // Daemon ensure_running() recreates the SporadicServer if needed.
        // Issue #275/#360: daemon CSpaces and the harness CNode are
        // persistent suite state - preserve those pointers.
        bool keep_cspace = daemon::is_managed(t->id) || t == harness;
        t->detach_all_objects(keep_cspace);
        // Issue #582 §5.4: validated runq-membership restore.
        const bool runq_fields_ok =
            (saved[j].runq_next == nullptr ||
             TaskControlBlock::is_valid(saved[j].runq_next)) &&
            (saved[j].runq_prev == nullptr ||
             TaskControlBlock::is_valid(saved[j].runq_prev));
        const bool runq_ok =
            saved[j].in_ready_queue && runq_fields_ok &&
            saved[j].rq_priority <= CONFIG_PRIORITY_CEILING;
        t->runq_next_ = runq_ok ? saved[j].runq_next : nullptr;
        t->runq_prev_ = runq_ok ? saved[j].runq_prev : nullptr;
        t->in_ready_queue_ = runq_ok;
        t->rq_priority_ = runq_ok ? saved[j].rq_priority : 0;
        const bool edf_ok =
            saved[j].in_edf_queue &&
            (saved[j].edf_next == nullptr ||
             TaskControlBlock::is_valid(saved[j].edf_next)) &&
            (saved[j].edf_prev == nullptr ||
             TaskControlBlock::is_valid(saved[j].edf_prev));
        t->edf_next_ = edf_ok ? saved[j].edf_next : nullptr;
        t->edf_prev_ = edf_ok ? saved[j].edf_prev : nullptr;
        t->in_edf_queue_ = edf_ok;
        sched_debug::sched_runq_trace(
            sched_debug::RunqTraceTag::SnapFieldWrite, t->id,
            saved[j].in_ready_queue ? 1u : 0u, t->in_ready_queue_ ? 1u : 0u,
            reinterpret_cast<uint64_t>(t->runq_next_),
            reinterpret_cast<uint64_t>(t->runq_prev_), t->rq_priority_,
            UINT64_MAX);
        t->ready_deferred_ = saved[j].ready_deferred;
        t->sched_policy = saved[j].sched_policy;
        t->edf_exempt = saved[j].edf_exempt;
        t->cpu_affinity = saved[j].cpu_affinity;
        t->iopb_slot_ = saved[j].iopb_slot;
        t->tls_base_ = saved[j].tls_base;
        t->ipc_wake_obs_tick16 = saved[j].ipc_wake_obs_tick16;
    }
    // Issue #19: rebuild EDF heads from the restored membership flags.
    // Order is re-derived by ordered insert (deterministic function of the
    // keys); bitmap heads come from restore_pod(), EDF has no POD - the
    // flags are authoritative.
    for (auto *t = all_tasks_.first_ptr(); t; t = all_tasks_.next_ptr(t)) {
        if (t->magic != TaskControlBlock::TCB_MAGIC || !t->in_edf_queue_)
            continue;
        // Issue #582: typed EDF detach (no splice - heads were nulled
        // above) instead of raw field writes.
        edf_detach(*t);
        edf_insert(*t, queue_target(*t));
    }
}
void Scheduler::capture_task_fields(TaskFields *out) {
    uint64_t idx = 0;
    for (auto *t = all_tasks_.first_ptr(); t; t = all_tasks_.next_ptr(t)) {
        if (t->magic != TaskControlBlock::TCB_MAGIC) {
            if (idx < MAX_TASKS) {
                out[idx].magic = 0;
                out[idx].generation = 0; // #718: invalid entry
            }
            ++idx;
            continue;
        }
        if (idx >= MAX_TASKS)
            break;
        out[idx].magic = t->magic;
        out[idx].id = t->id;
        out[idx].parent_id = t->parent_id;
        out[idx].state = t->state;
        out[idx].priority = t->priority;
        out[idx].base_priority = t->base_priority;
        out[idx].period_ticks = t->period_ticks;
        out[idx].deadline_ticks = t->deadline_ticks;
        out[idx].deadline_missed = t->deadline_missed;
        out[idx].deadline_miss_count = t->deadline_miss_count;
        out[idx].executed_ticks = t->executed_ticks;
        out[idx].remaining_ticks = t->remaining_ticks;
        out[idx].exec_window_start_tick = t->exec_window_start_tick;
        out[idx].exit_code = t->exit_code;
        out[idx].context = t->context;
        out[idx].isr_depth_save =
            t->isr_depth_save; // #678: travels with context
        out[idx].kernel_stack = reinterpret_cast<uint64_t>(t->kernel_stack);
        out[idx].kernel_stack_top = t->kernel_stack_top;
        out[idx].waiting_child_pid = t->waiting_child_pid;
        out[idx].waiting_child_status =
            reinterpret_cast<uint64_t>(t->waiting_child_status);
        // Issue #590: capture-only, like its sibling wait fields above
        // (restore deliberately rewinds no wait state — a rewound waiter
        // must not inherit a stale ownership latch).
        out[idx].wait_collect_pending = t->wait_collect_pending_;
        out[idx].pending_signals = t->pending_signals;
        out[idx].alarm_ticks = t->alarm_ticks;
        out[idx].alarm_armed = t->alarm_armed;
        out[idx].recv_timeout_armed = t->recv_timeout_armed;
        out[idx].recv_timed_out = t->recv_timed_out;
        out[idx].irq_wait_armed = t->irq_wait_armed;
        out[idx].irq_wait_timed_out = t->irq_wait_timed_out;
        out[idx].sleep_armed = t->sleep_armed;
        out[idx].sleep_expired = t->sleep_expired;
        out[idx].wdog_armed = t->wdog_armed;
        out[idx].wdog_period_ticks = t->wdog_period_ticks;
        out[idx].wdog_last_kick_tick = t->wdog_last_kick_tick;
        out[idx].wdog_expiry_tick = t->wdog_expiry_tick;
        out[idx].wdog_gen = t->wdog_gen;
        out[idx].runq_next = t->runq_next_;
        out[idx].runq_prev = t->runq_prev_;
        out[idx].in_ready_queue = t->in_ready_queue_;
        out[idx].rq_priority = t->rq_priority_;
        out[idx].edf_next = t->edf_next_;
        out[idx].edf_prev = t->edf_prev_;
        out[idx].in_edf_queue = t->in_edf_queue_;
        out[idx].ready_deferred = t->ready_deferred_;
        out[idx].sched_policy = t->sched_policy;
        out[idx].edf_exempt = t->edf_exempt;
        out[idx].cpu_affinity = t->cpu_affinity;
        out[idx].iopb_slot = t->iopb_slot_;
        out[idx].tls_base = t->tls_base_;
        out[idx].ipc_wake_obs_tick16 = t->ipc_wake_obs_tick16;
        // #718 identity witness: restore requires exact equality, so a
        // recycled TCB reusing the id can never be matched positionally.
        out[idx].generation = t->generation;
        ++idx;
    }
    while (idx < MAX_TASKS) {
        out[idx].magic = 0;
        out[idx].generation = 0;
        ++idx;
    }
}
}  // namespace kernel
