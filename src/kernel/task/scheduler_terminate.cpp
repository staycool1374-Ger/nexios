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

/// @file scheduler_terminate.cpp
/// @brief Task termination paths for Scheduler (issue #323).
///        Pure move out of scheduler.cpp: no logic changes.

#include <kernel/task/scheduler.hpp>
#include <kernel/task/sched_context.hpp>
#include <kernel/task/scheduler_path.hpp>            // issue #324 Tick 13 teardown trace
#include <kernel/task/scheduler_switch_internal.hpp>
#include <kernel/task/scheduler_queue_internal.hpp>
#include <kernel/task/scheduler_integrity.hpp>   // issue #369 T1b validate_task_ptr
#include <kernel/task/scheduler_lock_guard.hpp>  // scheduler_lock_depth_own
#include <kernel/daemon/daemon_mgr.hpp>
#include <kernel/ipc/death_notify.hpp>           // M1/F6 death latch
#include <kernel/memory/mem_mgr_return.hpp>      // #811 B1 death donation
#include <kernel/ipc/ipc.hpp>                    // M1/F7 waiter drains
#include <kernel/proc/proc_tcb_caps.hpp>         // F11 proc-mgr hold funnel release
#include <assert.hpp>                              // issue #369 T1b ENSURE
#include <kernel/arch/timer.hpp>
#include <kernel/arch/hal/irq_guard.hpp>
#include <kernel/arch/hal/ipi.hpp>
#include <kernel/sync/spinlock_guard.hpp>
#include <lib/logger.hpp>
#include <kernel/log/dmesg.hpp>

namespace kernel {

using sched_queue::edf_peek_valid_own;
using sched_verify::validate_task_ptr;

/// @brief Issue #737: true when another CPU has an in-flight deferred-switch
///        arm targeting @p task.  next_task_id is written before the arm is
///        publishable and cleared LAST by both the clear path and the apply
///        commit (scheduler_on_context_switch), so it covers the whole
///        in-flight window: publish, pending, commit and clear.  save_rsp_to
///        is cleared earlier and must not gate detection.  @p cpu_out names
///        the owning CPU when true.
static bool remote_dispatch_arm_targets(const TaskControlBlock &task,
                                        uint64_t &cpu_out) noexcept {
    const uint64_t here = Scheduler::sched_cpu() % CONFIG_MAX_CPUS;
    for (uint64_t c = 0; c < CONFIG_MAX_CPUS; ++c) {
        if (c == here)
            continue;
        if (__atomic_load_n(&scheduler_next_task_id[c], __ATOMIC_ACQUIRE) ==
            task.id) {
            cpu_out = c;
            return true;
        }
    }
    return false;
}

/// @brief Issue #737: bounded wait + reschedule-IPI kick until no remote CPU
///        still has an in-flight dispatch arm targeting @p task.  True when
///        the arm resolved (committed to remote-current or cleared/aborted)
///        within budget; false when it is still in flight (caller fails
///        closed; no mutation may run while an AP can still commit the arm).
static bool wait_remote_dispatch_arm_clear(
    const TaskControlBlock &task) noexcept {
    uint64_t armed_cpu = CONFIG_MAX_CPUS;
    if (!remote_dispatch_arm_targets(task, armed_cpu))
        return true;
    (void)arch::send_resched_ipi(armed_cpu);
    for (uint64_t spin = 0; spin < 500000; ++spin) {
        if (!remote_dispatch_arm_targets(task, armed_cpu))
            return true;
        if ((spin & 0x1FFFU) == 0)
            (void)arch::send_resched_ipi(armed_cpu);
        arch::pause();
    }
    return !remote_dispatch_arm_targets(task, armed_cpu);
}

/// @brief Issue #737: snapshot the caller-supplied task label at funnel
///        entry so a long bounded wait cannot leave refusal logging reading
///        a stale/recycled TCB (#668 stale-ref tolerance).
static void snapshot_task_label(const TaskControlBlock &task, uint64_t &id_out,
                                char (&name_out)[CONFIG_TASK_NAME_LEN]) noexcept {
    id_out = task.id;
    uint64_t i = 0;
    for (; i + 1 < CONFIG_TASK_NAME_LEN && task.name[i] != '\0'; ++i)
        name_out[i] = task.name[i];
    for (; i < CONFIG_TASK_NAME_LEN; ++i)
        name_out[i] = '\0';
}

/// @brief Issue #737: fail-closed refusal shared by the pre-lock and
///        in-lock remote-dispatch guards (terminate_err / trap funnel).
static errors::SchedulerError refuse_remote_dispatch(
    uint64_t task_id, const char *task_name, uint64_t armed_cpu) noexcept {
    if (armed_cpu < CONFIG_MAX_CPUS)
        (void)arch::send_resched_ipi(armed_cpu);
    kernel::Logger::warn("sched: terminate id=%u refused (remote-current)",
                         static_cast<unsigned>(task_id));
    log::dmesg_push_sev(log::ErrorSubsystem::SCHED,
                        log::kDmesgBase_SCHED + 14, log::LogSeverity::WARN,
                        task_name, task_id);
    return errors::SCHED_ERR_REMOTE_CURRENT;
}

/// @brief First-writer-wins death-cause store (issue #516).
///        Single CAS on the zero sentinel; recycled TCBs start at 0
///        (all five memset-zero birth sites + the init-list zero).
void Scheduler::note_death_cause(TaskControlBlock &dead,
                                 ipc::DeathCause cause) noexcept {
    uint64_t expected = 0;
    const uint64_t wanted = static_cast<uint64_t>(cause);
    __atomic_compare_exchange_n(&dead.death_cause, &expected, wanted, false,
                                __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}

/// @brief Latch a death record + wake the dead task's IPC waiters
///        (M1/F6/F7, issues #559/#560, INV-MK-6/INV-MK-11).
///        Fused two-phase form (issue #665): latch then deliver.  The only
///        remaining fused callers are paths with no id-table removal between
///        latch and deliver (self-exit family, deferred-kill decision,
///        complete_teardown backstop); removal paths (funnels, cleanup,
///        destroy, reboot) use the split form.
void Scheduler::publish_task_death(TaskControlBlock &dead,
                                   ipc::DeathCause cause) noexcept {
    ENSURE(validate_task_ptr(&dead, "publish_task_death"));
    // Wake path takes scheduler_lock_ on the not-own-CPU branch
    // (set_task_ready): publishing under the global lock would panic a
    // supervisor affine off-BSP.  All terminate funnels release the lock
    // before calling here; the deferred complete_teardown backstop never
    // holds it either.
    ENSURE(scheduler_lock_depth_own() == 0);
    ipc::DeathNotify::DeathPokes pokes{};
    latch_task_death(dead, cause, pokes);
    deliver_task_death(dead, cause, pokes);
    sched_context_on_tcb_death(dead);
}

/// @brief Latch the death record for @p dead (phase 1 of 2, issue #665).
///        note_death_cause FIRST (first-writer-wins CAS — the record never
///        carries DeathCause::None), then the registry latch under this
///        helper's own IrqGuard (same shape as publish_task_death; no
///        reliance on caller IF=0 — cleanup/destroy call sites have no
///        function-scope guard).  Leaf-only: no poke, callable while holding
///        scheduler_lock_; #811 B1 adds the bounded self-claiming mem-mgr
///        death donation inside this single latch site.
void Scheduler::latch_task_death(TaskControlBlock &dead,
                                  ipc::DeathCause cause,
                                  ipc::DeathNotify::DeathPokes &out) noexcept {
    ENSURE(validate_task_ptr(&dead, "latch_task_death"));
    // M1/F6 (#516): the cause is recorded once, first writer wins.
    Scheduler::note_death_cause(dead, cause);
    arch::IrqGuard irq_guard{};
    ipc::DeathNotify::latch_death(dead, out);
#if CONFIG_MEM_MGR_SRV
    // #811 B1: self-claiming donation in the single latch site (covers fused
    // and split removal paths, including pre-recorded-cause watchdog kills).
    (void)kernel::mem_mgr_return::donate_on_death(dead);
#endif
}

/// @brief Deliver the death waiters for @p dead (phase 2 of 2, issue #665).
///        Daemon-manager reset, supervisor pokes, IPC reply-waiter wake and
///        proc-cap release.  Wake-only: never latches.  Must run AFTER the
///        id-table removal (INV-593-2) with NO scheduler lock held (the wake
///        path retakes the lock on the not-own-CPU branch).
void Scheduler::deliver_task_death(TaskControlBlock &dead,
                                   ipc::DeathCause cause,
                                   const ipc::DeathNotify::DeathPokes &pokes) noexcept {
    (void)cause;
    // M1/F6 (#516): clear the supervisor PID cell BEFORE the IRQ-off
    // window.  Idempotent (pid==0 after the first clear is a silent
    // no-op); bounded serial emit; needs no lock and no atomicity with
    // the latch below.
    kernel::daemon::notify_death(dead.id);
    arch::IrqGuard irq_guard{};
    // Exactly-once by construction: latch_death only transitions
    // ACTIVE→PENDING, so a repeat delivery finds an empty poke list and
    // emits no poke; the reply drain only READY-marks (the waiter owns its
    // flag clear).
    ipc::DeathNotify::deliver_death(pokes);
    // M1/F7: wake reply waiters whose dest tag names the dead task.
    // Queue-full senders are deliberately NOT woken here: their queue is
    // still intact at funnel time, and the unconditional teardown drain
    // (MessageQueue::~MessageQueue) wakes them with fast-fail when the
    // queue is destroyed.  Waking them here collapses the BLOCKED window
    // the handshake depends on (test IpcBlockedSenderOnReceiverCleanup:
    // a woken sender retries, fast-fails and terminates before the
    // harness ever observes BLOCKED) — convicted by bisection, full
    // class green without the early sender wake.
    IPC::wake_reply_waiters_of(dead);
    // F11 (#564, INV-PROC-5): drop every proc-mgr TCB-cap hold naming the
    // dead task (target leg) or held by it (holder leg, index-only — the
    // dying holder's CNode teardown owns its wrappers/edges). IrqGuard is
    // held above with scheduler_lock_ NOT held (ENSUREd by callers);
    // release_on_death adds only leaf takes, is idempotent across
    // double-publish (generation-mismatch no-op), and performs no logging.
    proc::proc_tcb_caps::release_on_death(dead.id, dead.generation);
    // Wake-only: no reschedule(), no switch_to_task (single-writer arm
    // rule, H2).  The poked supervisor dispatches on the next tick.
}

errors::SchedulerError
Scheduler::terminate_err(TaskControlBlock &task,
                         uint64_t exit_code,
                         ipc::DeathCause cause) noexcept {

    // Issue #668: the entry is TOTAL for caller-supplied references.  The
    // old ENSURE assumed "a freed TCB reaching this funnel is impossible by
    // design"; that is false for any caller holding a raw TCB pointer across
    // a scheduling window (docs/specs/zombie-list.md 7.4 asserted otherwise
    // and #668 falsified it).  A reclaimed/foreign reference is not
    // corruption of scheduler state - refuse, mutate nothing.
    // Issue #672: a third outcome exists for one proven-live shape — a
    // registered TERMINATED corpse (sys_exit marks + publishes + switches
    // away but never releases).  The locked phase-2 leg below releases it
    // idempotently (release + wake + publish re-entry), returning OK;
    // REAPED-while-registered stays refused (cleanup owns that block).
    const sched_verify::TaskRefVerdict pre{
        sched_verify::pre_classify_task_ref(&task), 0, 0, false};
    if (pre.cls != sched_verify::TaskRefClass::kLive) {
        sched_verify::note_stale_task_ref(pre, "terminate_err");
        return sched_verify::task_ref_class_error(pre);
    }
    uint64_t task_label_id = 0;
    char task_label_name[CONFIG_TASK_NAME_LEN];
    snapshot_task_label(task, task_label_id, task_label_name);
    arch::IrqGuard irq_guard{};
    ENSURE(scheduler_lock_depth_own() == 0); // issue #369 T2b: no reentrant take (non-recursive)
    // Issue #672: late-corpse flag — set ONLY inside the locked phase-2
    // gate below (phase-1 pre_classify never returns kDead, so triage above
    // is byte-identical and can never take this branch).
    bool late_corpse = false;
    // Issue #665: poke list derived inside the latch critical section;
    // delivered after scope A closes (must stay outside the lock).
    ipc::DeathNotify::DeathPokes death_pokes{};
    // Issue #737: a task can be the target of an in-flight deferred switch
    // on another CPU (armed, not yet published as current).  Terminating it
    // in that window races the AP apply path: the AP may still iret into a
    // TERMINATED/removed TCB, leaving the AP's published current dead with no
    // switch-away arm.  Every attempt waits (bounded, IPI-kicked) for the
    // remote arm to resolve outside the lock, then re-checks remote-current
    // and takes the lock for a target-aware re-check before mutating.  A
    // contention in the lock gap retries (never refuses while the task is
    // still merely armed: the owning CPU resolves the arm to a real
    // remote-current or clears it, and only the real current refusal is
    // returned to callers).  Four attempts bound the loop; a persistent
    // contention fails closed.
    bool arm_race = false;
    uint64_t arm_race_cpu = CONFIG_MAX_CPUS;
    for (uint64_t attempt = 0; attempt < 4; ++attempt) {
        arm_race = false;
        arm_race_cpu = CONFIG_MAX_CPUS;
        if (!wait_remote_dispatch_arm_clear(task)) {
            uint64_t stuck_cpu = CONFIG_MAX_CPUS;
            (void)remote_dispatch_arm_targets(task, stuck_cpu);
            return refuse_remote_dispatch(task_label_id, task_label_name,
                                          stuck_cpu);
        }
        // Issue #197: refuse to terminate a task that is current on ANOTHER
        // CPU (evaluated before taking scheduler_lock_ — leaf-only reads, no
        // new lock takes). Freeing an AP-live stack poisons the running task
        // (GPF in edf_remove / switch-corruption ENSURE under -smp 2).
        // Self-termination always succeeds (exempted below). No mutation on
        // refusal: no dequeue, no state write, no release, no reaper poke.
        // Issue #324 Tick 14: refusal leg is cold (fail-closed exception).
        if (is_current_on_any_cpu(&task) && &task != current_task()) [[unlikely]] {
            kernel::Logger::warn("sched: terminate id=%u refused (remote-current)",
                                 static_cast<unsigned>(task.id));
            // Issue #234: fail-closed refusal enters the ring as WARN.
            log::dmesg_push_sev(log::ErrorSubsystem::SCHED,
                                log::kDmesgBase_SCHED + 14,
                                log::LogSeverity::WARN, task.name, task.id);
            return errors::SCHED_ERR_REMOTE_CURRENT;
        }
        // M1 scope A: termination mutations under the lock (unchanged order).
        {
            SchedulerLockGuard guard(scheduler_lock_);
            // Issue #737: re-check under scheduler_lock_.  All arm publishers
            // hold this lock, so no NEW arm can be published while it is
            // held.  An arm or remote-current that appeared in the gap since
            // the pre-lock check sets arm_race: drop the lock and retry the
            // pre-lock resolution (never mutate while an AP can still commit
            // the arm).
            if (remote_dispatch_arm_targets(task, arm_race_cpu) ||
                (is_current_on_any_cpu(&task) && &task != current_task()))
                [[unlikely]] {
                arm_race = true;
            } else {
            // Issue #668 phase 2: authoritative re-classification under the
            // global lock - closes the triage->mutate window (a cross-CPU
            // terminate+flush can complete between phase 1 and this take).
            const auto v = sched_verify::classify_task_ref(&task);
            // Issue #672 INV-672-1 (locked phase-2 only): a kDead verdict with
            // state == TERMINATED is a registered corpse sys_exit left behind
            // (magic ok + find_task(id) == t already proved by kDead). REAPED
            // is excluded by the state test — cleanup owns that block.
            late_corpse =
                (v.cls == sched_verify::TaskRefClass::kDead) &&
                (task.state == TaskState::TERMINATED);
            if (v.cls != sched_verify::TaskRefClass::kLive &&
                !late_corpse) [[unlikely]] {
                sched_verify::note_stale_task_ref(v, "terminate_err/locked");
                return sched_verify::task_ref_class_error(v);  // zero mutation
            }
            if (late_corpse) [[unlikely]] {
                // Issue #672 INV-672-2 (idempotent re-entry, no origin
                // assumption): sys_exit already owns state/exit_code/admin
                // latches and the first death-cause write, so this leg writes
                // none of those. wake_waiting_parent + deliver_task_death run
                // below (wake inline, delivery after scope close) — both are
                // idempotent (no-waiter wake -> NO_WAITER; publish ACTIVE->
                // PENDING exactly-once), closing the parent-waitpid-after-scan
                // race the sys_exit inline wake can miss. INV-672-7: no
                // note_stale_task_ref here — INFO latch only.
                sched_verify::note_late_corpse_release(v.id, "terminate_err");
                dequeue_ready(task);
                // Issue #665 INV-665-1 (latch precedes removal): latch the death
                // record BEFORE release_zombie makes the TCB unresolvable.  No-op
                // here in practice (sys_exit already flipped the slot), but the
                // ordering is unconditional — no origin assumption.
                latch_task_death(task, cause, death_pokes);
                // Release-before-wake (INV-593-2): the corpse leaves the live
                // tables before any parent is readied, so a woken parent can
                // never free a live stack via sys_waitpid's in-table branch.
                release_zombie(task);
                // Wake a waitpid-blocked parent (closes the #672 late-waiter
                // race; harmless if sys_exit already woke — NO_WAITER).
                wake_waiting_parent(task);
                // Issue #155: prompt the PID 1 reaper after the list push
                // (same placement as the live path — wake-then-miss is
                // impossible).
                if (task.id != 1) {
                    if (auto *reaper = Scheduler::find_task(1))
                        reaper->notify.notify(1);
                }
            } else {
            charge_exec(task); // issue #21: bill the final partial quantum (no loss)
    #if defined(CONFIG_DEBUG_IPC_SCHED)
        if (task.id == 6) {
            auto *cur = current_task();
            kernel::Logger::raw_write("[H2-TERM6] cur=");
            kernel::Logger::print_dec(cur ? cur->id : 0u);
            kernel::Logger::raw_write(" st=");
            kernel::Logger::print_dec(static_cast<uint64_t>(task.state));
            kernel::Logger::raw_write(" inrq=");
            kernel::Logger::print_dec(task.in_ready_queue_ ? 1u : 0u);
            kernel::Logger::raw_write(" rq_prio=");
            kernel::Logger::print_dec(task.rq_priority_);
            kernel::Logger::raw_write(" tick=");
            kernel::Logger::print_dec(arch::Timer::ticks());
            kernel::Logger::raw_write("\n");
        }
    #endif
        dequeue_ready(task);
        task.state = TaskState::TERMINATED;
        task.exit_code = exit_code;
        // F4 INV-ADM-5 (issue #557): death is terminal for the admin
        // latch — clear every field so a recycled TCB slot never inherits
        // a stale park.  The deadline node is dropped when it was parked
        // (remove is membership-guarded, hence a safe no-op otherwise).
        __atomic_store_n(&task.admin_parked, false, __ATOMIC_RELEASE);
        __atomic_store_n(&task.admin_wake_pending, false, __ATOMIC_RELEASE);
        __atomic_store_n(&task.admin_stop_requested, false, __ATOMIC_RELEASE);
        __atomic_store_n(&task.admin_wdog_expiry_tick, 0, __ATOMIC_RELEASE);
        deadline_list_.remove(task);
        // Issue #53: join-rendezvous handoff for terminating threads (covers
        // kill/fault/watchdog paths funnelled here, mirroring sys_exit's
        // inline handoff).  No-ops for non-threads (checked inside).
        TaskControlBlock::thread_join_note_termination(task);
        // If the parent is blocked in waitpid for this child, wake it now so it
        // does not deadlock waiting for a child that exited without sys_exit.
        wake_waiting_parent(task);
        // Issue #324 Tick 13: teardown trace — termination mutation complete
        // (dequeue + TERMINATED mark + parent wake); release_zombie steps next.
        teardown_step(SchedTeardownSteps::Terminate);

        // Issue #665 INV-665-1: latch the death record BEFORE release_zombie
        // removes the TCB from the id table — a find_task(watched_id) between
        // the two must never resolve null while the latch is still pending.
        latch_task_death(task, cause, death_pokes);
        // Release into the zombie list for deferred cleanup by the idle task.
        // For non-self termination this is the final step.
        // For self-termination we call it before the context switch: it removes
        // the task from scheduler tables (all_tasks_, deadline_list_, id_table_)
        // but does NOT free the kernel stack or TCB — those remain valid until
        // idle's cleanup_step() calls cleanup() + MemPool::free().  The context
        // switch only reads task.context for the save, so the table removal is
        // safe before switch_to_task.
        release_zombie(task);

        // Issue #155: prompt the PID 1 reaper after every zombie birth
        // (unconditional — spurious wakes are harmless under its
        // level-triggered drain loop).  Placed after the list push above
        // so wake-then-miss is impossible.  Same IrqGuard + scheduler_lock_
        // region (global→leaf order: notify takes only its leaf lock).
        // Deadlock-free by affinity clamping: set_affinity always clamps
        // masks to up-CPUs, so the reaper's target is either here
        // (lock-free enqueue_ready) or a booted AP (mailbox+IPI) — never
        // the down-CPU direct-enqueue branch that would retake this lock.
        if (task.id != 1) {
            if (auto *reaper = Scheduler::find_task(1))
                reaper->notify.notify(1);
        }
            } // end else (live path): late-corpse leg above runs instead.
            } // end else (!arm_race)
        } // M1 scope A ends: lock released before the death publish.
        if (!arm_race)
            break;
    } // for attempt
    if (arm_race)
        return refuse_remote_dispatch(task_label_id, task_label_name,
                                      arm_race_cpu);

    // M1/F6/F7: deliver the death waiters with NO
    // scheduler lock held (deliver_task_death retakes the lock on the
    // not-own-CPU wake path).
    // Issue #665: unconditional for both legs — the late corpse re-enters
    // delivery harmlessly (empty poke list is a no-op,
    // syscall_handlers_misc.cpp:108-109); must stay outside the lock.
    // Issue #672: same unconditionality for the late-corpse release.
    deliver_task_death(task, cause, death_pokes);
    sched_context_on_tcb_death(task);

    // M1 scope B: successor selection + deferred-switch arm under a fresh
    // lock (peek helpers read scheduler state).  The peek runs after the
    // publish, so newly-readied waiters/supervisors are visible to it.
    {
        SchedulerLockGuard guard(scheduler_lock_);
    // If the terminating task is the one currently on the CPU, arrange for a
    // context switch to a valid successor on the next ISR.  Otherwise
    // current_task() stays parked on a TERMINATED task and the running RSP
    // is later saved into its dead context, which can wedge the scheduler in
    // the idle loop (observed as the `all` suite hanging at the atomic
    // context-switch tests).
    if (&task == current_task()) {
    // peek the highest-priority ready task without dequeuing it.
    // next_task() would dequeue, but reschedule() never dispatches —
    // it only requests a deferred switch (INV-4).  Dequeuing here would
    // orphan the task until the next lazy rebuild, causing the calling
    // test's tight `while (state != TERMINATED) reschedule();` loop to
    // constantly dequeue → lazy-rebuild → dequeue (infinite livelock).
    // Issue #19: consult the EDF queue first — it is invisible to the
    // bitmap peek, and stranding an EDF successor wedges the same way.
    // Issue #718: the peeked target stays queued here on purpose;
    // switch_to_task() now normalizes it (detaches from bitmap/EDF) before
    // arming and re-enqueues it on every abandon path (both-flag guarded),
    // so no caller of this peek path may pre-dequeue.
    auto *next = edf_peek_valid_own();
    if (next == nullptr)
        next = rq_own().peek_highest();
    // Issue #513: empty-runq self-termination must not park current on
    // the corpse.  When nothing else is runnable (peek null, or only the
    // exiting task itself), fall back to the own CPU's idle — mirroring
    // switch_away_from_terminating — so the deferred switch always has a
    // live target and the trap epilogue never srets back into TERMINATED
    // code (the trampoline hlt would otherwise park the hart with
    // whatever SIE the exiting task happened to hold).
    if (next == nullptr || next == &task)
        next = own_idle();
    if (next && next != &task) {
        switch_to_task(&task, *next, nullptr);
    }
    }
    } // M1 scope B ends.
    return errors::SCHED_ERR_OK;
}

/// @brief Trap-safe termination prefix (issue #523): everything
///        terminate_err does EXCEPT the self-current switch_to_task.
///        Fault handlers (aarch64 EL0, riscv64 U-mode) run with traps masked
///        and must leave via the deferred-switch arm published by
///        switch_away_from_terminating — a direct switch_to_task from trap
///        context would publish the trap frame as the resume point.
///        The prefix orders release_zombie BEFORE wake_waiting_parent
///        (issue #593, INV-593-2): the corpse leaves the live tables before
///        any parent is readied.  Callers are the arch fault kills and the
///        sys_kill self-fatal leg (issue #593); the cause defaults to Fault
///        so the arch callers stay byte-identical.
///        The pre-existing fault-kill shape (TERMINATED + wake + switch_away)
///        skipped release_zombie, so fault-killed tasks were never
///        zombie-listed and drain_zombie_list reaped nothing (PMM/Tasks/MQ
///        leak, e.g. the pager probes).  This helper restores the full
///        prefix: dequeue, TERMINATED mark, join-note, release_zombie,
///        parent wake, reaper poke.
///        Issue #665 (INV-665-1): the death record is latched BEFORE
///        release_zombie (latch precedes removal); delivery runs after
///        the scope closes — same split contract as terminate_err.
///        Caller contract (mirrors switch_away_from_terminating): hold no
///        scheduler lock; the task must be live (not already TERMINATED —
///        release_zombie has no idempotency guard); call
///        switch_away_from_terminating[_discard] AFTER this returns, so the
///        zombie-before-arm ordering holds (release_zombie's
///        invalidate_pending_switch_to runs before the arm is published).
///        Issue #672: this funnel is deliberately NOT widened with the
///        terminate_err late-corpse leg — trap callers prove liveness by
///        construction, and release_zombie is idempotent since #614.
errors::SchedulerError Scheduler::terminate_err_from_trap(
    TaskControlBlock &task, uint64_t exit_code,
    ipc::DeathCause cause) noexcept {
    ENSURE(validate_task_ptr(&task, "terminate_err_from_trap"));
    uint64_t task_label_id = 0;
    char task_label_name[CONFIG_TASK_NAME_LEN];
    snapshot_task_label(task, task_label_id, task_label_name);
    arch::IrqGuard irq_guard{};
    ENSURE(scheduler_lock_depth_own() == 0); // issue #369 T2b: no reentrant take
    // Issue #665: poke list for the post-scope delivery (must stay outside
    // the lock — same rule as terminate_err).
    ipc::DeathNotify::DeathPokes trap_pokes{};
    // Issue #737: same attempt/wait/retry contract as terminate_err (see
    // there): bounded remote-arm resolution outside the lock, target-aware
    // in-lock re-check, retry on gap contention, fail closed after 4 tries.
    bool arm_race = false;
    uint64_t arm_race_cpu = CONFIG_MAX_CPUS;
    for (uint64_t attempt = 0; attempt < 4; ++attempt) {
        arm_race = false;
        arm_race_cpu = CONFIG_MAX_CPUS;
        if (!wait_remote_dispatch_arm_clear(task)) {
            uint64_t stuck_cpu = CONFIG_MAX_CPUS;
            (void)remote_dispatch_arm_targets(task, stuck_cpu);
            return refuse_remote_dispatch(task_label_id, task_label_name,
                                          stuck_cpu);
        }
        // Issue #197: same fail-closed remote-current refusal as terminate_err.
        if (is_current_on_any_cpu(&task) && &task != current_task()) [[unlikely]] {
            kernel::Logger::warn("sched: trap-terminate id=%u refused "
                                 "(remote-current)",
                                 static_cast<unsigned>(task.id));
            return errors::SCHED_ERR_REMOTE_CURRENT;
        }
        // M1 scope A: termination mutations under the lock (unchanged order).
        {
            SchedulerLockGuard guard(scheduler_lock_);
            if (remote_dispatch_arm_targets(task, arm_race_cpu) ||
                (is_current_on_any_cpu(&task) && &task != current_task()))
                [[unlikely]] {
                arm_race = true;
            } else {
            charge_exec(task); // issue #21: bill the final partial quantum
            dequeue_ready(task);
        task.state = TaskState::TERMINATED;
        task.exit_code = exit_code;
        // F4 INV-ADM-5 (issue #557): death is terminal for the admin
        // latch — clear every field (see terminate_err).  The trap funnel
        // shares the same clearing so a fault-killed parked task cannot
        // strand a stale park across slot reuse.
        __atomic_store_n(&task.admin_parked, false, __ATOMIC_RELEASE);
        __atomic_store_n(&task.admin_wake_pending, false, __ATOMIC_RELEASE);
        __atomic_store_n(&task.admin_stop_requested, false, __ATOMIC_RELEASE);
        __atomic_store_n(&task.admin_wdog_expiry_tick, 0, __ATOMIC_RELEASE);
        deadline_list_.remove(task);
        // Issue #53: join-rendezvous handoff (mirrors terminate_err).
        TaskControlBlock::thread_join_note_termination(task);
        teardown_step(SchedTeardownSteps::Terminate);
        // Zombie-list the corpse for the deferred drain (idle cleanup_step or
        // the harness's drain_zombie_list) — the step the trap kill skipped.
        // Issue #593 (INV-593-2): the release precedes the parent wake, so a
        // woken parent can never observe the corpse in all_tasks_ and free a
        // live stack via sys_waitpid's in-table branch.
        // Issue #665 (INV-665-1): latch the death record BEFORE the release —
        // a find_task(watched_id) between the two must never resolve null
        // while the latch is still pending.
        latch_task_death(task, cause, trap_pokes);
        release_zombie(task);
        // Issue #217: wake a waitpid-blocked parent before switching away.
        // Plan-590 step 12 applies without a defer branch: this funnel already
        // owns the residence, so PARENT_COLLECTING parents are spared by
        // INV-WAIT-5 until their collect_zombie_child, and non-collecting
        // outcomes fall through to the ordinary zombie drain.
        const WakeResult wake = Scheduler::wake_waiting_parent(task);
        (void)wake;
        // Issue #155: prompt the PID 1 reaper (same placement as terminate_err:
        // after the list push so wake-then-miss is impossible).
        if (task.id != 1) {
            if (auto *reaper = Scheduler::find_task(1))
                reaper->notify.notify(1);
        }
            } // end else (!arm_race)
        } // M1 scope A ends: lock released before the death delivery.
        if (!arm_race)
            break;
    } // for attempt
    if (arm_race)
        return refuse_remote_dispatch(task_label_id, task_label_name,
                                      arm_race_cpu);

    // M1/F6/F7: deliver with NO scheduler lock held.  The caller
    // (switch_away_from_terminating) arms the deferred switch AFTER this
    // returns — deliver never arms, so the zombie-before-arm ordering the
    // caller contract requires is preserved.
    // Issue #665: latch already ran before release_zombie (INV-665-1);
    // this delivers the collected pokes after the removal.
    deliver_task_death(task, cause, trap_pokes);
    sched_context_on_tcb_death(task);
    return errors::SCHED_ERR_OK;
}

void Scheduler::terminate(TaskControlBlock &task, uint64_t exit_code,
                          ipc::DeathCause cause) noexcept {
    // Void legacy wrapper: refusal is fail-closed warn-only (all existing
    // callers are own-CPU paths where refusal is unreachable). Fallible
    // callers use terminate_err directly.
    const errors::SchedulerError err = terminate_err(task, exit_code, cause);
    // Issue #324 Tick 14: refusal leg is cold (own-CPU callers never refuse).
    if (err != errors::SCHED_ERR_OK) [[unlikely]] {
        // Issue #668: the REMOTE_CURRENT target is provably live — keep its
        // row byte-identical.  On a stale/foreign/dead reference the funnel
        // already latched WARN + SCHED+29 with a safe payload; emitting a
        // second row here would re-read fields of a reclaimed block.
        if (err == errors::SCHED_ERR_REMOTE_CURRENT) {
            // Issue #234: refusal code enters the ring (canonical SCHED nr).
            log::dmesg_push_sev(
                log::ErrorSubsystem::SCHED,
                log::kDmesgBase_SCHED + static_cast<uint64_t>(err),
                log::LogSeverity::WARN, task.name, task.id);
        }
        kernel::Logger::warn("sched: terminate refused (err=%u)",
                             static_cast<unsigned>(err));
        // Issue #737: a self-terminating task (entry trampoline) whose
        // terminate_err was refused because another context already marked it
        // TERMINATED and removed it from the live tables has no switch-away
        // arm -- terminate_err's live self-current path never ran.  Leaving
        // it as the published current would wedge the AP in the trampoline
        // hlt loop and trip the next snapshot boundary.  Arm the switch-away
        // here; switch_away_from_terminating is safe on a TERMINATED,
        // already-unregistered current (it enqueues nothing and targets the
        // own idle / next ready task).
        if (&task == current_task() &&
            task.state == TaskState::TERMINATED) {
            switch_away_from_terminating(task);
        }
    }
}

}  // namespace kernel
