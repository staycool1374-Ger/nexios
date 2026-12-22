#pragma once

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

/// @file scheduler.hpp
/// @brief Rate-monotonic scheduler for task management and dispatching.

#include <types.hpp>
#include <kernel/task/task.hpp>
#include <kernel/ipc/death_notify.hpp>
#include <kernel/task/scheduler_config.hpp>
#include <kernel/task/test_context.hpp>
#include <kernel/arch/cpu_context.hpp>
#include <kernel/arch/hal/irq_guard.hpp> // #718 INV-SAVE-OWNER-1 hook mask
#include <kernel/sync/spinlock.hpp>
#include <kernel/nexios_config.h>
#include <kernel/task/scheduler_errors.hpp>
#include <kernel/task/task_errors.hpp>
#include <kernel/task/tcb_control_errors.hpp>
#include <kernel/task/ready_queue_manager.hpp>
#include <kernel/task/deadline_list.hpp>
#include <kernel/task/all_tasks_registry.hpp>
#include <kernel/task/scheduler_lock_guard.hpp>

namespace kernel {

// Forward declarations of the per-CPU deferred-switch arrays (defined in
// global_state.cpp).  Needed before class Scheduler because SwSlots and
// routing helpers reference them.
extern "C" {
extern uint64_t *scheduler_save_rsp_to[CONFIG_MAX_CPUS];
extern uint64_t scheduler_load_rsp_from[CONFIG_MAX_CPUS];
extern uint64_t scheduler_load_cr3_from[CONFIG_MAX_CPUS];
extern uint64_t scheduler_load_tls_from[CONFIG_MAX_CPUS];
extern uint64_t scheduler_next_task_id[CONFIG_MAX_CPUS];
extern uint64_t scheduler_load_kstack_base[CONFIG_MAX_CPUS];
extern uint64_t scheduler_load_kstack_top[CONFIG_MAX_CPUS];
extern uint64_t scheduler_save_stack_base[CONFIG_MAX_CPUS];
extern uint64_t scheduler_save_stack_top[CONFIG_MAX_CPUS];
extern uint64_t scheduler_switch_generation[CONFIG_MAX_CPUS];
extern uint64_t scheduler_kernel_cr3;
extern bool scheduler_need_resched[CONFIG_MAX_CPUS];
extern uint64_t scheduler_force_apply[CONFIG_MAX_CPUS];
}

/// @brief POD snapshot of all per-CPU scheduler runtime (issue #25 C1).
///        Plain data; memcpy-safe.  Captured under quiesce + global lock.
struct SchedPerCpuPod {
    TaskControlBlock *current[CONFIG_MAX_CPUS]; ///< cpu_ctx currents
    uint64_t save_rsp_to[CONFIG_MAX_CPUS];      ///< as addresses
    uint64_t load_rsp_from[CONFIG_MAX_CPUS];
    uint64_t load_cr3_from[CONFIG_MAX_CPUS];
    uint64_t load_tls_from[CONFIG_MAX_CPUS];
    uint64_t next_task_id[CONFIG_MAX_CPUS];
    uint64_t load_kstack_base[CONFIG_MAX_CPUS];
    uint64_t load_kstack_top[CONFIG_MAX_CPUS];
    uint64_t save_stack_base[CONFIG_MAX_CPUS]; ///< #718 save window
    uint64_t save_stack_top[CONFIG_MAX_CPUS];
    uint64_t switch_generation[CONFIG_MAX_CPUS];
    uint64_t need_resched[CONFIG_MAX_CPUS]; ///< bool-sized
    TaskControlBlock *mbox_task[CONFIG_MAX_CPUS][4];
    uint64_t mbox_id[CONFIG_MAX_CPUS][4];
    uint64_t mbox_generation[CONFIG_MAX_CPUS][4];
    uint64_t mbox_count[CONFIG_MAX_CPUS];
};

/// @brief Test-only override for the NOTIFY_MONITOR action target PID.
///        When CONFIG_DEADLINE_MONITOR_PID == 0 (default), the deadline-miss
///        handler's action=4 path delivers SIGUSR1 to the task whose id equals
///        this value instead.  PfA-A: this now lives in the injected
///        TestContext (TestContext::deadline_monitor_pid); see
///        Scheduler::get_test_context().  Harmless in production (0).

/// @brief Preemptive, rate-monotonic scheduler managing up to MAX_TASKS tasks.
/// @note Scheduler is tick-driven and supports periodic and aperiodic tasks.
/// @brief Release-hook park service (issue #582 §4.4 S1, INV-PARK-2).
///        Called from SchedulerLockGuard's dtor/unlock AFTER lock_.unlock(),
///        only when the decremented depth reached 0.  Never runs a park
///        body unless the full five-term discriminator admits; otherwise
///        the latch is retained for the tick.  Defined in scheduler_tick.cpp
///        (needs resched_park_until_dispatched); declared here (ahead of the
///        guard's use sites below) so the guard header sees it without an
///        include cycle.
void scheduler_park_service_latch() noexcept;

namespace sched_switch {
/// @brief #718 INV-SAVE-OWNER-1: per-hart discard save word accessor.
uint64_t *discard_save_target(uint64_t cpu) noexcept;
/// @brief Re-point a pending arm whose save window excludes the live RSP
///        of @p cpu to the discard word (bounded, lock-free, IRQ-masked
///        internally).  No-op when no arm or already discard.
void validate_pending_save_owner_cpu(uint64_t cpu, uint64_t live_rsp) noexcept;
/// @brief Same for the calling CPU with its live RSP.
void validate_pending_save_owner_local() noexcept;
} // namespace sched_switch

class Scheduler {
  public:
    /// @brief Initialises the scheduler and creates the idle task.
    /// @param cfg Boot-time configuration injected from kernel_init (PfA-A).
    ///        Defaults match the pre-refactor behaviour.
    static void init(const SchedulerConfig &cfg = SchedulerConfig{});
    /// @brief Error-returning overload for init().
    [[nodiscard]] static errors::SchedulerError init_err(
        const SchedulerConfig &cfg = SchedulerConfig{});

    /// @brief Injects the test-runner context (PfA-A).  Production keeps
    ///        nullptr so all test flags resolve to false; the harness sets it
    ///        for the duration of a test cycle and clears it afterwards.
    static void set_test_context(TestContext *ctx) noexcept {
        test_context_ = ctx;
    }
    /// @brief Returns the injected test context, or nullptr.
    static TestContext *get_test_context() noexcept {
        return test_context_;
    }

    /// @brief Finds a task by its ID (hash table, O(1) amortized).
    /// @param id Task ID to find.
    /// @return Pointer to the TaskControlBlock, or nullptr.
    static TaskControlBlock *find_task(uint64_t id) noexcept;

    /// @brief Range-gate for externally-supplied task IDs (issue #374).
    ///        Rejects TASK_INVALID and never-issued IDs (>= the monotonic
    ///        allocation high-water) WITHOUT probing.  Stale-but-issued IDs
    ///        PASS — liveness is the probe's job (find_task() → nullptr).
    ///        INTERNAL callers with rewound counters (reboot_from_table,
    ///        snapshot restore) must NOT use this gate.
    /// @param id Task ID to range-check.
    /// @return True when the ID was issued at some point.
    [[nodiscard]] static bool validate_id(uint64_t id) noexcept;

    /// @brief Register a task in scheduler tables without making it runnable.
    ///        Registers in all_tasks_, deadline_list_, and id_table_ so the task
    ///        is findable via find_task(), but does NOT enqueue in the ready
    ///        queue.  The task's state must NOT be READY — use for test tasks
    ///        that need setup before they can run.
    static void register_task(TaskControlBlock &task);

    /// @brief Adds a task to the scheduler's run queue.
    /// **Fixtures only (issue #636).** Production code SHALL publish
    /// runnable tasks via add_task_err; this overload is confined to the
    /// test tree (and src/lib/test.cpp) and is statically enforced by
    /// tools/validate_style.py (admission_path). Retains advisory
    /// warn-only LUB logging for fixture observability. See deadline.md I-8.
    /// Issue #736: a remote target CPU is kicked with the arch reschedule
    /// IPI after the scheduler lock is released.
    /// @param task Reference to the task to add.
    static void add_task(TaskControlBlock &task);
    /// @brief Error-returning overload for add_task().
    /// Issue #736: a remote target CPU is kicked with the arch reschedule
    /// IPI after the scheduler lock is released (same contract as add_task).
    /// @return SCHED_ERR_OK on success, SCHED_ERR_TABLE_FULL if task table is
    /// full,
    ///         SCHED_ERR_DUPLICATE_ID if task ID already exists.
    ///         Issue #20: additionally SCHED_ERR_WCET_INVALID (WCET exceeds
    ///         period or period untracked) and SCHED_ERR_ADMISSION_DENIED
    ///         (Liu-Leyland bound would be exceeded).  Denial happens BEFORE
    ///         any table/queue/tracker mutation (zero side effects); the
    ///         caller owns the TCB and retries later (defer) or frees it.
    ///         This is the enforced admission path — the void add_task()
    ///         below retains advisory warn-only semantics for legacy callers
    ///         that cannot fail.
    [[nodiscard]] static errors::SchedulerError add_task_err(TaskControlBlock &task);
    /// @brief Issue #20: WCET validity for one task (allocation-free, no
    ///        logging).  Caller must hold scheduler_lock_.
    /// @return SCHED_ERR_OK, or SCHED_ERR_WCET_INVALID when an explicit
    ///         WCET exceeds its period or is set on an untracked task.
    static errors::SchedulerError
    check_wcet_locked(const TaskControlBlock &task) noexcept;
    /// @brief Issue #20: true when t is excluded from the LUB numerator
    ///        (idle, corrupt-magic, edf-exempt, aperiodic/NO_PERIOD, or
    ///        zero deadline — mirrors the I-4 untracked rule).
    static bool admission_exempted(const TaskControlBlock &task) noexcept;
    /// @brief Issue #20: Liu-Leyland utilization including the candidate.
    ///        Caller must hold scheduler_lock_.  Allocation-free integer
    ///        math, no logging.  The candidate's own live entry (if any)
    ///        is skipped so re-checks never double-count.
    /// @param out_util Total scaled utilization (may be nullptr).
    /// @param out_bound LUB bound for the resulting task count (may be null).
    /// @return SCHED_ERR_OK, SCHED_ERR_WCET_INVALID, or
    ///         SCHED_ERR_ADMISSION_DENIED.
    static errors::SchedulerError
    admission_check_locked(const TaskControlBlock &candidate,
                           uint64_t *out_util, uint32_t *out_bound) noexcept;
    /// @brief Issue #23: partitioned-EDF LUB bound for one CPU.  Identical
    ///        to admission_check_locked except only tasks with
    ///        queue_target(t) == cpu (modulo MAX_CPUS) enter the numerator;
    ///        the candidate is always counted (on cpu).  Caller must hold
    ///        scheduler_lock_.  Allocation-free, no logging.  This is the
    ///        hook a future CPU-pinning mode (#167) will reuse.
    [[nodiscard]] static errors::SchedulerError admission_check_cpu_locked(
        const TaskControlBlock &candidate, uint64_t cpu, uint64_t *out_util,
        uint32_t *out_bound) noexcept;

    /// @brief Removes a task from the scheduler's run queue.
    /// @param task Reference to the task to remove.
    static void remove_task(TaskControlBlock &task);

    /// @brief Best-effort unregister of a TCB from the scheduler's live tables.
    /// Used by TaskControlBlock::cleanup() so that every free path (delete,
    /// MemPool::free, reaper) unregisters — preventing dangling
    /// tasks_[]/id_table_ entries that alias a later allocation (use-after-free
    /// in add_task). Uses try_lock: if the scheduler lock is already held by
    /// the current context (e.g. reap_orphans, which unregisters manually),
    /// this returns false and does nothing. Callers should disable IRQs around
    /// this so the timer ISR (on_tick) cannot transiently hold the lock and
    /// cause a skip.
    /// @return true if the lock was taken (and removal attempted), false if it
    /// was already held by the current context.
    static bool unregister_task(TaskControlBlock &task) noexcept;
    /// @brief Error-returning overload for remove_task().
    /// @return SCHED_ERR_OK on success, SCHED_ERR_NOT_FOUND if task not in
    /// table.
    [[nodiscard]] static errors::SchedulerError remove_task_err(TaskControlBlock &task);

    /// @brief Returns the currently running task (RSP-authoritative).
    /// @return Pointer to the current TaskControlBlock.
    static TaskControlBlock *current_task() noexcept;
    /// @brief Returns the total number of managed tasks.
    /// @return Task count.
    static uint64_t task_count() noexcept;
    /// @brief Returns the task at a given index in the task array.
    /// @param index Index into the task array.
    /// @return Pointer to the TaskControlBlock, or nullptr.
    static TaskControlBlock *task_at(uint64_t index) noexcept;

    /// @brief DEBUG-only (#019/#020): returns true if the given block address
    ///    is still referenced by the scheduler's id_table_ (a stale entry
    ///    pointing at a freed TCB).  Used by TaskControlBlock::create() to
    ///    catch TCB-blocks being reused while still aliased by the id table.
    static bool debug_id_table_references(void *block) noexcept;

    /// @brief Called on each timer tick; updates scheduling state.
    static void on_tick() noexcept;

    /// @brief Debugger deferred-stop park (issue #225, spec
    ///        docs/specs/debugd.md §4). Records the interrupted PC for
    ///        this CPU; rate_monotonic_schedule() parks current when it
    ///        carries a stop request, is RUNNING, and the recorded PC is
    ///        a user VA (a user-mode boundary by construction: nested
    ///        ticks and trampolines record kernel PCs and are skipped
    ///        for a later tick). Called from each arch's timer handler
    ///        before on_tick()/ap_tick(). Lock-free single-u64 store
    ///        (own CPU writes, own CPU tick reads); a nested tick that
    ///        overwrites it with a kernel PC fails closed toward
    ///        skipping. Never parks non-RUNNING tasks (their frames
    ///        are stable and readable without parking). AP ticks share
    ///        the path (user tasks are CPU0-pinned per #25 C1, so the
    ///        check is naturally dormant elsewhere).
    /// @param interrupted_pc PC at interrupt time (rip/sepc/elr).
    static void note_debug_tick_pc(uint64_t interrupted_pc) noexcept;

    /// @brief Debugger detach resume (issue #225). Task-context only:
    ///        takes IrqGuard + scheduler_lock_, clears a parked stop and
    ///        re-queues the target as READY. No-ops unless the target is
    ///        still debugger-parked and BLOCKED (other BLOCKED channels
    ///        keep their waiter).
    static void debugger_resume(TaskControlBlock &tgt) noexcept;

    /// @brief Debugger fault-stop park (issue #226). ISR-safe (takes
    ///        scheduler_lock_ like switch_away_from_terminating, which the
    ///        caller invokes after): re-checks the debugger binding, latches
    ///        the stop kind/VA, marks BLOCKED + parked, dequeues from the
    ///        ready queue, flags the U-frame slot. Returns false when the
    ///        target detached mid-flight (caller applies the default
    ///        disposition instead).
    /// @param kind StopKind numerics (fault/breakpoint/step).
    /// @param va Fault address or stop VA.
    static bool debug_park_stop(TaskControlBlock &tgt, uint64_t kind,
                               uint64_t va) noexcept;

    /// @brief Forces a reschedule — selects the next task and sets
    /// up context switch.
    /// Post-condition contract (F1 #545, INV-4a):
    /// - C1 (RUNNING/READY/TERMINATED caller): arm-only return, zero
    ///   additional latency.  Yield loops (e.g. ipc_blocking's
    ///   `while (state != TERMINATED) reschedule();`) are unchanged.
    /// - C2 (BLOCKED caller, park gate satisfied): returns only when the
    ///   caller is no longer BLOCKED (woken, possibly after dispatches).
    ///   Never returns to a caller that is still BLOCKED and the runner.
    /// - C3 (BLOCKED caller, gate denied): status-quo-ante arm-only
    ///   return; the caller handles it exactly as before.
    /// - C4: IRQ state at return == entry; no scheduler_lock_; no
    ///   allocation; `in_ready_queue_` untouched by the park.
    /// - C5: single-task guest, null/invalid current, CONFIG_TICK_HZ==0,
    ///   idle task, test harness: never park.
    /// - C6: the deferred-switch arm and dispatch step are untouched.
    /// Requires: no held tracked spinlock, no live IrqGuard (park denied
    /// otherwise); not callable from a hardware ISR (deny → C3).
    static void reschedule() noexcept;

    /// @brief Attempt a direct switch to the highest-priority ready task
    ///        (M3, F3/Q3: Call/REPLY_RECV fast path).  Arms ONLY via the
    ///        single publisher switch_to_task() (H2 single-writer); never
    ///        publishes slots itself.  Fail-closed: returns false on any
    ///        unsatisfied precondition (arm in flight, hardware-ISR
    ///        context, live caller guard, held scheduler or tracked lock,
    ///        no dispatchable candidate) and the caller keeps the tick
    ///        path.  ISR admission is the shared #583 predicate: task
    ///        context, an owner-verified own syscall-trap level
    ///        (arch::in_syscall_trap_level()) or the IF==1 proof are
    ///        admitted; see direct_switch_isr_context_denied().
    ///        The caller (BLOCKED+dequeued, no locks held — INV-C1/INV-4b)
    ///        fires the arch apply trigger after a true return; the trap
    ///        epilogue applies the arm at its own depth - depth 1 at the
    ///        syscall tail or depth 2 at a nested timer/self-trigger
    ///        epilogue (INV-MK-5: never applied inline).
    static bool try_direct_switch(TaskControlBlock &cur) noexcept;

    /// @brief Hardware-ISR-context refusal conjunct for the M3 direct
    ///        switch (#645, shared with the park gates, #583): forwards the
    ///        single IsrContext definition
    ///        arch::isr_context_park_denied(entry_if).  False in task
    ///        context (own nesting == 0), at a genuine own syscall-trap
    ///        level (INV-NEST-3: owner+generation+depth matched; x86_64/
    ///        riscv64 own frame; aarch64 nesting is vacuously 0) and
    ///        whenever entry_if is true (INV-MK-4).  True for hardware
    ///        ISRs, nested ISRs inside a syscall trap, and stale nesting
    ///        with IF=0.
    /// @param entry_if Single interrupt-enable sample taken by the caller
    ///        immediately before this check (never re-read inside).
    /// @return true when the caller must not arm from this context
    ///         (fail-closed: keep the tick path).
    [[nodiscard]] static bool
    direct_switch_isr_context_denied(bool entry_if) noexcept;

    /// @brief Direct-switch oracles snapshot (issue #556, M3 hardening).
    ///        One exact counter per try_direct_switch decision site
    ///        (INV-DS-4: post-decision, relaxed atomics, DEBUG-only, never
    ///        read by any gate). Field semantics = exact site; see the
    ///        note() call sites in scheduler_switch.cpp.
    struct DirectSwitchOracles {
        uint64_t attempted;
        uint64_t armed;
        uint64_t refused_in_flight;
        uint64_t refused_isr;
        uint64_t refused_irq_guard;
        uint64_t waived_depth_guard;
        uint64_t refused_sched_lock;
        uint64_t refused_lock_contract;
        uint64_t refused_no_candidate;
        uint64_t refused_not_dispatchable;
        uint64_t unexpected_unmarked;
    };
    /// @brief Lock-free snapshot of all eleven oracles (test/diagnostic).
    [[nodiscard]] static DirectSwitchOracles
    read_direct_switch_oracles() noexcept;
    /// @brief Test-only reset of all eleven oracles (single rewind).
    static void reset_direct_switch_oracles_for_test() noexcept;

    /// @brief F1 diagnostics: reschedule() park denials of BLOCKED
    ///        callers (cumulative) and the last denial's gate bitmap
    ///        (bit N = gate condition N failed; task bits start at 8).
    static uint64_t resched_park_denied_count() noexcept;
    static uint64_t resched_park_denied_why() noexcept;
    /// @brief F1 diagnostics: reschedule() park entries (a BLOCKED
    ///        caller hlt-waited) and park wakeups (it observed a
    ///        non-BLOCKED state).  Entries >> denials means the park
    ///        engages; entries == 0 with denials > 0 means BLOCKED
    ///        callers always run on (the zombie window is open).
    static uint64_t resched_park_entries_count() noexcept;
    static uint64_t resched_park_wakeups_count() noexcept;
    /// @brief Public accessor for the global scheduler lock (M13 #190
    ///        wrapper classes take SchedulerLockGuard on it).
    static sync::SpinLock &scheduler_lock_ref() noexcept {
        return scheduler_lock_;
    }
    /// @brief True while this CPU holds scheduler_lock_ (issue #582
    ///        INV-APPLY-1 diagnostic conjunct: ISR epilogues must defer,
    ///        never apply, while set).  Always compiled (release-safe).
    static bool scheduler_lock_held() noexcept {
        return scheduler_lock_.is_locked_for_debug() != 0;
    }
    /// @brief Current scheduler_lock_ holder return address (issue #582
    ///        FailClosed dump; always-on diagnostic, null when free).
    static const void *scheduler_lock_holder() noexcept {
        return scheduler_lock_.holder_for_debug();
    }
    /// @brief Counts a legal arm-under-lock window (issue #582 B.3: the
    ///        try_direct_switch guard stays alive across switch_to_task's
    ///        IRQ-off publish).  Detection only — the arm itself is valid.
    static void note_arm_under_lock() noexcept;
    /// @brief Apply-gate deferrals since boot (issue #582 INV-APPLY-2).
    static uint64_t apply_defer_count() noexcept;
    /// @brief Arm save-owner re-points since boot (#718 INV-SAVE-OWNER-1).
    static uint64_t save_owner_rewrite_count() noexcept;
#if defined(CONFIG_DEBUG)
    /// @brief DEBUG test seam: the scheduler spinlock (#718 mailbox retry).
    static sync::SpinLock &scheduler_lock_for_test() noexcept {
        return scheduler_lock_;
    }
    /// @brief DEBUG test seam: publish a wake to @p cpu (#718 mailbox retry).
    static void mailbox_publish_for_test(uint64_t cpu,
                                         TaskControlBlock &task) noexcept;
#endif
    /// @brief Post-CAS generation changes (accepted residual window, #718).
    static uint64_t save_owner_postcas_mismatch_count() noexcept;
    /// @brief Apply-gate stuck warnings since boot (one-shot per arm).
    static uint64_t apply_defer_warn_count() noexcept;
    /// @brief Apply-gate lock-free re-arms since boot (INV-APPLY-2 r5).
    static uint64_t apply_defer_rearm_count() noexcept;
    /// @brief Apply-gate fail-closed trips since boot (INV-APPLY-2 r2).
    static uint64_t apply_defer_failclosed_count() noexcept;
    /// @brief Terminate-path publishes under a held lock (issue #582 B.3,
    ///        detection only — no recovery, never fatal here).
    static uint64_t term_hold_count() noexcept;
    /// @brief Legal direct-switch arms published under the guard (#582 B.3).
    static uint64_t arm_under_lock_count() noexcept;
    /// @brief Denies that hit a force-armed arm (issue #582 INV-APPLY-3,
    ///        deny-and-rearm — the force bit is kept, never overridden).
    static uint64_t force_denied_count() noexcept;
    /// @brief BLOCKED reschedule() calls observed holding scheduler_lock_
    ///        (issue #582 §4.8, DEBUG-only log+count, never a panic).
    static uint64_t resched_lock_blocked_count() noexcept;
    /// @brief Latch arms since boot (issue #582 INV-PARK-2).
    static uint64_t lockpark_arm_count() noexcept;
    /// @brief Live covered-tick count on @p cpu (monotonic per latch).
    static uint64_t lockpark_covered_ticks(uint64_t cpu) noexcept;
    /// @brief Max observed covered-ticks (issue #582 §4.6 witness).
    static uint64_t lockpark_covered_ticks_max() noexcept;
    /// @brief Hook-delivered parks (release-path service, issue #582 S1).
    static uint64_t lockpark_serviced_hook_count() noexcept;
    /// @brief Tick-delivered dispatches (issue #582 S2, pre-RMS clear).
    static uint64_t lockpark_serviced_tick_count() noexcept;
    /// @brief Silent stale clears (rule 1: dead/recycled target).
    static uint64_t lockpark_stale_cleared_count() noexcept;
    /// @brief Silent woke clears (rule 2: target left BLOCKED).
    static uint64_t lockpark_woke_cleared_count() noexcept;
    /// @brief FailClosed trips (rule 5: covered >= limit, SCHED+17).
    static uint64_t lockpark_escalated_count() noexcept;
    /// @brief Stuck warnings (rule 6: SCHED+18, one-shot per latch).
    static uint64_t lockpark_warn_count() noexcept;
    /// @brief Tick re-arms (rule 4: retained, clock preserved).
    static uint64_t lockpark_rearm_count() noexcept;
    /// @brief Hook retains (discriminator failed, latch kept for the tick).
    static uint64_t lockpark_pending_count() noexcept;
    /// @brief Latch class on @p cpu (diagnostic-only, issue #582 §4.3:
    ///        never read by any gate/service/escalation/panic path).
    static uint64_t lockpark_latch_class(uint64_t cpu) noexcept;
    // Per-counter oracles removed — use read_sched_oracles() (SchedOracles family, #609).
    /// @brief Test-isolation reset for the apply-gate state (issue #582
    ///        B.2: defer windows, warned latches, all §B counters).
    ///        QE-owned wiring in test_isolate.cpp; defined here (production).
    static void scheduler_apply_gate_reset_for_test() noexcept;
    /// @brief Test-isolation reset for the park latch + counters (#582 §4).
    static void lockpark_reset_for_test() noexcept;
    /// @brief Snapshot/quiesce reset for deferred-kill intents (issue #516
    ///        INV-K8a).  Drops count + all three record slots, never
    ///        publishes.  QE-owned wiring in test_isolate.cpp; defined in
    ///        scheduler_lifecycle.cpp (production).
    static void reset_deferred_kills_for_test() noexcept;
    // runq_desync_reset_for_test removed — use reset_sched_oracles_for_test() (#609).
    /// @brief Count one already-queued enqueue refusal (issue #582 §5.5).
    ///        Called from the typed enqueue refusal path (RQM or Scheduler).
    static void note_rqm_enqueue_refused_already() noexcept;
    /// @brief Count one invalid-TCB enqueue refusal (issue #582 §5.5).
    static void note_rqm_enqueue_refused_invalid() noexcept;
    /// @brief Count one hint-miss forced clear (issue #582 §5.5).
    static void note_runq_desync_forced_clear() noexcept;
    /// @brief Count one restore_level failure rebuilt from all_tasks_.
    static void note_restore_drop_rebuilt() noexcept;
    /// @brief Count one ready link/flag desync observation (INV-RQ-3).
    static void note_runq_link_flag_desync() noexcept;
    /// @brief Count one EDF stale-head force-drop (issue #600 Part 3,
    ///        INV-RQ-5). Called from the dispatch/peek path (lock state
    ///        varies — atomic increment); throttled warn + op-ring dump
    ///        on the first, like the stranded-READY rescues.
    /// @param id Best-effort head id for the diagnostic line (untrusted
    ///        when the head failed magic; the (n=) counter is the oracle).
    static void note_edf_chain_drop(uint64_t id) noexcept;
    /// @brief Count one EDF chain-cycle fail-closed nuke (issue #600
    ///        Part 3, INV-RQ-5). Unconditional ERROR + op-ring dump:
    ///        a cycle is never healthy.
    static void note_edf_chain_cycle() noexcept;
    /// @brief Count one EDF unreachable-from-head observation (issue #601,
    ///        INV-RQ-6). Twice-confirmed, detection-only. Throttled warn
    ///        1st/STRANDED_RESCUE_WARN_EVERY + op-ring dump on first.
    static void note_edf_unreachable(uint64_t id, uint64_t cpu) noexcept;
    /// @brief Typed enqueue-refusal handling (issue #582 INV-RQ-2): the TCB
    ///        is byte-identical (API guarantee).  Counts + one-shot ERROR
    ///        with caller ra; the tick sweep rescues + counts.  No-op when
    ///        the result is Linked.  Called from every RQM::enqueue site.
    /// @param result The typed enqueue outcome.
    /// @param tcb The refused (untouched) task.
    /// @param prio The attempted level (for the diagnostic line).
    static void note_runq_enqueue_outcome(
        ReadyQueueManager::RunqEnqueueResult result,
        const TaskControlBlock &tcb, uint64_t prio) noexcept;

    /// @brief Change a task's scheduling priority at runtime.
    /// Re-buckets the task in the O(1) ready queue (if queued) so the change
    /// takes effect on the next tick, and updates base_priority.  Task
    /// context only: takes scheduler_lock_ (blocking) + IrqGuard (issue
    /// #25 C1 — remote queues are written only under the lock).
    /// @param task Target TCB.
    /// @param new_prio New scheduling priority.
    static void set_priority(TaskControlBlock &task,
                             uint64_t new_prio) noexcept;
    /// @brief Set a task's CPU affinity mask (issue #25 C1).  Bit N =
    ///        may run on CPU N.  Task-context only (takes scheduler_lock_;
    ///        documented NOT-ISR-safe).  Runs inside the quiesce window so
    ///        the lock-free AP current-apply path cannot race the check.
    ///        Empty mask clamps to CPU0 (+warn); user tasks force CPU0
    ///        (shared-TSS limitation); bits beyond up-CPUs clamp (+warn);
    ///        tasks running on another CPU are refused (warn).
    ///        Legacy warn-only wrapper around set_affinity_err (issue #23):
    ///        denial (destination-CPU bound) is logged and swallowed here;
    ///        fallible callers (syscall) must use set_affinity_err.
    /// @param task Target TCB.
    /// @param mask Affinity bitmask.
    static void set_affinity(TaskControlBlock &task, uint64_t mask) noexcept;
    /// @brief Fallible affinity move with destination-CPU admission probe
    ///        (issue #23, partitioned EDF).  Same clamp/refuse/move
    ///        machinery as set_affinity, plus: when the effective target
    ///        differs and the task is non-exempt, the destination partition
    ///        bound is probed BEFORE any mutation — denial returns
    ///        SCHED_ERR_ADMISSION_DENIED (or WCET_INVALID) with mask,
    ///        queues, EDF lists and tracker untouched.  Exempt moves are
    ///        always allowed.  This is the hook a future CPU-pinning mode
    ///        (#167) will reuse.
    /// @return SCHED_ERR_OK (moved or no-op), SCHED_ERR_ADMISSION_DENIED,
    ///         SCHED_ERR_WCET_INVALID.
    static errors::SchedulerError
    set_affinity_err(TaskControlBlock &task, uint64_t mask) noexcept;
    /// @brief Fallible TLS-base store (issue #74). Takes IrqGuard +
    ///        scheduler_lock_ (NOT ISR-safe); stores task.tls_base_ and, when
    ///        the target IS the running task, live-loads the register after
    ///        unlock (x86_64 FS_BASE, aarch64 TPIDR_EL0, riscv64 tp) — the
    ///        §13 crt0 TLS_SET-then-use sequence has no preemption between.
    ///        IrqGuard stays alive across the gate + live write (no preemption
    ///        window). Never touches scheduler_lock_ callers' state.
    /// @param task Target TCB (already validated by the caller).
    /// @param base User VA, 0 = unset.
    /// @return SCHED_ERR_OK, SCHED_ERR_NO_CURRENT.
    static errors::SchedulerError
    set_tls_base_err(TaskControlBlock &task, uint64_t base) noexcept;

    /// @brief RT load balancer tick (issue #61): migrate queued
    ///        aperiodic kernel tasks from the busiest up-CPU to the
    ///        idlest when depths differ beyond BALANCER_THRESHOLD.
    ///        BSP-only (AP ticks are dispatch-only); quiesce window +
    ///        try_lock (never blocks — contention skips the tick).
    ///        Takes its own IrqGuard (ISR-safe: restores IF=0 in ISRs).
    ///        Production cadence comes from the on_tick tail (non-test
    ///        runs only); tests call it directly under IrqGuard.
    static void balancer_tick() noexcept;
    /// @brief Queued-task depth of CPU c's ready queue (issue #61).
    ///        Caller must hold scheduler_lock_ or have IF=0.
    static uint64_t queue_depth(uint64_t cpu) noexcept;
    /// @brief Balancer moves sourced from CPU c since boot (issue #61).
    static uint64_t migration_count(uint64_t cpu) noexcept;
    /// @brief Current affinity mask of @p task (constraint, not
    ///        placement — the balancer re-pins toward balance).
    static uint64_t get_affinity(const TaskControlBlock &task) noexcept;
    /// @brief Fill @p out with @p task's execution-time accounting (issue
    ///        #21).  Takes IrqGuard + scheduler_lock_; charges the task
    ///        first when it is the running task so the sample includes time
    ///        up to the call (charge-before-read).
    static void read_times(TaskControlBlock &task, TaskTimes &out) noexcept;
    /// @brief Force a task's dispatch class (issue #19, global EDF with
    ///        exemptions).  EDF without a finite deadline is refused
    ///        (fail-closed).  Migrates live queue membership to the new
    ///        eligibility; the running current re-routes on next enqueue.
    /// @return True on success, false when EDF was requested without a
    ///         finite deadline.
    static bool set_sched_policy(TaskControlBlock &task,
                                 SchedPolicy policy) noexcept;
    /// @brief Exempt (or un-exempt) a task from EDF dispatch (issue #19).
    ///        Migrates live queue membership like set_sched_policy, so a
    ///        task exempted after queueing is never stranded.
    static void set_edf_exempt(TaskControlBlock &task, bool exempt) noexcept;
    /// @brief Deadline-monotonic priority assignment (issue #19): shorter
    ///        relative deadline maps to a higher fixed priority inside the
    ///        DM band (CONFIG_DM_PRIO_MIN..MAX).  Aperiodic tasks are not
    ///        assignable (no-op).  Re-buckets/re-sorts immediately.
    static void assign_deadline_priority(TaskControlBlock &task) noexcept;
    /// @brief True for real-time tasks (strict period set, issue #61).
    ///        Periodic tasks never migrate; NO_PERIOD/aperiodic may.
    static bool is_rt_task(const TaskControlBlock &task) noexcept;
    /// @brief Number of CPUs eligible for placement (BSP + booted APs).
    static uint64_t up_cpu_count() noexcept;
    /// @brief Reset balancer migration counters (test isolation).
    static void reset_migration_counts() noexcept;
    // Per-counter rescue oracles removed — use read_sched_oracles()/reset_sched_oracles_for_test() (SchedOracles family, #609).

    /// @brief Consolidated oracles snapshot (issue #609, C4 addendum).
    ///        Single-family readout for the twelve violation oracles (#601).
    struct SchedOracles {
        uint64_t stuck_rescue;
        uint64_t flagged_orphan_rescue;
        uint64_t edf_orphan_rescue;
        uint64_t runq_nowhere_linked;
        uint64_t edf_chain_drop;
        uint64_t link_flag_desync;
        uint64_t desync_forced_clear;
        uint64_t restore_drop_rebuilt;
        uint64_t enqueue_refused_already;
        uint64_t enqueue_refused_invalid;
        uint64_t ipc_wake_rescue;
        uint64_t edf_unreachable;
    };
    /// @brief Lock-free snapshot of all twelve oracles (test/diagnostic only).
    static SchedOracles read_sched_oracles() noexcept;
    /// @brief Test-only reset of all twelve oracles (single rewind).
    static void reset_sched_oracles_for_test() noexcept;
    /// @brief EDF membership audit (issue #601, INV-AUDIT-1..5): read-only
    ///        full-registry walk proving every in_edf_queue_ task is
    ///        reachable from its CPU head; twice-confirmed residue counts
    ///        via note_edf_unreachable. Detection-only, never mutates.
    ///        Cadence: EDF_MEMBERSHIP_AUDIT_PERIOD ticks (~0.64 s at 100 Hz).
    static void edf_membership_audit() noexcept;

    /// @brief Clear every task's #578 park-test membership (seam teardown).
    ///        Bounded validity-guarded walk under scheduler_lock_.
    static void clear_park_test_members() noexcept;
    /// @brief Depth spread that triggers migration (issue #61).
    static constexpr uint64_t BALANCER_THRESHOLD = 2;
    /// @brief Migration cap per tick (issue #61, RT budget bound).
    static constexpr uint64_t BALANCER_MAX_MIGRATIONS_PER_TICK = 2;
    /// @brief Production balancer cadence in BSP ticks (issue #61).
    static constexpr uint64_t BALANCER_TICK_PERIOD = 10;

    /// @brief Reaps orphan TERMINATED tasks (no parent to WAITPID them).
    ///        Single-pass scan: identifies all eligible tasks, destroys them
    ///        without compaction, then compacts the task array once at the end.
    ///        If the idle task is reaped it is immediately recreated and placed
    ///        at index 0 of the compacted array.
    static void reap_orphans() noexcept;

    /// @brief Terminates and removes all non-idle tasks from the scheduler.
    ///        Called after the boot-time test suite to clean up test leftovers
    ///        before production tasks (shell, idle) are created.
    static void cleanup_test_tasks() noexcept;

    /// @brief Stores a pointer to the shell task.
    static void set_shell_task(TaskControlBlock *task) noexcept {
        shell_task_ptr_ = task;
    }

    /// @brief Stores a pointer to the harness (init_task, PID 1) — the task
    ///        that runs the test-cycling code.  Used by rate_monotonic_schedule
    ///        to exempt the harness from preemption during the test cycle
    ///        (BUGS.md#021), while still allowing it to yield voluntarily.
    static void set_harness_task(TaskControlBlock *task) noexcept {
        harness_task_ptr_ = task;
    }

    /// @brief Returns the harness (init_task) TCB, or nullptr if not set.
    static TaskControlBlock *get_harness_task() noexcept {
        return harness_task_ptr_;
    }
    /// @brief Create the idle task for CPU cpu (issue #25 C1).  Called
    ///        once per AP from bring_up() on the BSP (single-threaded;
    ///        allocators have no SMP exclusion — the AP adopts, never
    ///        creates).  Takes scheduler_lock_ (blocking, IF=0 on the
    ///        BSP path).  Registers in all_tasks_/id_table_, READY but
    ///        NOT queued (fallback like the BSP idle).  Returns nullptr
    ///        on OOM (caller panics — boot has no fallback).
    static TaskControlBlock *create_ap_idle(uint64_t cpu) noexcept;

    /// @brief Suppress or re-enable the "task terminated" log message.
    ///        Used by reboot_from_table() during intentional teardown.
    static void set_suppress_terminated_log(bool v) noexcept {
        suppress_terminated_log_ = v;
    }

    /// @brief Increments the sporadic server task counter (called from
    /// init_sporadic_server).
    static void inc_sporadic_count() noexcept {
        if (sporadic_task_count_ < MAX_TASKS)
            __atomic_add_fetch(&sporadic_task_count_, 1UL, __ATOMIC_RELAXED);
    }
    /// @brief Decrements the sporadic server task counter (called from
    /// cleanup).
    static void dec_sporadic_count() noexcept {
        if (sporadic_task_count_ > 0)
            __atomic_sub_fetch(&sporadic_task_count_, 1UL, __ATOMIC_RELAXED);
    }
    /// @brief Returns the current sporadic server task count.
    static uint64_t sporadic_count() noexcept {
        return sporadic_task_count_;
    }

    /// @brief Marks a task as READY and adds it to the O(1) ready queue.
    ///        Call this instead of directly setting `task.state = READY`
    ///        to keep the ready-queue bitmap in sync.
    static void set_task_ready(TaskControlBlock &task) noexcept;
    /// @brief Lock-held READY mark helper (no reentrant scheduler_lock_
    ///        take; guarded by mark_ready_guarded).  Used by the tick scan
    ///        inside the adopted lock and by locked delivery paths.
    static void set_task_ready_locked(TaskControlBlock &task) noexcept;
    /// @brief F4 admin stop: park a live task (issue #557, INV-ADM-1..16).
    ///        Task-context only (ENSURE depth 0 + IrqGuard +
    ///        SchedulerLockGuard, debugger_resume precedent).  READY ->
    ///        dequeue + park; BLOCKED -> park in place; RUNNING -> latch
    ///        admin_stop_requested for the tick deferred stop (OK only
    ///        when queue_target == own CPU, else BUSY); WAITING -> BUSY;
    ///        TERMINATED/REAPED -> DEAD; self -> SELF; debug-parked ->
    ///        BUSY; latch-armed -> BUSY.  Screens the per-task watchdog
    ///        (INV-ADM-11: latch expiry, disarm, bump gen) and removes
    ///        the deadline node (pause scanned by INV-ADM-16).
    /// @param target Live, validated target (authority checked by caller).
    /// @return TCBCTL_ERR_* typed outcome (OK on park or deferred latch).
    static errors::TcbCtlError
    admin_suspend_err(TaskControlBlock &target) noexcept;
    /// @brief F4 admin stop: resume a parked task (issue #557).  Same
    ///        envelope as suspend.  !parked -> NOT_SUSPENDED; dead ->
    ///        DEAD.  Shifts deadline + watchdog by the suspension
    ///        (saturating, INV-ADM-11/16), clears the latch BEFORE any
    ///        enqueue, then READY + enqueue when the latch says so.
    /// @param target Live, validated target (authority checked by caller).
    /// @return TCBCTL_ERR_* typed outcome.
    static errors::TcbCtlError
    admin_resume_err(TaskControlBlock &target) noexcept;
    /// @brief F4 wake absorb (INV-ADM-1 layer a): if @p task is
    ///        admin-parked, latch admin_wake_pending (exactly once) and
    ///        report absorbed WITHOUT writing READY.  O(1), no lock;
    ///        DEBUG-warns unless IF=0 or scheduler_lock_ held.  Every
    ///        wake-decision site calls this BEFORE writing READY.
    /// @param task Wake candidate (any state).
    /// @return true when the wake was absorbed (caller skips), false
    ///         when the task is not parked (caller proceeds).
    static bool admin_absorb_wake(TaskControlBlock &task) noexcept;
    /// @brief True while @p task is admin-parked (ACQUIRE load).
    /// @param task Task to query.
    /// @return Parked state.
    static bool admin_parked_of(const TaskControlBlock &task) noexcept;
    /// @brief Absorbed wakes since boot (INV-ADM-1 layer-a oracle).
    static uint64_t adm_wake_absorbed_count() noexcept;
    /// @brief Structural-backstop refusals since boot (INV-ADM-1 layer
    ///        b).  Must-read-0 outside the dedicated negative test: any
    ///        firing proves a missed absorb site.
    static uint64_t adm_wake_backstop_count() noexcept;
    /// @brief Deferred RUNNING-target latches since boot (INV-ADM-9).
    static uint64_t adm_stop_deferred_count() noexcept;
    /// @brief Successful resumes since boot.
    static uint64_t adm_resumed_count() noexcept;
    /// @brief Watchdog pauses (suspend of an armed target, INV-ADM-11).
    static uint64_t adm_wdog_paused_count() noexcept;
    /// @brief Watchdog re-arms (resume of an armed target, INV-ADM-11).
    static uint64_t adm_wdog_rearmed_count() noexcept;
    /// @brief Deadline pauses (suspend of a periodic target,
    ///        INV-ADM-16).  Informational (not must-read-0).
    static uint64_t adm_deadline_paused_count() noexcept;
    /// @brief Test-isolation reset for the admin-stop counters (#557).
    ///        Production definition; QE wires the call in
    ///        test_isolate.cpp.
    static void admin_stats_reset_for_test() noexcept;
    /// @brief Tick deferred-stop consumer (INV-ADM-9): parks a RUNNING
    ///        target whose suspend latched admin_stop_requested.  Tick
    ///        context only (caller holds scheduler_lock_); the debugger
    ///        park block keeps precedence.  No-op unless the request is
    ///        set, the target is RUNNING, unparked by the debugger, and
    ///        the interrupted PC is below the user limit.
    /// @param current The running task on this CPU.
    /// @param tick_pc Interrupted PC recorded for this tick.
    static void admin_consume_deferred_stop(TaskControlBlock &current,
                                            uint64_t tick_pc) noexcept;
    /// @brief Deadline scan entry — runs in task context when the monitor
    ///        task is enabled.  Identical deadline detection logic as the
    ///        inline scan in on_tick() but can hold scheduler_lock_ and
    ///        perform inline KILL cleanup.  Guarded by
    ///        #if CONFIG_DEADLINE_MONITOR_TASK.
    static void scan_deadlines() noexcept;
    /// @brief Per-task watchdog expiry scan (issue #41): single bounded
    ///        pass over the task set; armed tasks past wdog_expiry_tick
    ///        are disarmed (one-shot, generation bumped) and handed to
    ///        watchdog_expiry_handler(). Caller holds IrqGuard only
    ///        (lock-free on_tick tail window, issue #369 T2a); `_locked`
    ///        is historical, not the global lock.
    static void scan_watchdogs_locked(uint64_t now) noexcept;
    /// @brief Fire a flagged stall's armed+expired watchdog (issues
    ///        #43/#285, P6-thin). Takes scheduler_lock_; re-check under
    ///        lock, generation handshake (issue #324 Tick 3: skips when
    ///        the vetted generation mismatches — the lock-free scan or
    ///        teardown disarmed first), disarm-first with generation
    ///        bump, pinned ring-only, same weak
    ///        watchdog_expiry_handler — all CONFIG_WATCHDOG_ACTION
    ///        dispositions preserved. Called from the idle escalation
    ///        seam with the vetted generation; the tick scan remains the
    ///        other firer.
    static void fire_stall_watchdog(TaskControlBlock &task,
                                     uint64_t now,
                                     uint64_t expect_gen) noexcept;
    /// @brief Ensures the deadline-monitor task exists and is valid.
    ///        Re-spawns it if the TCB was killed (e.g. by reload_daemon_tasks
    ///        during snapshot restore).  Safe to call multiple times.
    static void ensure_monitor() noexcept;
#if CONFIG_DEADLINE_MONITOR_TASK
    /// @brief Forces a fresh deadline-monitor task on the next ensure_monitor().
    ///        The monitor's TCB is killed by reboot_from_table (which rebuilds
    ///        the task table from g_task_defs and does not include the monitor);
    ///        s_monitor_task_ then dangles to a freed/reused block whose magic
    ///        reads are unreliable, so ensure_monitor()'s validity check can
    ///        wrongly decide the monitor still exists.  Resetting the pointer
    ///        forces a clean re-spawn.
    static void reset_monitor_task() noexcept { s_monitor_task_ = nullptr; }

    /// @brief Resets the scan-requested flag (used by snapshot_restore to
    ///        clear stale flags).
    static void reset_scan_requested() noexcept {
        __atomic_store_n(&s_scan_requested_, 0, __ATOMIC_RELEASE);
    }
    /// @brief Returns the deadline-monitor task pointer, or nullptr.
    static TaskControlBlock *get_monitor_task() noexcept {
        return s_monitor_task_;
    }
    /// @brief Entry point for the deadline-monitor task (priority 127).
    ///        Waits on an atomic handoff flag, calls scan_deadlines() when
    ///        woken by on_tick().  Only compiled when
    ///        CONFIG_DEADLINE_MONITOR_TASK > 0.
    static void monitor_task_entry() noexcept;
#endif // CONFIG_DEADLINE_MONITOR_TASK

    // The following are NOT monitor-specific and are consumed outside any
    // CONFIG_DEADLINE_MONITOR_TASK guard (issue #326): keep them unconditional
    // so a MONITOR=0 build compiles.
    /// @brief Verifies canary guards for a user task during context switch.
    ///        Called from scheduler hooks (isr_stubs.asm) when a user task
    ///        context is about to be restored.  Verifies the user segment
    ///        canaries are intact and reports trips in test mode or panics in
    ///        production.  Called from isr_stubs.asm via scheduler_on_context_switch.
    /// @param task    Task to verify (must be magic-valid).
    /// @param rip     Approximate fault RIP for the latch (0 in scheduler hooks).
    /// @return true if verified (or no user task / no canary check enabled).
    static bool canary_check_in_scheduler_hooks(TaskControlBlock *task, uint64_t rip);
    /// @brief Sets/clears the test-active flag.  When true, on_tick() skips
    ///        the monitor-wake path to prevent spurious context switches.
    ///        PfA-A: stored in the injected TestContext; no-op (false) when
    ///        no test context is set (production).
    static void set_test_active(bool v) noexcept {
        if (test_context_)
            test_context_->test_active = v;
    }
    static bool is_test_active() noexcept {
        return test_context_ ? test_context_->test_active : false;
    }
    /// @brief True while the test harness owns task lifecycle (issue #255 H2:
    ///        named wrapper for the is_test_active() gates that stand down
    ///        production daemons — monitor wake, orphan reap, balancer — so
    ///        the reaper cannot race test ScopeGuards.  Bit-identical gate;
    ///        full removal is out of scope (functional).
    static bool harness_owns_lifecycle() noexcept {
        return is_test_active();
    }
    /// @brief True while running inside the test harness (issue #255 H2:
    ///        named wrapper for the is_test_active() stack-path gate in
    ///        task creation — the HHDM fallback is test-only by design.
    ///        Bit-identical gate.
    static bool in_test_harness() noexcept {
        return is_test_active();
    }
    /// @brief Clears assembly-level context-switch globals
    ///        (scheduler_save_rsp_to, scheduler_load_rsp_from, etc.).
    ///        Safe to call multiple times.  Used after on_tick() in test
    ///        context to prevent a later timer ISR from consuming stale
    ///        globals and performing an unintended context switch.
    static void clear_switch_globals() noexcept;

    /// @brief Rebuild AllTasksRegistry per-priority linked lists using
    ///        each task's current priority.  Called after test-isolation
    ///        snapshot restore to fix stale priority-grouping.
    static void rebuild_all_tasks() noexcept;
    /// @brief Transitions a task to TERMINATED state and removes it from the
    ///        ready queue.  Call this instead of directly setting
    ///        `task.state = TERMINATED` to keep the ready queue consistent.
    ///        Total w.r.t. caller-supplied references (issue #668): a
    ///        reclaimed/foreign/dead reference is refused fail-closed with a
    ///        WARN + SCHED+29 latch and zero mutation (no leak, no double
    ///        release — the refusal is the whole effect).
    ///        Third outcome (issue #672): a registered TERMINATED corpse
    ///        (sys_exit marked it but never released it) is released by the
    ///        idempotent late-corpse leg — dequeue + release + parent wake +
    ///        death-publish re-entry — returning SCHED_ERR_OK.  REAPED-
    ///        while-registered stays refused (teardown owns that block).
    static void terminate(TaskControlBlock &task, uint64_t exit_code,
                          ipc::DeathCause cause = ipc::DeathCause::Kill) noexcept;
    /// @brief Fallible terminate (issue #197): refuses with
    ///        SCHED_ERR_REMOTE_CURRENT (zero mutation) when the target is
    ///        current on ANOTHER CPU — freeing an AP-live stack poisons the
    ///        running task. Self-termination always succeeds. The void
    ///        terminate() above delegates and warns on refusal.
    ///        Total w.r.t. caller-supplied references (issue #668):
    ///        SCHED_ERR_STALE_REF (reclaimed/foreign) or SCHED_ERR_ZOMBIE
    ///        (registered but teardown-owned — REAPED, issue #672), zero
    ///        mutation; callers treat a refusal as fail-closed.  Hold a
    ///        live task (derived from the registry under a lock) where the
    ///        funnel must act.  A registered TERMINATED corpse is NOT a
    ///        refusal — the issue-#672 late-corpse leg releases it and
    ///        returns SCHED_ERR_OK.
    [[nodiscard]] static errors::SchedulerError terminate_err(TaskControlBlock &task,
                                                uint64_t exit_code,
                                                ipc::DeathCause cause = ipc::DeathCause::Kill) noexcept;
    /// @brief Trap-safe termination prefix (issue #523): everything
    ///        terminate_err does EXCEPT the self-current switch_to_task.
    ///        For fault handlers (traps masked): call this, then
    ///        switch_away_from_terminating[_discard] — the zombie-before-arm
    ///        order is load-bearing (release_zombie invalidates pending arms
    ///        before the new arm is published).  The prefix orders
    ///        release_zombie BEFORE wake_waiting_parent (issue #593): a wake
    ///        issued while the corpse is still in all_tasks_ would let the
    ///        woken parent free a live stack via sys_waitpid's in-table
    ///        branch.  The cause defaults to Fault so the four arch fault
    ///        callers stay byte-identical; the sys_kill self-fatal leg
    ///        (issue #593, syscall_handlers_process.cpp) passes its own.
    ///        Precondition: task live (release_zombie has no idempotency
    ///        guard); hold no scheduler lock.
    [[nodiscard]] static errors::SchedulerError terminate_err_from_trap(
        TaskControlBlock &task, uint64_t exit_code,
        ipc::DeathCause cause = ipc::DeathCause::Fault) noexcept;
    /// @brief Result of one idle authenticity re-verify slice (issue #46).
    enum class AuthStepResult : uint8_t {
        NONE = 0,    ///< No verifiable user image found.
        PROGRESS = 1, ///< Slice advanced (or a lost race re-queues).
        VERIFIED = 2, ///< A task's recomputed CRC matched its baseline.
        KILLED = 3,   ///< Mismatch: task terminated (@p out_task_id set).
    };
    /// @brief One bounded idle re-verify slice (issue #46): selects the
    ///        first UNVERIFIED/VERIFYING user image with a loader baseline,
    ///        CRCs up to two pages of its read-only ranges, commits
    ///        progress, and terminates (exit code kElfAuthKillExitCode)
    ///        on mismatch.  Whole-step IrqGuard (UP: no preemption between
    ///        select and kill); scheduler_lock_ around select/commit; the
    ///        kill runs after lock release (terminate_err retakes it).
    ///        No lock is held across reschedule (none occurs here).
    /// @param[out] out_task_id Task id when KILLED, else 0.
    /// @param[out] out_name Task name snapshot when KILLED (bounded copy).
    /// @param name_len Capacity of @p out_name.
    static AuthStepResult auth_verify_step(uint64_t &out_task_id, char *out_name,
                                           uint64_t name_len) noexcept;
    /// @brief Fault-armed delivery of a terminated child's exit code into
    ///        the parent's waitpid status slot (issue #588).  Performs the
    ///        parent-CR3 switch, the armed 8-byte store, and the CR3 restore,
    ///        then clears `parent.waiting_child_status` on both paths.
    ///        Takes no lock, allocates nothing, logs only through the
    ///        lock-free dmesg SPSC ring — safe from IRQ-masked/ISR context.
    ///        The store runs under the single-slot recovery IP (saved and
    ///        restored, never zeroed) with AC cleared first on the recover
    ///        path; a fault skips delivery and records dmesg SCHED+20.
    /// @param parent Waiting parent whose status slot is written and cleared.
    /// @param code Child exit code to store.
     /// @param pid Child PID for the parent's saved return-value slot
     ///        (issue #614: written via the shared wait_pid_slot proof;
     ///        skipped when the parent frame is not provably safe).
    /// @return false when the store faulted (delivery skipped), true otherwise.
    [[nodiscard]] static bool deliver_wait_status(TaskControlBlock &parent,
                                                 uint64_t code,
                                                  uint64_t pid) noexcept;
    /// @brief Wake-result discriminator (issue #590, INV-WAIT-5).  Lets a
    ///        KILL arm keep a corpse parented/in-table for its collecting
    ///        parent instead of arming a deferred kill that would free it.
    enum class WakeResult : uint8_t {
        NO_WAITER = 0,       ///< No waiting parent matched; nothing readied.
        WOKE_NOT_COLLECTING = 1, ///< A parent was readied without collect
                             ///  duty (non-BLOCKED: orphan path taken).
        PARENT_COLLECTS = 2, ///< Matched parent is BLOCKED: it stays
                             ///  published and collects the corpse itself.
    };
    /// @brief Wake a parent blocked in waitpid for a child that just
    ///        terminated via a non-sys_exit path (issue #217: EL0-fault
    ///        kill; also terminate, deadline miss).  Mirrors the wake
    ///        Syscall::sys_exit performs inline, including the waitpid(-1)
    ///        match.  Status delivery is fault-armed (issue #588:
    ///        deliver_wait_status under the parent's CR3 with the
    ///        single-slot recovery IP saved/restored, AC cleared on both
    ///        paths — never panics on a bad/RO status page).  Lock-free on
    ///        the UP/test path (set_task_ready only takes scheduler_lock_
    ///        for down-CPU targets); safe from IRQ-masked fault context.
    ///        Issue #590 INV-WAIT-3: the wake block opens with a SEQ_CST
    ///        fence pairing the waiter's publish fence (store buffering
    ///        would let both sides miss on weak models; release/acquire
    ///        alone does not forbid it).  INV-WAIT-4: pid is stored last
    ///        by the waiter, so an observed pid implies BLOCKED at every
    ///        site keyed on it.  INV-WAIT-5: a match sets the child's
    ///        wait_collect_pending_ latch — the corpse is then owned by
    ///        the parent and no zombie path or deferred kill may free it
    ///        while the owner lives.  INV-WAIT-6 (waiter side, production
    ///        paths only — the test-harness snapshot restore rewrites
    ///        the field): after its fence, a waiter that no longer sees
    ///        its own pid was consumed by a wake and must resolve via
    ///        the normal collect, never undo, never return -1, never
    ///        block.  Fourth death path (sys_kill self-fatal, issue #593):
    ///        it runs the trap funnel above (dequeue + release before the
    ///        wake), so a waitpid parent is readied via wake_waiting_parent
    ///        and collects through the second residence.
    ///        Issue #597 / INV-597-1: the a0/RAX override is written only
    ///        via the shared wait_pid_slot proof (issue #614), which
    ///        supersedes the is_user_ gate: the slot is written exactly
    ///        when the parent is provably switched-out with a valid save
    ///        frame — aarch64 kernel-task parents included (full save
    ///        area); x86_64/riscv64 kernel parents refused (no return
    ///        slot in their switch frame).
    /// @param child The just-terminated child task.
    /// @return WakeResult telling a KILL arm whether the corpse now has
    ///         a collecting parent (PARENT_COLLECTS: keep parented, skip
    ///         the deferred kill).  The terminate funnel ignores it.
    static WakeResult wake_waiting_parent(TaskControlBlock &child) noexcept;
    /// @brief Collect a released corpse on the waiter's behalf (issue
    ///        #590, second residence).  Searches the zombie list for the
    ///        parent's child (exact id, or any child for the -1
    ///        wildcard), pops it under IrqGuard + zombie_lock_ and claims
    ///        teardown in-leaf, then runs the owner tail
    ///        (remove_child + cleanup + pinned-aware free) outside the
    ///        leaf.  Atomic pop+claim: the claim is taken under the leaf
    ///        so a concurrent drain either claims first (the entry is
    ///        never seen) or defers to us — never both, never doubled.
    /// @param parent Waiting parent whose child is collected.
    /// @param target_pid Exact child id, or (uint64_t)-1 for any child.
    /// @param[out] out_child_id Collected child's id (valid on true).
    /// @param[out] out_exit_code Collected child's exit code (valid on
    ///        true).
    /// @return true when a corpse was collected, false otherwise (the
    ///         R-1 miss leg: caller logs SCHED+23 and fails closed).
    static bool collect_zombie_child(TaskControlBlock &parent,
                                     uint64_t target_pid,
                                     uint64_t &out_child_id,
                                     uint64_t &out_exit_code) noexcept;
#if defined(CONFIG_DEBUG)
    /// @brief Issue #299/#280 diagnostic: dump the ready-queue view (highest
    ///        priority, peek head + its state, per-task rq bucket/flag/physical
    ///        membership) to the serial log.  Read-only; called from the
    ///        stall-state beacon.
    static void diag_ready_probe() noexcept;
#endif
    /// @brief Framebuffer mirror of the reap `terminated` line (issue #269).
    ///        Production reap paths no longer draw it (death/exit notices
    ///        live in dmesg only); the render test is its only caller.
    ///        `exited` selects the verb ("exited" vs "terminated").
    static void fb_terminated_line(const char *name, uint64_t id,
                                   bool exited = false) noexcept;

    /// @brief Checks if a context switch is needed (reschedule flag).
    /// @return True if a switch is pending.
    static bool needs_switch() noexcept;
    /// @brief Selects the next task to run according to RM policy.
    /// @return Pointer to the next TaskControlBlock.
    static TaskControlBlock *next_task() noexcept;
    /// @brief Sets the current running task.
    /// @param task Reference to the task to set as current.
    static void set_current(TaskControlBlock &task) noexcept;
    /// @brief Republish the trap-entry kstack slot for the current task
    ///        (issue #513 M1 writer-table closure). Publishes current's
    ///        (base, top) when current is a user task with a valid kstack;
    ///        otherwise leaves the slot untouched (a live spinning user
    ///        task keeps its slot). Single-writer (own hart), IRQ-guarded
    ///        internally; never locks, never scans.
    /// @param site Call-site tag for diagnostics.
    static void republish_entry_kstack(uint64_t site) noexcept;

    /// @brief Charge @p pages to the current task's memory budget.
    /// Returns false if charging would exceed the task's budget cap.
    /// When budget_pages_ == 0 (unlimited), charging always succeeds.
    static bool charge_task_memory(uint64_t pages);

    /// @brief Credit @p pages back to the current task's memory usage.
    static void credit_task_memory(uint64_t pages);
    /// @brief Safely switches the CPU off a task that is being terminated while
    ///        it is the current task, WITHOUT calling switch_to_task (which
    ///        resolves the live RSP owner and corrupts contexts when invoked
    ///        from ISR context, e.g. sys_exit).  Publishes the deferred-switch
    ///        slot directly: the save target is the exiting task's own
    ///        `context.rsp` (a dead slot — the task never resumes, so the ISR
    ///        epilogue's `mov [save], rsp` landing there is harmless), and the
    ///        load target is the next runnable task's `context.rsp`.  The next
    ///        ISR epilogue applies the switch.  Caller must hold no scheduler
    ///        lock; this takes scheduler_lock_ internally and masks IRQs
    ///        across lock release + arm publication (issue #722
    ///        INV-TERM-REL-1: caller IRQ state is restored, deferred hooks
    ///        run after publish).
    static void switch_away_from_terminating(TaskControlBlock &exiting) noexcept;
    /// @brief Discard-frame variant of switch_away_from_terminating
    ///        (issue #513 2.9). Identical arm, except the epilogue's save
    ///        lands in a per-hart discard word instead of the exiting
    ///        task's context — for foreign-frame kills where the live RSP
    ///        belongs to a victim stack (INV-CTX-RSP). Caller: trap-entry
    ///        attribution repair only. Same IRQ-masked release/publish
    ///        contract as the plain variant (INV-TERM-REL-1).
    static void switch_away_from_terminating_discard(TaskControlBlock &exiting) noexcept;
    /// @brief Shared body of the plain and discard variants (#722
    ///        INV-H2-DISCARD-1 / INV-TERM-REL-1): invocation-owned
    ///        save-target selection, no hart-global pending flag, and
    ///        IRQ-masked lock-release + arm publish.
    /// @param exiting      Terminating task.
    /// @param discard_save True: save into the per-hart discard word.
    static void switch_away_from_terminating_impl(TaskControlBlock &exiting,
                                                  bool discard_save) noexcept;
    /// @brief Allocate a unique task ID from the ID table.
    /// @return A new task ID, or TASK_INVALID if the table is full.
    [[nodiscard]] static uint64_t alloc_id() noexcept;
    /// @brief Error-returning overload for alloc_id().
    /// @param out_id Output parameter for the allocated ID.
    /// @return SCHED_ERR_OK on success, SCHED_ERR_TABLE_FULL if ID table is
    /// full.
    [[nodiscard]] static errors::SchedulerError alloc_id_err(uint64_t &out_id);

    /// @brief Returns the index of the current task (computed from pointer,
    ///         O(n) for snapshot compatibility; prefer current_task()
    ///         directly).
    static uint64_t current_index() noexcept;
    static void set_current_index(uint64_t idx) noexcept;
    /// @brief Set the current task directly by pointer (unambiguous; avoids
    ///        the index-convention mismatch between
    ///        current_index()/set_current_index() (raw AllTasksRegistry order)
    ///        and task_at() (idle-reserved)).
    static void set_current_task(TaskControlBlock *t) noexcept;
    static TaskControlBlock *get_idle_task() noexcept {
        return idle_task_;
    }
    static const AllTasksRegistry &all_tasks() noexcept {
        return all_tasks_;
    }
    static TaskControlBlock *get_shell_task() noexcept {
        return shell_task_ptr_;
    }

    /// @brief Returns whether the scheduler can be preempted.
    /// @return True if preemption is enabled.
    static bool is_preemptible() noexcept {
        return preempt_enabled_;
    }
#if CONFIG_MEMORY_BUDGET
    /// @brief Initialises the global memory budget from the drainable
    /// PMM window capacity (INV-PMM-1, issues #20/#649). Call once after
    /// PMM::init; a capacity of 0 denies every admission (fail-closed).
    static void init_memory_budget(uint64_t window_pages) noexcept;
    /// @brief Reserves pages from the global budget. Returns false if
    ///        insufficient capacity.
    static bool reserve_memory_pages(uint64_t count) noexcept;
    /// @brief Releases pages back to the global budget.
    static void release_memory_pages(uint64_t count) noexcept;
    /// @brief Returns the remaining budget in pages.
    static uint64_t remaining_memory_budget() noexcept;
    /// @brief Subtracts handed-over pages from the global budget (M4,
    ///        #563). The budget was initialised from the window capacity
    ///        (#649), not the bitmap span; handed-over frames are already
    ///        out of the allocatable set, so this stays the only explicit
    ///        handover adjustment. Underflow-clamped; no-op when
    ///        CONFIG_MEMORY_BUDGET == 0.
    static void apply_boot_handover(uint64_t pages) noexcept;
#endif
    /// @brief Enables or disables preemption.
    /// @param en True to enable preemption.
    static void set_preemptible(bool en) noexcept {
        preempt_enabled_ = en;
    }

    /// @brief Returns the effective scheduling priority, accounting for
    ///        sporadic-server budget state.
    static uint64_t effective_priority(const TaskControlBlock *t) noexcept;
    /// @brief Enqueues a task into the O(1) ready queue at its effective
    /// priority.
    static void enqueue_ready(TaskControlBlock &task) noexcept;
    /// @brief Removes a task from the O(1) ready queue.
    static void dequeue_ready(TaskControlBlock &task) noexcept;
    /// @brief Routing half of enqueue_ready (issue #250): EDF/bitmap
    ///        placement with no H2 ownership check and no wake-while-current
    ///        deferral. Only the deschedule-side consume sites
    ///        (switch_to_task, set_current) may call this — every other
    ///        wake path must go through enqueue_ready so a wake of the
    ///        running task defers instead of linking (current-never-queued).
    static void enqueue_ready_inner(TaskControlBlock &task) noexcept;
    /// @brief Moves a task from one priority queue to another (re-index).
    static void move_priority(TaskControlBlock &task, uint64_t old_prio,
                              uint64_t new_prio) noexcept;

    /// @brief Lightweight forward iterator over all tasks in the registry.
    ///        Iterates by priority (highest to lowest), then insertion order
    ///        within each priority.
    struct TaskIter {
        uint64_t idx;
        TaskControlBlock *cur_;
        explicit TaskIter(uint64_t start = 0)
            : idx(start), cur_(Scheduler::all_tasks_.first_ptr()) {
            for (uint64_t i = 0; i < start; ++i) {
                cur_ = Scheduler::all_tasks_.next_ptr(cur_);
                if (!cur_)
                    break;
            }
        }
        TaskControlBlock *next(TaskControlBlock *exclude = nullptr) {
            while (cur_) {
                auto *t = cur_;
                cur_ = Scheduler::all_tasks_.next_ptr(cur_);
                ++idx;
                if (t && t->magic == TaskControlBlock::TCB_MAGIC &&
                    t != exclude)
                    return t;
            }
            return nullptr;
        }
    };

    /// @name Test-isolation helpers
    static uint64_t snapshot_max_tasks() {
        return MAX_TASKS;
    }
    static uint64_t snapshot_id_size() {
        return ID_TABLE_SIZE;
    }

    /// @brief Per-task plain fields that are deep-copied into the snapshot.
    ///        Pointers to heap sub-objects (kernel_stack, page_table_,
    ///        msg_queue, etc.) are NOT included — they survive via the
    ///        pointer array restore and MemPool/PMM restoration.
    struct TaskFields {
        uint64_t magic; ///< TCB_MAGIC for validity check
        uint64_t id;    ///< Task ID for matching on restore
        uint64_t parent_id;
        TaskState state;
        uint64_t priority;
        uint64_t base_priority;
        uint64_t period_ticks;
        uint64_t deadline_ticks;
        bool deadline_missed;
        uint64_t deadline_miss_count;
        uint64_t executed_ticks;
        uint64_t remaining_ticks;
        /// @brief PD_USE window phase (issue #331): rewinds with the
        /// snapshot so the window stays consistent with rewound ticks().
        uint64_t exec_window_start_tick;
        uint64_t exit_code;
        TaskContext context;       ///< Full register context (critical: rsp)
        uint64_t kernel_stack;     ///< Kernel stack base pointer
        uint64_t kernel_stack_top; ///< For RSP-range validation
        uint64_t waiting_child_pid;
        uint64_t waiting_child_status;
        /// @brief Wait-collect ownership latch (issue #590, INV-WAIT-5).
        ///        Rewinds with the snapshot like its sibling wait fields.
        bool wait_collect_pending;
        uint64_t pending_signals;
        uint64_t alarm_ticks;
        bool alarm_armed;
        /// @brief Bounded-receive timeout slot (issue #18): flags rewind
        /// with the snapshot (always to false — captured pre-arm at suite
        /// setup). The wheel handle/generation are deliberately NOT
        /// captured: no arm survives rewind (wheel snapshot_reset disarms
        /// everything and flags read false), so no stale handle can
        /// outlive the wait it belonged to.
        bool recv_timeout_armed;
        bool recv_timed_out;
        /// @brief Bounded-IRQ-wait slot (issue #47 step-b2): flags rewind
        /// with the snapshot (always to false — captured pre-arm at suite
        /// setup). The wheel handle/generation are deliberately NOT
        /// captured: no arm survives rewind (wheel snapshot_reset disarms
        /// everything and flags read false), so no stale handle can
        /// outlive the wait it belonged to.
        bool irq_wait_armed;
        bool irq_wait_timed_out;
        /// @brief Bounded-nanosleep slot (issue #76): flags rewind with
        ///        the snapshot (always to false — captured pre-arm at
        ///        suite setup). The wheel handle/generation are
        ///        deliberately NOT captured: no arm survives rewind (wheel
        ///        snapshot_reset disarms everything and flags read false),
        ///        so no stale handle can outlive the wait it belonged to.
        bool sleep_armed;
        bool sleep_expired;
        /// @brief Per-task watchdog slot (issue #41): rewinds with the
        /// snapshot (captured pre-arm at suite setup, like the
        /// recv_timeout/sleep flags) so no stale expiry outlives the
        /// test that armed it.
        bool wdog_armed;
        uint64_t wdog_period_ticks;
        uint64_t wdog_last_kick_tick;
        uint64_t wdog_expiry_tick;
        uint32_t wdog_gen;
        /// @brief Ready-queue intrusive list pointers (POD copy).
        ///        These form doubly-linked lists; TCBs are in-place across
        ///        snapshot cycles so pointer values remain valid.
        TaskControlBlock *runq_next;
        TaskControlBlock *runq_prev;
        bool in_ready_queue;
        uint64_t rq_priority;
        /// @brief EDF-ready intrusive list pointers + membership (issue
        ///        #19, POD copy — same in-place rationale as runq links).
        TaskControlBlock *edf_next;
        TaskControlBlock *edf_prev;
        bool in_edf_queue;
        /// @brief Wake-while-current deferral flag (issue #250).
        bool ready_deferred;
        /// @brief Dispatch policy + exemption (issue #19).
        SchedPolicy sched_policy;
        bool edf_exempt;
        /// @brief CPU affinity bitmask (issue #25 C1).
        uint64_t cpu_affinity;
        uint8_t iopb_slot; ///< I/O permission bitmap pool slot (issue #3)
        uint64_t tls_base; ///< Thread-local-storage base, user VA (issue #74)
        /// @brief IPC wake-sweep confirmation stamp (#642): rewinds with the
        ///        snapshot so no cross-test observation survives.
        uint16_t ipc_wake_obs_tick16;
        /// @brief #678: ISR-frame parked depth.  Rewinds with `context` -
        ///        the slot names how many trap frames the parked
        ///        `context.rsp` still holds, so rewinding it independently
        ///        of `context` would make the pair inconsistent (unlike the
        ///        irq_*_save ownership latches, deliberately not rewound).
        uint64_t isr_depth_save;
        /// @brief #718 identity witness: the TCB generation at capture.
        ///        Restore requires exact equality - id alone is not an
        ///        identity (a recycled TCB can reuse the id).  Zero for
        ///        invalid (skipped) entries.
        uint32_t generation;
    };

    /// @brief #718: named fail-closed reasons for the snapshot task-field
    ///        identity match (restore_task_fields).  Any of them aborts the
    ///        restore with zero TCB writes.
    enum class SnapshotMatchFailureKind : uint8_t {
        BadTaskMagic = 1,      ///< live registry entry with no TCB magic
        NoMatch = 2,           ///< no saved entry with (id, generation)
        DuplicateMatch = 3,    ///< two saved entries match one live task
        DuplicateLiveId = 4,   ///< two live tasks matched one saved entry
        UnmatchedSavedEntry = 5,///< a valid saved entry was never consumed
        HarnessRspOutOfRange = 6, ///< harness live RSP outside its stack
        IndexOverflow = 7,     ///< more live tasks than MAX_TASKS
    };
    /// @brief #718: one identity-match failure record (bounded dump).
    struct SnapshotMatchFailure {
        SnapshotMatchFailureKind kind;
        uint64_t t_idx;
        uint64_t task_id;
        uint64_t task_magic;
        uint64_t task_gen;
        uint64_t saved_idx;
        uint64_t saved_id;
        uint64_t saved_gen;
        uint64_t saved_magic;
    };
    /// @brief #718 DEBUG latch: fail-closed identity-match count (must read
    ///        0 in a healthy run; QE asserts it, reset seam for tests).
    static uint64_t snapshot_match_failure_count() noexcept;
    static void reset_snapshot_match_failure_count_for_test() noexcept;
    static uint64_t snapshot_task_fields_size() {
        return sizeof(TaskFields) * MAX_TASKS;
    }

    /// @brief Capture per-task plain fields into the snapshot buffer.
    ///        Called from test_isolate's snapshot_create.
    static void capture_task_fields(TaskFields *out);

    /// @brief Restore per-task plain fields from the snapshot buffer onto
    ///        existing task objects.  Called from test_isolate's
    ///        snapshot_restore after restore_state().
    ///
    /// #718 matching contract (INV-RESTORE-MATCH-1/2): a saved entry is
    /// accepted for a live task ONLY on proven identity - both magics
    /// valid AND equal id AND equal generation.  There is NO positional
    /// fallback: a matching index is never an identity substitute.  A
    /// no-write validation pass over the whole task set must succeed
    /// (exactly one saved match per live task, no saved entry consumed
    /// twice, no valid saved entry left over, harness live RSP inside its
    /// stack) BEFORE any field or context copy; `context` is copied only
    /// after that proof, and the harness live-RSP re-apply runs only on the
    /// matched harness entry.  Any violation performs zero writes, emits a
    /// bounded `[SNAP-MATCH]` dump, latches the failure counter and fails
    /// closed (weak snapshot_match_fail_hook() may return true to skip the
    /// halt in a deterministic test; otherwise panic).
    static void restore_task_fields(const TaskFields *saved);
    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
    static void capture_state(TaskControlBlock **tasks_out,
                              TaskControlBlock **id_table_out,
                              uint64_t &task_count_out,
                              uint64_t &current_idx_out, uint64_t &next_id_out,
                              TaskControlBlock *&idle_out, bool &preempt_out,
                              uint64_t *rq_bitmap_hi = nullptr,
                              uint64_t *rq_bitmap_lo = nullptr,
                              uint64_t *sporadic_count_out = nullptr);
    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
    static void restore_state(TaskControlBlock *const *tasks_in,
                              TaskControlBlock *const *id_table_in,
                              uint64_t task_count_in, uint64_t current_idx_in,
                              uint64_t next_id_in, TaskControlBlock *idle_in,
                              bool preempt_in, uint64_t rq_bitmap_hi = 0,
                              uint64_t rq_bitmap_lo = 0,
                              uint64_t sporadic_count_in = 0);

    /// @brief Capture CPU c's ReadyQueueManager POD into @p out.
    static void capture_rqpod(ReadyQueuePOD &out, uint64_t cpu) noexcept;
    /// @brief Restore CPU c's ReadyQueueManager POD from @p src.
    static void restore_rqpod(const ReadyQueuePOD &src, uint64_t cpu) noexcept;
    /// @brief Capture all per-CPU runtime (currents, atoms, mailbox).
    ///        Runs under quiesce + global lock (test isolation only).
    static void capture_percpu(SchedPerCpuPod &out) noexcept;
    /// @brief Restore per-CPU runtime.  BSP current is left to the
    ///        RSP-match re-identification (untouched here); AP currents
    ///        restore validated (else AP idle); mailbox is CLEARED, not
    ///        restored (pending wakes don't cross test boundaries).
    static void restore_percpu(const SchedPerCpuPod &src) noexcept;
    /// @brief Clear all ready-queue entries.  Called after reap_orphans()
    ///        in reload_daemon_tasks() to remove any stale TCB pointers
    ///        before restarting daemons.
    static void reset_ready_queue() noexcept;
    /// @brief Rebuild the ready queue from tasks_[], enqueuing all
    ///        tasks with state == READY.  Used after restore_rqpod()
    ///        to ensure in_ready_queue_ flags match the actual queue.
    static void rebuild_ready_queue() noexcept;
    /// @brief Reset the task-ID counter (used by reboot_from_table()
    ///        so init gets PID 1 after the test suite finishes).
    static void reset_next_task_id(uint64_t id) noexcept;

    /// @brief Release a terminated task into the zombie list for deferred
    ///        cleanup by the idle task.  Removes from all scheduler tables
    ///        (all_tasks_, deadline_list_, id_table_) but does NOT free
    ///        resources — that happens in cleanup_step().
    ///        Caller must hold scheduler_lock_.
    ///        Precondition: task.state == TERMINATED, task NOT in ready queue.
    ///        Issue #665 (INV-665-1): callers must have latched the death
    ///        record first (Scheduler::latch_task_death) — release_zombie
    ///        is the step that makes a watched TCB unresolvable, so the
    ///        latch must already be visible.
    static void release_zombie(TaskControlBlock &task) noexcept;

    /// @brief First-writer-wins death-cause store (issue #516 INV-K3).
    ///        Single CAS on the zero sentinel; no-op when a cause is
    ///        already latched.  Safe in any IRQ/lock context (one atomic).
    static void note_death_cause(TaskControlBlock &dead,
                                 ipc::DeathCause cause) noexcept;
    /// @brief Latch a death record + wake the dead task's IPC waiters
    ///        (M1/F6/F7, issues #559/#560, INV-MK-6/INV-MK-11).
    ///        Record-latch contract (INV-K1, two-entry form per issue #665):
    ///        Scheduler::latch_task_death is the sole latch door (called
    ///        before every id-table removal); Scheduler::deliver_task_death
    ///        is wake-only and cannot latch.  Runs the DeathNotify record
    ///        latch (exactly-once via the ACTIVE→PENDING slot transition)
    ///        and IPC::wake_reply_waiters_of.
    ///        Wake-only: never arms a deferred
    ///        switch, never calls reschedule(), never changes a BLOCKED
    ///        state — bounded visibility comes from the synchronous latch
    ///        plus the next tick's RMS dispatch (Q4-A ≤ 2 ticks).
    ///        Caller must hold NO scheduler lock (the wake path takes it
    ///        on the not-own-CPU branch).  Safe to call from every death
    ///        funnel site; repeat calls are idempotent no-ops.
    ///        The cause is recorded once (first writer wins); pass the
    ///        funnel's cause explicitly — no default (every site auditable).
    ///        Fused-vs-split rule (issue #665): this fused form is for paths
    ///        with NO id-table removal between latch and deliver (self-exit
    ///        family, deferred-kill decision, complete_teardown backstop).
    ///        Removal paths (terminate funnels, cleanup(), destroy(),
    ///        reboot_from_table) use the split form below and must never
    ///        call the fused form.
    static void publish_task_death(TaskControlBlock &dead,
                                   ipc::DeathCause cause) noexcept;
    /// @brief Latch the death record for @p dead (phase 1 of 2, issue #665).
    ///        note_death_cause first, then the registry latch under this
    ///        helper's own IrqGuard.  Leaf-only (no poke, no readiness
    ///        change) — callable while holding scheduler_lock_.  Must run
    ///        BEFORE the id-table removal (INV-665-1).  Fills @p out with
    ///        the supervisor poke list for the post-removal delivery.
    static void latch_task_death(TaskControlBlock &dead,
                                 ipc::DeathCause cause,
                                 ipc::DeathNotify::DeathPokes &out) noexcept;
    /// @brief Deliver the death waiters for @p dead (phase 2 of 2).
    ///        Daemon reset, supervisor pokes, reply-waiter wake, proc-cap
    ///        release.  Wake-only (never latches).  Must run AFTER the
    ///        id-table removal (INV-593-2) with NO scheduler lock held.
    static void deliver_task_death(TaskControlBlock &dead,
                                   ipc::DeathCause cause,
                                   const ipc::DeathNotify::DeathPokes &pokes) noexcept;

    /// @brief Invalidate the pending deferred-switch arm (clear all switch
    ///        atoms + bump the switch generation).  Used by the apply-side
    ///        liveness re-check (scheduler_validate_pending_switch) and by
    ///        release_zombie/reap_orphans when the armed target is removed.
    static void cancel_pending_switch() noexcept;
    /// @brief Per-CPU variant: cancel CPU c's pending arm (issue #25 C1).
    ///        Used by the quiesce path (teardown/snapshot/set_affinity) so
    ///        no stale arm can apply after its target is freed.
    static void cancel_pending_switch_cpu(uint64_t cpu) noexcept;

    /// @brief Drain up to @p max_flush zombies from the zombie list,
    ///        calling cleanup() + MemPool::free() on each.
    ///        Used by the on_tick watchdog when zombie_count_ exceeds
    ///        the starvation limit, and by drain_zombie_list().
    ///        Caller must hold scheduler_lock_ or have IRQs disabled.
    static void flush_zombies(uint64_t max_flush) noexcept;

    /// @brief Drain ALL zombies from the list synchronously.
    ///        Takes scheduler_lock_ internally.
    static void drain_zombie_list() noexcept;

    /// @brief Idle-task cleanup step: pop one zombie from the list and
    ///        free its resources.  Called from the idle main loop once
    ///        per iteration.  Safe to call with IRQs enabled — the pop
    ///        is IRQ-guarded internally.
    static void cleanup_step() noexcept;
    /// @brief Opportunistic try-variant of cleanup_step() for VMM teardown
    ///        paths that can run nested under a zombie-leaf holder
    ///        (flush/drain free paths).  Skips when contended.
    static void cleanup_step_try() noexcept;

    /// @brief Clear the zombie list (used by snapshot_restore to prevent
    ///        dangling pointers after MemPool restoration).
    /// @brief Return the current zombie count (for tests).
    static uint64_t zombie_count() noexcept {
        return zombie_count_;
    }

    /// @brief Snapshot the zombie list head into a caller array (issue
    ///        #172, top zombie section).  Copies (at most max_out)
    ///        entries under the zombie leaf lock, then returns the count
    ///        copied.  Shell prints lock-free from the snapshot.
    /// @param out Caller array of TaskControlBlock* (non-null).
    /// @param max_out Array capacity.
    /// @return Number of entries copied.
    static uint64_t snapshot_zombies(TaskControlBlock **out,
                                     uint64_t max_out) noexcept;

    /// @brief Load-average scale (issue #172): internal precision ×1000000
    ///        (accessors return per-mille).  The ×1000 display scale alone
    ///        truncates every per-tick step to zero (|d| ≤ 1000 < N);
    ///        ×1000000 moves ≈16/tick at full load (re-audit #172).
    ///        Public: unit tests pin the EMA math in these units.
    static constexpr uint64_t LOADAVG_SCALE = 1000000;
    static constexpr uint64_t LOADAVG_DISPLAY_DIV = 1000;

    /// @brief Load averages in per-mille (issue #172, top header).
    /// @return Decayed non-idle CPU fraction × 1000.
    static uint64_t loadavg_1min() noexcept {
        return __atomic_load_n(&loadavg_1min_, __ATOMIC_ACQUIRE) /
               LOADAVG_DISPLAY_DIV;
    }
    static uint64_t loadavg_5min() noexcept {
        return __atomic_load_n(&loadavg_5min_, __ATOMIC_ACQUIRE) /
               LOADAVG_DISPLAY_DIV;
    }
    static uint64_t loadavg_15min() noexcept {
        return __atomic_load_n(&loadavg_15min_, __ATOMIC_ACQUIRE) /
               LOADAVG_DISPLAY_DIV;
    }

    /// @brief Pure one-step integer EMA (issue #172 re-audit: test seam
    ///        for the loadavg arithmetic — on_tick calls it, unit tests
    ///        pin it).  Saturating: result stays in [0, scale].
    /// @param avg Current average (0..scale).
    /// @param instant New sample (0..scale).
    /// @param window Window length in samples (> 0).
    /// @param scale Full-scale value (> 0).
    /// @return Updated average, clamped to [0, scale].
    static uint64_t loadavg_step(uint64_t avg, uint64_t instant,
                                 uint64_t window, uint64_t scale) noexcept {
        if (window == 0 || scale == 0)
            return 0;
        if (avg > scale)
            avg = scale;
        if (instant > scale)
            instant = scale;
        int64_t diff = static_cast<int64_t>(instant) -
                       static_cast<int64_t>(avg);
        int64_t step = diff / static_cast<int64_t>(window);
        int64_t updated = static_cast<int64_t>(avg) + step;
        if (updated < 0)
            updated = 0;
        if (updated > static_cast<int64_t>(scale))
            updated = static_cast<int64_t>(scale);
        return static_cast<uint64_t>(updated);
    }

    static void reset_zombie_list() noexcept {
        zombie_head_ = nullptr;
        zombie_tail_ = nullptr;
        zombie_count_ = 0;
    }

    /// @brief Deferred-kill: queue a death-publish intent for safe cleanup
    ///        outside the try_lock critical section.  Queues one record
    ///        (task, generation, cause); process_deferred_kills publishes
    ///        after the AP-live retention check and before the drop/destroy
    ///        legs (issue #516).  Callers pass the kill cause explicitly.
    static void defer_kill(TaskControlBlock *task,
                           ipc::DeathCause cause) noexcept;
    /// @brief Process all deferred kills: remove_task, cleanup, free.
    ///        Called from on_tick() after the deadline scan lock is released.
    static void process_deferred_kills() noexcept;
    /// @brief Post-store BLOCKED-transition note (issue #546-A INV-BLK-1).
    ///        Call immediately after each `state = BLOCKED` store, in the
    ///        same non-preemptible region (before any reschedule()/sti()/
    ///        unlock). Atomics only: no lock, no alloc, no scheduler
    ///        service, no serial. Actor is derived from the target pointer
    ///        (SELF when target == current, else FOREIGN).
    /// @param site   Short caller tag for the row/disposition.
    /// @param target The task whose state was stored.
    static void note_block_transition(const char *site,
                                      TaskControlBlock *target) noexcept;
    /// @brief Cross-CPU wake handler (issue #25 C1): drains the calling
    ///        CPU's mailbox (validated entries → own queue), arms its
    ///        reschedule flag, and on a non-BSP CPU dispatches immediately
    ///        via ap_tick() (issue #736: remote enqueue/resume no longer
    ///        depends on the next AP timer tick, whose try_lock can starve
    ///        against the BSP).  Runs in the SCHED-IPI ISR (IF=0); takes
    ///        only lock-try paths and the mailbox leaf lock.  Must EOI via
    ///        the caller.
    static void sched_ipi_handler() noexcept;
    /// @brief Current CPU index for scheduler routing (arch::cpu_index()).
    static uint64_t sched_cpu() noexcept {
        return arch::cpu_index();
    }
    /// @brief Ready queue for CPU c (clamped into range).
    static ReadyQueueManager &rq_for(uint64_t c) noexcept {
        return ready_queues_[c % CONFIG_MAX_CPUS];
    }
    /// @brief Ready queue of the calling CPU.
    static ReadyQueueManager &rq_own() noexcept {
        return rq_for(sched_cpu());
    }
    /// @brief Affinity target CPU for a task (lowest set bit, clamped;
    ///        empty mask behaves as CPU0 — set_affinity never stores 0).
    static uint64_t queue_target(const TaskControlBlock &t) noexcept;
    /// @brief Ready queue for a task's affinity target.
    static ReadyQueueManager &rq_task(const TaskControlBlock &t) noexcept {
        return rq_for(queue_target(t));
    }
    /// @brief Idle task of the calling CPU.
    static TaskControlBlock *own_idle() noexcept {
        return idle_tasks_[sched_cpu() % CONFIG_MAX_CPUS];
    }
    /// @brief True when t is any CPU's idle task (replaces == idle_task_
    ///        checks in teardown/reap paths so the live AP idle survives).
    static bool is_idle_task(const TaskControlBlock *t) noexcept {
        if (!t)
            return false;
        for (uint64_t c = 0; c < CONFIG_MAX_CPUS; ++c) {
            if (idle_tasks_[c] == t)
                return true;
        }
        return false;
    }
    /// @brief True when t is the current task on ANY CPU (issue #25 C1).
    ///        Teardown paths spare these (never free a live stack).
    static bool is_current_on_any_cpu(const TaskControlBlock *t) noexcept {
        if (!t)
            return false;
        for (uint64_t c = 0; c < CONFIG_MAX_CPUS; ++c) {
            // INV-1/§11.6: every access to the cache is atomic.
            if (__atomic_load_n(&kernel::cpu_ctx(c).current,
                                __ATOMIC_ACQUIRE) == t)
                return true;
        }
        return false;
    }
    /// @brief True when t is physically queued on CPU c's ready queue
    ///        (issue #25 C1 test accessor; scans c's buckets, no mutation).
    ///        Issue #19: also true for EDF-queued tasks (deadline list,
    ///        per-CPU by affinity target) — placement is queue-agnostic.
    static bool is_queued_on(const TaskControlBlock &t, uint64_t cpu) noexcept {
        if (t.in_ready_queue_) {
            const ReadyQueueManager &rq = ready_queues_[cpu % CONFIG_MAX_CPUS];
            for (uint64_t p = 0; p <= CONFIG_PRIORITY_CEILING; ++p) {
                if (rq.queue(p).contains(t))
                    return true;
            }
            return false;
        }
        if (t.in_edf_queue_)
            return queue_target(t) == (cpu % CONFIG_MAX_CPUS);
        return false;
    }
    /// @brief Current task on CPU c (issue #25 C1 test accessor).
    ///        No validation (test compares against known pointers).
    static TaskControlBlock *current_on_cpu(uint64_t cpu) noexcept {
        return __atomic_load_n(&kernel::cpu_ctx(cpu % CONFIG_MAX_CPUS).current,
                               __ATOMIC_ACQUIRE);
    }

    /// @name Test-isolation seam (#704): foreign-task admission
    /// The two seams are called ONLY from snapshot_restore() inside the BSP
    /// IF=0 quiesce window, under the healthy-suite premise (no in-window
    /// block/dispatch of the task, no AP-side task creation/destruction).
    /// They mutate all_tasks_/id_table_ without scheduler_lock_, for a task
    /// that is already registered (it is the AP's running task).
    /// @brief Append a live foreign task to the restored registry so it can
    ///        stay dispatched across a snapshot boundary.  Priority links
    ///        stay VALID (append() rewrites them against the restored list)
    ///        so a later remove() takes the normal path; only runq/edf
    ///        membership is neutralised.  Idempotent.
    ///        #706 INV-1b: the task's live scheduling label is PRESERVED
    ///        (RUNNING/READY/BLOCKED/TERMINATED accepted, anything else is
    ///        refused) - admission never launders a blocked/terminated task
    ///        into RUNNING, which would block the AP's idle dispatch.
    /// @return false = fail closed (the caller panics).
    static bool admit_foreign_task(TaskControlBlock &t) noexcept;
    /// @brief Exact inverse: all_tasks_ remove + id-table tombstone.  No
    ///        field writes; a no-op for a non-member.
    static void detach_foreign_task(TaskControlBlock &t) noexcept;
    /// @brief Enter the AP-quiesce window (issue #25 C1): set the flag,
    ///        cancel all per-CPU armed switches (exact spec order).
    ///        Teardown/snapshot/set_affinity paths bracket work with this.
    static void quiesce_enter() noexcept;
    /// @brief Leave the AP-quiesce window (clear flag; AP resumes).
    static void quiesce_exit() noexcept;
    /// @brief Current quiesce nesting depth (issue #197 test accessor).
    static uint64_t quiesce_depth() noexcept {
        return __atomic_load_n(&sched_quiesce_depth_, __ATOMIC_RELAXED);
    }
struct SwSlots {
    // Per-CPU deferred-switch arm slots (issue #718 protocol, INV-CLR-1/2,
    // INV-APPLY-4):
    // - NEVER clear these ad hoc.  Every runtime clear goes through
    //   sched_switch::clear_pending_switch_atoms(cpu) - save-first
    //   (save_rsp_to release, fence, fields, next_task_id=MAX, force=0) and
    //   the generation release-RMW LAST.  Writers of the generation use
    //   fetch-add (publishers and the helper), never load+store.
    // - A publisher stores load_tls_from FIRST inside the IRQ-masked block,
    //   from a value captured under scheduler_lock_.
    // - The apply validator (scheduler_validate_pending_switch_gen) is
    //   generation-carrying; the no-arg legacy wrapper is test-compat only.
    // - riscv64: a no-arm exit consumes load_tls_from only at depth 1 and
    //   only when save_rsp_to==0 && next_task_id==UINT64_MAX.
    //
    // Writer table (issue #513 M1 closure; mirrors #369 T4 do-not-move):
    // the trap-entry slot is trap-consumed, so it is published ONLY at
    // actual resumption: (a) the apply path republishes next via
    // on_context_switch -> set_current_task -> republish_entry_kstack;
    // #718 INV-SAVE-OWNER-1: the save-side atoms (save_rsp_to and the
    // save_stack window) are written by switch_to_task / the termination
    // publish, cleared only by clear_pending_switch_atoms and the
    // snapshot clears, and re-pointed only by the set_current_ptr hook.
    // (b) no-arm/no-switch transitions republish current via
    // republish_entry_kstack() (publish-if-user, else leave untouched):
    // set_current, set_current_task, set_current_index,
    // cancel_pending_switch, restore_preempted_current, exec_into_current,
    // reap_current_recovery (scheduler_lifecycle.cpp:698, corrupt-current
    // fallback; no-op when the recovered current is a kernel task).
    // Arm publish sites (switch_to_task, switch_away_from_terminating)
    // deliberately do NOT publish it on rv64/aa64: an arm names the
    // future, but traps before the apply belong to the still-running
    // current task (the rv64/aa64 entries save via the slot).
    // x86_64 EXCEPTION: the x86 entry never saves via the slots but the
    // isr_stubs apply-time RSP-owner check reads them before the
    // republish, so the x86 arm sites DO publish next's pair (no M1
    // window on x86).
    static uint64_t this_cpu() {
        return arch::cpu_index();
    }
    static uint64_t *&save_rsp_to() {
        return scheduler_save_rsp_to[this_cpu()];
    }
    static uint64_t &load_rsp_from() {
        return scheduler_load_rsp_from[this_cpu()];
    }
    static uint64_t &load_cr3_from() {
        return scheduler_load_cr3_from[this_cpu()];
    }
    static uint64_t &load_tls_from() {
        return scheduler_load_tls_from[this_cpu()];
    }
    static uint64_t &next_task_id() {
        return scheduler_next_task_id[this_cpu()];
    }
    static uint64_t &load_kstack_base() {
        return scheduler_load_kstack_base[this_cpu()];
    }
    static uint64_t &load_kstack_top() {
        return scheduler_load_kstack_top[this_cpu()];
    }
    static uint64_t &save_stack_base() {
        return scheduler_save_stack_base[this_cpu()];
    }
    static uint64_t &save_stack_top() {
        return scheduler_save_stack_top[this_cpu()];
    }
    static uint64_t &generation() {
        return scheduler_switch_generation[this_cpu()];
    }
    static bool &need_resched() {
        return scheduler_need_resched[this_cpu()];
    }
    static uint64_t &force_apply() {
        return scheduler_force_apply[this_cpu()];
    }
};
    /// @brief AP dispatch-only tick body (issue #25 C1): runs
    ///        rate_monotonic_schedule() on the AP's own state.  No
    ///        accounting/deadlines/watchdogs/zombies/sporadic (BSP-only).
    static void ap_tick() noexcept;
    /// @brief #706 INV-1a: repair THIS CPU's published current cache from
    ///        its own live RSP (the INV-1 authority).  Called only by the
    ///        owning CPU after a quiesce-cancelled arm; repoints only to the
    ///        true stack owner, or to own idle when the cached task
    ///        provably does not hold the live SP.  Never repoints away from
    ///        a task whose stack holds the live SP (INV-197).  No lock, no
    ///        allocation, bounded scan (≤ task_count()).
    static void reconcile_own_current_from_rsp() noexcept;

  private:
    static constexpr uint64_t MAX_TASKS = CONFIG_MAX_TASKS;
    static constexpr uint64_t ID_TABLE_SIZE =
        static_cast<uint64_t>(CONFIG_MAX_TASKS) * 2;
    static constexpr uint64_t ID_TABLE_MASK = ID_TABLE_SIZE - 1;

    static_assert((ID_TABLE_SIZE & (ID_TABLE_SIZE - 1)) == 0,
                  "ID_TABLE_SIZE must be a power of two (ID_TABLE_MASK)");

    /// @brief Sentinel value for a removed hash-table entry.
    // NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
    static TaskControlBlock *const ID_TOMBSTONE;

    /// @brief All registered tasks, grouped by priority in per-priority
    ///        intrusive doubly-linked lists with O(1) bitmap lookup.
    // NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
    static AllTasksRegistry all_tasks_;
    /// @brief Pointer to the currently executing task.  PfA-B: backed by
    ///        CpuContext::current (per-CPU).  Reads use current_task();
    ///        writes use set_current_ptr().  INV-1: the RSP-ownership scan in
    ///        switch_to_task remains authoritative.
    static void set_current_ptr(TaskControlBlock *t) noexcept {
        // INV-1/§11.6: the cache is read atomically everywhere (AP ISRs run
        // under quiesce), so every write is a RELEASE store.
        // #718 INV-SAVE-OWNER-1: publish + hook are one same-CPU masked
        // step, so no trap can save through a stale arm target in between.
        arch::IrqGuard irq_guard{};
        __atomic_store_n(&current_cpu().current, t, __ATOMIC_RELEASE);
        sched_switch::validate_pending_save_owner_local();
    }
    static constinit TaskControlBlock *id_table_[ID_TABLE_SIZE];
    static constinit uint64_t next_task_id_;
    static constinit uint64_t sporadic_task_count_;
    static constinit bool preempt_enabled_;
#if CONFIG_MEMORY_BUDGET
    // Issue #375: §11.6 all-or-nothing — every access via __atomic
    // builtins (reserve CAS / release fetch-add / relaxed loads).
    static constinit uint64_t memory_budget_pages_;
#endif
    static constinit bool suppress_terminated_log_;

    /// @brief Shared reap termination tail (issue #255 H8): terminated-line
    ///        report + cleanup + pinned-aware free.  Caller holds
    ///        scheduler_lock_ on the reap path (never the current task —
    ///        the idle-recreate arm guarantees a live idle).
    static void note_termination_and_free(TaskControlBlock *t) noexcept;

    /// @brief Injected test-runner context (PfA-A).  nullptr in production so
    ///        all test flags resolve to their compile-time-false defaults.
    // NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
    static TestContext *test_context_;

    /// @brief Canonical lock order (issue #369 T2, binding): scheduler_lock_
    ///        > zombie_lock_ > wake_mailbox_lock_[cpu].  Ready-queue ops run
    ///        under scheduler_lock_ (no rq-internal lock exists).  ISR paths
    ///        take the OUTER/global lock try_lock-only (skip on contention,
    ///        never block); leaf takes (e.g. mailbox_publish) may block under
    ///        the documented IF=0 exclusion.  Leaf takes require global-held OR IRQs-off (never
    ///        leaf→global: spinlocks are non-recursive).  holder() returns
    ///        the locker RA or nullptr — use it for held/not-held checks,
    ///        not cross-CPU owner identity.
    /// @brief Deferred-switch apply gate (issue #582, binding):
    ///        INV-APPLY-1 — an ISR epilogue may apply a deferred switch only
    ///        when the interrupted context holds no scheduler_lock_ take:
    ///        scheduler_lock_depth_own() == 0 AND scheduler_lock_held() ==
    ///        false.  Both conjuncts are required: SchedulerLockGuard marks
    ///        depth AFTER lock() and clears it BEFORE unlock(), so each
    ///        conjunct alone leaves an unmarked-but-locked window.  Fail
    ///        direction: defer (never apply, never cancel).
    ///        INV-APPLY-1a — stated over LIVE contexts only.  A TERMINATED /
    ///        REAPED context cannot resume its critical section; that is
    ///        unrecoverable state, never a suspension risk.  There is NO
    ///        lock-recovery mechanism (SpinLock::holder_ is a return address
    ///        with no TCB identity); such state is caught fail-closed by the
    ///        deadline escalations (INV-APPLY-2 / INV-PARK-2), never repaired.
    ///        INV-APPLY-2 — deferral is non-destructive (no writes to the arm
    ///        atoms) and tick-deadline bounded: >=1 tick warns once
    ///        ([S582-APPLY-DEFER-STUCK]), >=8 ticks with the lock still held
    ///        fails closed (dump + panic), >=8 ticks with the lock free
    ///        re-arms (SCHED+19, arm retained).  No arm is ever cancelled
    ///        because of a deferral streak.
    ///        INV-APPLY-3 — deny is absolute; force_apply (terminate-driven,
    ///        issue #221) is a selector to attempt an apply, never an
    ///        override of INV-APPLY-1.  On deny the arm AND the force bit are
    ///        retained (deny-and-rearm); the next epilogue retries.
    // NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
    static sync::SpinLock scheduler_lock_;
    /// @brief Per-CPU O(1) ready queues (issue #25 C1).  Queue[CPU] holds
    ///        only tasks affine to CPU C (lowest-set-bit targeting).  The
    ///        SINGLE global scheduler_lock_ serializes all mutations (no
    ///        new lock discipline); cross-CPU wakes go through the
    ///        mailbox+IPI path, never direct remote enqueue.  There is
    ///        deliberately NO queue[0] alias: every use site names its CPU
    ///        explicitly so AP paths cannot silently hit the BSP queue
    ///        (removing ready_queue_ turns misses into compile errors).
    // NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
    static ReadyQueueManager ready_queues_[CONFIG_MAX_CPUS];
    /// @brief Balancer moves sourced from each CPU since boot
    ///        (issue #61).  Own-CPU writes under scheduler_lock_;
    ///        readers use atomics; reset by reset_migration_counts().
    static uint64_t migration_count_[CONFIG_MAX_CPUS];
    /// @brief Stranded-READY rescues since boot (issue #249).  Tick-owned
    ///        write under scheduler_lock_; readers use atomics; reset by
    ///        reset_sched_oracles_for_test().
    static uint64_t stuck_rescue_count_;
    /// @brief Flagged-orphan READY rescues since boot (issue #582).  Same
    ///        ownership/discipline as stuck_rescue_count_; reset by
    ///        reset_sched_oracles_for_test().
    static uint64_t orphan_rescue_count_;
    /// @brief Nowhere-linked AlreadyQueued observations since boot (issue
    ///        #600 Part 1). Same ownership/discipline as
    ///        stuck_rescue_count_; reset by
    ///        reset_sched_oracles_for_test().
    static uint64_t runq_nowhere_linked_count_;
    /// @brief EDF-eligible stranded-READY rescues since boot (issue #600
    ///        Part 2, INV-RQ-4). Same ownership/discipline as
    ///        stuck_rescue_count_; reset by
    ///        reset_sched_oracles_for_test().
    static uint64_t edf_orphan_rescue_count_;
    /// @brief EDF chain drops since boot (issue #600 Part 3, INV-RQ-5).
    ///        Same ownership/discipline as stuck_rescue_count_; reset by
    ///        reset_sched_oracles_for_test().
    static uint64_t edf_chain_drop_count_;
    /// @brief EDF unreachable-from-head observations since boot (issue #601,
    ///        INV-RQ-6). Same discipline; reset by
    ///        reset_sched_oracles_for_test().
    static uint64_t edf_unreachable_count_;
    /// @brief Ready link/flag desync observations since boot (issue #582
    ///        INV-RQ-3 oracle: link/flag mismatches seen by the typed API).
    ///        Same ownership/discipline as stuck_rescue_count_; reset by
    ///        reset_sched_oracles_for_test().
    static uint64_t runq_link_flag_desync_count_;
    /// @brief Hint-miss forced clears (issue #582 §5.5: flag+prio reset on
    ///        a provably unlinked node).  Same discipline; same reset.
    static uint64_t runq_desync_forced_clear_;
    /// @brief restore_level failures rebuilt from all_tasks_ (#582 §5.5).
    ///        Same ownership/discipline; same reset.
    static uint64_t restore_drop_rebuilt_;
    /// @brief Enqueue refusals: already-queued (issue #582 §5.5, no-op +
    ///        DEBUG membership assert).  Same discipline; same reset.
    static uint64_t rqm_enqueue_refused_already_;
    /// @brief Enqueue refusals: invalid TCB (issue #582 §5.5, byte-identical
    ///        + one-shot ERROR + sweep rescue).  Same discipline; same reset.
    static uint64_t rqm_enqueue_refused_invalid_;
    /// @brief F4 admin-stop counters (issue #557, INV-ADM-1/9/11/16).
    ///        Same ownership/discipline as stuck_rescue_count_; reset by
    ///        admin_stats_reset_for_test().  The backstop counter is
    ///        must-read-0 outside the dedicated negative test.
    static uint64_t adm_wake_absorbed_count_;
    static uint64_t adm_wake_backstop_count_;
    static uint64_t adm_stop_deferred_count_;
    static uint64_t adm_resumed_count_;
    static uint64_t adm_wdog_paused_count_;
    static uint64_t adm_wdog_rearmed_count_;
    static uint64_t adm_deadline_paused_count_;
    /// @brief F4 park tail (issue #557): latches the pre-park
    ///        disposition, screens supervision, removes the deadline
    ///        node.  Caller holds scheduler_lock_ + IF=0; the target is
    ///        live, unparked and stoppable.  Shared by the direct
    ///        suspend path and the tick deferred-stop consumer so the
    ///        two parks are bit-identical.
    static void admin_park_locked(TaskControlBlock &target,
                                  AdminPrevState prev) noexcept;
    /// @brief Rescue scan bound per tick (issue #249, RT budget bound).
    ///        Shared by the stranded-READY and IPC-wake sweeps.
    static constexpr uint64_t STRANDED_RESCUE_SCAN_MAX = CONFIG_MAX_TASKS;
    /// @brief IPC-wake-sweep deferral backstop (#642): consecutive ticks a
    ///        parked-with-mail waiter is observed with dispatchable work
    ///        outstanding before the net confirms anyway.  A queued waker
    ///        is dispatched at the next dispatch point (<=1 tick); N=8
    ///        (cap) because rv64 TCG stretches the same wall-clock waker
    ///        delay over more ticks than x86 (healthy 6-tick busy streaks
    ///        on rv64 vs <=3 on x86; erratum 2026-11-30: the v4b plan's
    ///        N-tuning rule could never fire since elapsed saturates at
    ///        N-1 — the trigger is backstop confirms in healthy runs).
    ///        Genuine-loss heal bound <= N+1 ticks.  Named, no magic number.
    static constexpr uint8_t kIpcWakeBackstopTicks = 8;
    /// @brief IPC-wake rescues since reset (M2 follow-up #545 SILENT).
    ///        Detection-first: must stay 0 in a healthy run — every firing
    ///        proves a lost wakeup on an IPC wait channel.  Monotonic like
    ///        stuck_rescue_count_ (never rewound by snapshot restore);
    ///        reset via SchedOracles family (reset_sched_oracles_for_test()).
    static uint64_t ipc_wake_rescue_count_;
#if defined(CONFIG_DEBUG)
    // Issue #556: direct-switch oracle storage (INV-DS-4/INV-DS-5).
    // DEBUG-only; release has no storage and no increments.
    static uint64_t ds_attempted_;
    static uint64_t ds_armed_;
    static uint64_t ds_refused_in_flight_;
    static uint64_t ds_refused_isr_;
    static uint64_t ds_refused_irq_guard_;
    static uint64_t ds_waived_depth_guard_;
    static uint64_t ds_refused_sched_lock_;
    static uint64_t ds_refused_lock_contract_;
    static uint64_t ds_refused_no_candidate_;
    static uint64_t ds_refused_not_dispatchable_;
    static uint64_t ds_unexpected_unmarked_;
#endif
    // Per-counter ipc_wake_rescue removed — use SchedOracles family (#609).
    /// @brief Starvation-breaker trigger (issue #598; was top-identity,
    ///        issue #242): consecutive ticks the victim band was denied
    ///        while lower non-idle READY levels wait before exactly one
    ///        dispatch of the lowest eligible band is forced.  Fixed
    ///        constant, deadline-agnostic, so worst-case interference stays
    ///        one forced tick per N = 20 denied ticks (20 ms delay ceiling
    ///        at 1 kHz) in both builds.
    static constexpr uint32_t kStarvationBreakerTicks = 20;
    /// @brief Breaker observation per CPU: victim band under watch
    ///        (STARVABLE_NONE = no victim watched; diagnostic mirror of the
    ///        lowest ready band below top), consecutive denied ticks.
    ///        Tick-owned writes under scheduler_lock_; policy-runtime only —
    ///        reset by reset_starvation_breaker() on init and snapshot
    ///        restore, never preserved across tests.  Counter-only: task
    ///        priorities are never mutated (PI/admission untouched).
    static uint64_t starve_level_[CONFIG_MAX_CPUS];
    static uint32_t starve_ticks_[CONFIG_MAX_CPUS];
    /// @brief EDF yield-release trigger (issue #667, INV-EDF-4): shares the
    ///        kStarvationBreakerTicks window and the single 1-in-20 budget
    ///        with the bitmap breaker — one window's forced dispatch is spent
    ///        either on the bitmap victim or on the EDF head, never both.
    static constexpr uint32_t kEdfReliefDenyTicks = kStarvationBreakerTicks;
    /// @brief Yield-release latch + EDF denial counter, per CPU (issue #667).
    ///        Tick-owned writes under scheduler_lock_; policy-runtime only —
    ///        reset by reset_starvation_breaker() on init and snapshot
    ///        restore (INV-EDF-8), never preserved across tests. Set by
    ///        reschedule() on a voluntary yield with a releasable EDF head;
    ///        consumed once by next_task(); cleared at every RMS tail.
    static uint8_t edf_yield_release_[CONFIG_MAX_CPUS];
    static uint32_t edf_deny_ticks_[CONFIG_MAX_CPUS];
    /// @brief Read the yield-release latch (test/diagnostic context only).
    static bool edf_yield_release_armed() noexcept;
    /// @brief Read the EDF denial counter (test/diagnostic context only).
    static uint64_t edf_deny_ticks() noexcept;
    /// @brief Consume the yield-release latch (dispatch only): returns the
    ///        latched value and clears it unconditionally (INV-EDF-3 —
    ///        one dispatch max, never two ticks).
    static bool edf_yield_release_take(uint64_t cpu) noexcept;
    /// @brief Forced pick below @p top for the breaker: lowest eligible
    ///        non-idle READY level under top (the maximally-waiting victim),
    ///        eligibility-filtered exactly like next_task() (READY/RUNNING,
    ///        affine here, never current).  Per-band-fairness escalation is
    ///        tracked in issue #599; until then middle backlogged bands keep
    ///        strict service whenever the top drains.
    ///        Ineligible heads are dequeued-dropped like next_task(); the
    ///        drop loop is bounded (each iteration unlinks >= 1 node or
    ///        clears >= 1 stale bit, both finite).
    /// @return Dispatchable TCB (already dequeued, INV-2 clean), or nullptr
    ///         when nothing below top is eligible (caller falls back to the
    ///         strict pick).
    static TaskControlBlock *next_task_below(uint64_t top) noexcept;
    /// @brief Resets breaker observation on every CPU (init + restore).
    static void reset_starvation_breaker() noexcept;
    /// @brief Rescue warn cadence (issue #249): a warn per rescue feeds
    ///        serial + redraw timing back into the race window it reports
    ///        (observed self-sustaining flood). Log the 1st rescue and
    ///        every Nth; the exact counter stays the detector.
    static constexpr uint64_t STRANDED_RESCUE_WARN_EVERY = 64;
    /// @brief EDF membership audit cadence (issue #601, INV-AUDIT-4):
    ///        amortized walk once per 64 ticks (~0.64 s at 100 Hz).
    static constexpr uint64_t EDF_MEMBERSHIP_AUDIT_PERIOD = 64;
    /// @brief Decayed load averages (issue #172, top loadavg triplet).
    ///        Integer EMA of the per-tick non-idle sample, updated on the
    ///        BSP on_tick() tail under scheduler_lock_; readers use
    ///        atomic loads.  Tickless windows skip decay (stale, bounded).
    static uint64_t loadavg_1min_;
    static uint64_t loadavg_5min_;
    static uint64_t loadavg_15min_;
    /// @brief Deadline-ordered intrusive list for O(1) expired-task detection.
    // NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
    static DeadlineList deadline_list_;
    static constinit TaskControlBlock *idle_task_;
    /// @brief Per-CPU idle tasks (issue #25 C1).  [0] is the BSP idle
    ///        (created in init()); APs create their own after the
    ///        scheduler start-gate.  get_idle_task() keeps returning [0].
    static TaskControlBlock *idle_tasks_[CONFIG_MAX_CPUS];

    static constinit TaskControlBlock *shell_task_ptr_;
    static constinit TaskControlBlock *harness_task_ptr_;

    /// @brief Zombie list — intrusive singly-linked list of terminated
    ///        tasks awaiting deferred cleanup by the idle task.
    ///        push = release_zombie (under scheduler_lock_), pop =
    ///        cleanup_step (IRQ-guarded) or flush_zombies (under lock).
    static constinit TaskControlBlock *zombie_head_;
    static constinit TaskControlBlock *zombie_tail_;
    static constinit uint64_t zombie_count_;
    /// @brief Zombie-list leaf lock (issue #25 C1): caller-holds protocol.
    ///        Push/flush callers hold the global lock and take the leaf;
    ///        pop/drain callers take global→leaf themselves and must hold
    ///        NO lock on entry (non-recursive SpinLock).  List surgery under
    ///        locks; cleanup()+MemPool::free() always AFTER release.
    // NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
    static sync::SpinLock zombie_lock_;
    /// @brief Cross-CPU wake mailbox (issue #25 C1): 4-slot ring per CPU
    ///        carrying (TCB*, id, generation) for tasks woken on a remote
    ///        CPU.  Overflow panics (fail-closed; unreachable in C1 flows).
    ///        Entries validated against id_table_ on drain (stale dropped).
    static constexpr uint64_t MAILBOX_SLOTS = 4;
    struct MailboxEntry {
        TaskControlBlock *task = nullptr;
        uint64_t id = 0;
        uint64_t generation = 0;
    };
    // NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
    static MailboxEntry wake_mailbox_[CONFIG_MAX_CPUS][MAILBOX_SLOTS];
    static constinit uint64_t wake_mailbox_count_[CONFIG_MAX_CPUS];
    // NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
    static sync::SpinLock wake_mailbox_lock_[CONFIG_MAX_CPUS];
    /// @brief AP quiesce flag (issue #25 C1): while set, the AP tick parks
    ///        (no dispatch/queue touch).  Set across teardown + snapshot
    ///        windows (with arm-cancel + global lock per the spec order).
    static constinit bool sched_quiesced_;
    /// @brief Quiesce nesting depth (issue #197): windows nest (tests
    ///        bracket set_affinity_err/balancer paths that quiesce
    ///        internally), so the flag clears only at the outermost exit.
    static constinit uint64_t sched_quiesce_depth_;
#if CONFIG_DEADLINE_MONITOR_TASK
    /// @brief Pointer to the deadline-monitor task (nullptr if not spawned).
    static constinit TaskControlBlock *s_monitor_task_;
    /// @brief Atomic handoff flag — on_tick() sets it, monitor_task_entry()
    ///        consumes it via atomic exchange (lock-free, no spinlock needed).
    // NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
    static bool s_scan_requested_;
    /// @brief Set by the test runner before executing test functions; cleared
    ///        afterward.  When true, on_tick() skips the monitor-wake path
    ///        (preventing the timer ISR from switching to the monitor during
    ///        a test, which would hang the test framework).
    ///        PfA-A: stored in the injected TestContext (see set_test_active).
#endif

    /// @brief Performs rate-monotonic scheduling decision.
    static void rate_monotonic_schedule() noexcept;

    /// @brief Publish a cross-CPU wake to CPU cpu's mailbox ring, then
    ///        IPI it (issue #25 C1).  Caller holds NO mailbox lock (taken
    ///        here, leaf).  Overflow panics (fail-closed bound).
    static void mailbox_publish(uint64_t cpu, TaskControlBlock &task) noexcept;
    /// @brief Drain the calling CPU's mailbox (validate + enqueue own).
    ///        Runs in the SCHED-IPI handler (IF=0, try_lock-gated by the
    ///        caller path — see sched_ipi_handler).
    static void mailbox_drain() noexcept;



/// @brief Own-CPU deferred-switch slot accessors (issue #25 C1).
/// Publish/consume pairing is per-CPU: every site names its slot through
/// these (tests run on the BSP and resolve to [0] automatically).
/// Explicit indexing (scheduler_save_rsp_to[c]) is used only for
/// cross-CPU operations (quiesce cancel, mailbox-adjacent paths).



    /// @brief Hash-table helpers for O(1) task-ID→TCB lookup.
    static uint64_t id_table_probe(uint64_t id);
    static bool id_table_insert(uint64_t id, TaskControlBlock *tcb);
    static void id_table_remove(TaskControlBlock *task);
    static TaskControlBlock *id_table_find(uint64_t id);
};

extern "C" {
/// @brief Per-CPU deferred-switch atoms (issue #25 C1).  Each CPU's timer
///        ISR publishes to its own slots; each CPU's ISR epilogue consumes
///        its own.  C++ indexes by arch::cpu_index(); x86_64 asm indexes via
///        gs:0x10 (INV-PC4 forbids BARE [rel scheduler_*]); riscv asm uses
///        the array base (== [0], single-core there).
///        scheduler_kernel_cr3 stays scalar (read-only after boot).
// NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
extern uint64_t *scheduler_save_rsp_to[CONFIG_MAX_CPUS];
// NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
extern uint64_t scheduler_load_rsp_from[CONFIG_MAX_CPUS];
// NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
extern uint64_t scheduler_load_cr3_from[CONFIG_MAX_CPUS];
// NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
extern uint64_t scheduler_load_tls_from[CONFIG_MAX_CPUS];
// NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
extern uint64_t scheduler_next_task_id[CONFIG_MAX_CPUS];
/// @brief Kernel-stack range of the task being dispatched.  isr_stubs.asm
///        verifies scheduler_load_rsp_from lies within
///        [scheduler_load_kstack_base, scheduler_load_kstack_top) before iretq.
/// @brief Kernel-stack range of the task being dispatched (per-CPU).
///        isr_stubs.asm verifies the load RSP lies within range before iretq.
// NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
extern uint64_t scheduler_load_kstack_base[CONFIG_MAX_CPUS];
// NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
extern uint64_t scheduler_load_kstack_top[CONFIG_MAX_CPUS];
/// @brief Valid stack window of the save target published with the arm
///        (#718 INV-SAVE-OWNER-1; 0 = none).  Read by the runner-change
///        hook, cleared with the arm.
// NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
extern uint64_t scheduler_save_stack_base[CONFIG_MAX_CPUS];
// NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
extern uint64_t scheduler_save_stack_top[CONFIG_MAX_CPUS];
/// @brief Per-CPU generation sequence counter for the deferred-switch pair
///        (publish-then-bump-then-arm protocol; asm re-verifies before apply).
// NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
extern uint64_t scheduler_switch_generation[CONFIG_MAX_CPUS];
/// @brief Static kernel PML4 (physical).  isr_stubs.asm falls back to this when
///        scheduler_load_cr3_from is null/outdated while returning to the
///        kernel/harness context.
// NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
extern uint64_t scheduler_kernel_cr3;
/// @brief Per-CPU reschedule request flag (task-context producers; each
///        CPU's timer ISR is the sole publisher of its own switch buffer —
///        the single-writer-per-tick discipline from the two-publisher fix).
// NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
extern bool scheduler_need_resched[CONFIG_MAX_CPUS];
/// @brief Per-CPU one-shot force-apply for terminate-driven arms (issue
///        #221).  Set by switch_away_from_terminating when it publishes (or
///        keeps) a switch-away arm; the riscv64 trap epilogue applies the
///        pending arm unconditionally while set, then clears it.  Without
///        this, a terminating task's epilogue can gate-skip the arm and
///        sret back into the dead task (double-fault park, IRQs masked).
// NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
extern uint64_t scheduler_force_apply[CONFIG_MAX_CPUS];
/// @brief Current ISR nesting depth (single-core archs ONLY: the plain
///        global in global_state.cpp, read via isr_nesting_own()).
///        On x86_64 the depth lives in per_cpu[cpu].isr_nesting_depth
///        (gs:0x20, issue #27) with NO global definition — any bare use
///        here fails to link by design (migration proof).  Do not add
///        readers of this symbol; use isr_nesting_own().
// NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
#if !defined(CONFIG_ARCH_X86_64)
extern uint64_t isr_nesting_depth;
#endif
/// @brief Monotonic counter incremented on every detected scheduler corruption
///        (invalid TCB magic, RSP outside kernel-stack range, etc).
///        Reset to zero in test_isolate restore; test framework fails any test
///        where the counter advanced.
// NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
extern uint64_t scheduler_corruption_count;
/// @brief Monotonic counter incremented on each successful deadline-
///        detection scan in on_tick().  Used by tests to verify that
///        the scan completes without aborting.  If a test expects the
///        scan to run (e.g. after setting up a deadline miss) but the
///        counter did not advance, the try_lock was contended or a
///        corruption panic aborted the scan.
// NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
extern uint64_t deadline_detection_integrity;
/// @brief Highest isr_nesting_depth observed inside the #NM handler (issue
///        #93, INV-FPU2 pin).  Reset in test_isolate restore; a #NM storm
///        must keep it <= baseline + 1 (interrupt-gate #NM can never nest a
///        timer ISR inside the owner-swap).
// NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
extern uint64_t fpu_nm_depth_max;
/// @brief #678: saturating ISR-depth exit counter (x86 jns guard and rv64
///        beqz guard both increment it).  Reset in test_isolate restore.
// NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
extern uint64_t g_depth_sat;
/// @brief #678: clamped-depth counter from the seam's per-task depth travel
///        (save or load clamp).  Evidence only; reset in test_isolate.
// NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
extern uint64_t g_depth_clamp;
/// @brief Tracks which task's FPU state is currently in the registers.
///        Single-core archs ONLY: the plain global in global_state.cpp, read
///        via fpu_owner_own().  On x86_64 the owner lives in
///        per_cpu[cpu].fpu_owner (gs:0x30, issue #151) with NO global
///        definition — any bare use here fails to link by design (migration
///        proof).  Do not add readers of this symbol; use fpu_owner_own().
// NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
#if !defined(CONFIG_ARCH_X86_64)
extern TaskControlBlock *fpu_owner;
#endif
}




#if CONFIG_DEADLINE_MISS_DETECTION
/// @brief Weak callback invoked when a task misses its deadline.
/// Called from ISR context (on_tick) or task context (deadline-monitor).
/// In ISR context: must not block; KILL action queues the death-publish
/// intent via the deferred-kill queue with cause DeathCause::Kill
/// (issue #516).
/// In task context (CONFIG_DEADLINE_MONITOR_TASK): may hold scheduler_lock_
/// and perform inline cleanup.
__attribute__((weak)) void
deadline_miss_handler(TaskControlBlock &task,
                      uint64_t missed_by_ticks) noexcept;
#endif

#if CONFIG_WCET_OVERRUN_DETECTION
/// @brief Weak callback invoked when a task exceeds its WCET.
/// Called from ISR context (on_tick) — must not block or allocate.
__attribute__((weak)) void
wcet_overrun_handler(TaskControlBlock *task,
                     uint64_t overrun_by_ticks) noexcept;
#endif

/// @brief Weak callback invoked when a task's watchdog expires.
/// Called from ISR context (on_tick) under scheduler_lock_ — must not
/// block; KILL action queues the death-publish intent via the
/// deferred-kill queue with cause DeathCause::Watchdog (issue #516;
/// deadline ACTION==3 precedent uses DeathCause::Kill). Always enters
/// the ring (TIMING+6 ERROR, fail-closed).
__attribute__((weak)) void
watchdog_expiry_handler(TaskControlBlock &task,
                        uint64_t overdue_by_ticks) noexcept;

/// @brief #718 weak test seam for a fail-closed snapshot identity mismatch.
///        The default (weak) definition returns false and the restore
///        panics.  A deterministic QE test may override it, latch the
///        failure and return true to observe the zero-write outcome.
__attribute__((weak)) bool
snapshot_match_fail_hook(const Scheduler::SnapshotMatchFailure &failure) noexcept;

} // namespace kernel
