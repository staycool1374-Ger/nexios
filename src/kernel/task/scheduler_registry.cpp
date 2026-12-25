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

/// @file scheduler_registry.cpp
/// @brief Task registry + task-set administration for Scheduler (issue #323).
///        Pure move out of scheduler.cpp: no logic changes.

#include <kernel/task/scheduler.hpp>
#include <kernel/task/affinity_path.hpp>
#include <kernel/task/sched_context.hpp>
#include <kernel/task/sched_context_internal.hpp>
#include <kernel/task/liveness_ledger.hpp> // issue #546-D reset wiring
#include <kernel/task/scheduler_registry_internal.hpp>
#include <kernel/task/scheduler_admission_internal.hpp> // issue #323 LIU bounds/exempt
#include <kernel/task/scheduler_integrity.hpp>         // issue #369 T1a validate_task_ptr
#include <kernel/task/scheduler_queue_internal.hpp>    // issue #323 edf_remove
#include <kernel/task/scheduler_switch_internal.hpp>    // issue #323 SwSlots (remove_task_err)
#include <kernel/task/idle_monitor.hpp>                 // issue #323 idle_note_progress
#include <kernel/task/tcb_write_log.hpp>                // issue #323 dump_tcb_write_log
#include <kernel/log/dmesg.hpp>                         // issue #323 dmesg ring
#include <kernel/memory/integrity.hpp>                  // issue #323 integrity checks
// Issue #542: no track_task_* calls remain in this file — tasks are
// counted at TCB birth, removed once in complete_teardown().
#include <kernel/arch/hal/ipi.hpp>                      // issue #351 arch::send_resched_ipi
#include <kernel/arch/timer.hpp>
#include <kernel/arch/gdt.hpp>
#include <kernel/arch/msr.hpp>
#include <kernel/arch/io.hpp>
#include <kernel/arch/hal/irq_guard.hpp>
#include <kernel/task/tick_watchdog.hpp> // M2 §6.2 item 6
#include <kernel/sync/spinlock_guard.hpp>
#include <lib/logger.hpp>
#include <assert.hpp>
#if defined(CONFIG_ARCH_X86_64)
#include <kernel/arch/x86_64/hal/smp.hpp> // issue #323 ap_count (sched_up_cpus)
#elif defined(CONFIG_ARCH_AARCH64)
#include <kernel/arch/aarch64/hal/smp.hpp> // issue #351 ap_count (sched_up_cpus)
#elif defined(CONFIG_ARCH_RISCV64)
#include <kernel/arch/riscv64/hal/smp.hpp> // issue #351 ap_count (sched_up_cpus)
#endif

namespace kernel {

using sched_admission::LIU_LEYLAND_BOUNDS;
using sched_admission::LIU_LEYLAND_LIMIT;
using sched_admission::LIU_LEYLAND_MAX_TASKS;
using sched_admission::server_budget_for_admission;
using sched_queue::edf_detach;
using sched_queue::edf_remove;
using sched_queue::invalidate_pending_switch_to;
using sched_verify::validate_task_ptr;

TaskControlBlock *const Scheduler::ID_TOMBSTONE =
    reinterpret_cast<TaskControlBlock *>(static_cast<uintptr_t>(1));

AllTasksRegistry Scheduler::all_tasks_;

constinit TaskControlBlock *Scheduler::id_table_[ID_TABLE_SIZE] = {};

constinit uint64_t Scheduler::next_task_id_ = 0;
constinit uint64_t Scheduler::sporadic_task_count_ = 0;
constinit bool Scheduler::preempt_enabled_ = false;
#if defined(CONFIG_DEBUG)
uint64_t g_test_skip_affinity_step = 0;
#endif
constinit bool Scheduler::suppress_terminated_log_ = false;

// Issue #598: breaker observation is the victim band under watch
// (STARVABLE_NONE = none) plus consecutive denied ticks on every CPU;
// reset_starvation_breaker() re-establishes this on init and snapshot
// restore (policy-runtime, never preserved across tests).
uint64_t Scheduler::starve_level_[CONFIG_MAX_CPUS];
uint32_t Scheduler::starve_ticks_[CONFIG_MAX_CPUS];
// Issue #667: yield-release latch + EDF denial counter (INV-EDF-8 — same
// reset discipline as the bitmap breaker above: init + snapshot restore,
// never preserved across tests).
uint8_t Scheduler::edf_yield_release_[CONFIG_MAX_CPUS];
uint32_t Scheduler::edf_deny_ticks_[CONFIG_MAX_CPUS];
    constinit TaskControlBlock *Scheduler::idle_task_ = nullptr;
TaskControlBlock *Scheduler::idle_tasks_[CONFIG_MAX_CPUS] = {};

    constinit TaskControlBlock *Scheduler::shell_task_ptr_ = nullptr;
    constinit TaskControlBlock *Scheduler::harness_task_ptr_ = nullptr;

uint64_t Scheduler::migration_count_[CONFIG_MAX_CPUS] = {};
uint64_t Scheduler::stuck_rescue_count_ = {};
uint64_t Scheduler::orphan_rescue_count_ = {};
#if defined(CONFIG_DEBUG)
// Issue #556: direct-switch oracle storage (see hpp; INV-DS-4/INV-DS-5).
uint64_t Scheduler::ds_attempted_ = {};
uint64_t Scheduler::ds_armed_ = {};
uint64_t Scheduler::ds_refused_in_flight_ = {};
uint64_t Scheduler::ds_refused_isr_ = {};
uint64_t Scheduler::ds_refused_irq_guard_ = {};
uint64_t Scheduler::ds_waived_depth_guard_ = {};
uint64_t Scheduler::ds_refused_sched_lock_ = {};
uint64_t Scheduler::ds_refused_lock_contract_ = {};
uint64_t Scheduler::ds_refused_no_candidate_ = {};
uint64_t Scheduler::ds_refused_not_dispatchable_ = {};
uint64_t Scheduler::ds_unexpected_unmarked_ = {};
#endif
// Issue #600 Parts 1-3 oracles (see hpp): corrected-reporter observations,
// EDF-orphan rescues, EDF chain drops. Same discipline as above.
uint64_t Scheduler::runq_nowhere_linked_count_ = {};
uint64_t Scheduler::edf_orphan_rescue_count_ = {};
uint64_t Scheduler::edf_chain_drop_count_ = {};
uint64_t Scheduler::edf_unreachable_count_ = {};
// Issue #582 INV-RQ-3 oracles + §5.5 miss-path counters (see hpp).
uint64_t Scheduler::runq_link_flag_desync_count_ = {};
uint64_t Scheduler::runq_desync_forced_clear_ = {};
uint64_t Scheduler::restore_drop_rebuilt_ = {};
uint64_t Scheduler::rqm_enqueue_refused_already_ = {};
uint64_t Scheduler::rqm_enqueue_refused_invalid_ = {};
// M2 follow-up (#545 SILENT): IPC-wake rescue detector (see hpp contract).
uint64_t Scheduler::ipc_wake_rescue_count_ = {};
uint64_t Scheduler::loadavg_1min_ = 0;
uint64_t Scheduler::loadavg_5min_ = 0;
uint64_t Scheduler::loadavg_15min_ = 0;

void Scheduler::set_priority(TaskControlBlock &task,
                             uint64_t new_prio) noexcept {

    ENSURE(scheduler_lock_depth_own() == 0); // issue #369 T2b: no reentrant take (non-recursive)
    ENSURE(validate_task_ptr(&task, "set_priority"));
    arch::IrqGuard irq_guard{};
    SchedulerLockGuard guard(scheduler_lock_);
    if (new_prio == task.priority)
        return;
    const uint64_t old_eff = effective_priority(&task);
    task.priority = new_prio;
    task.base_priority = new_prio;
    sched_context_priority_sync_locked(task);
    const uint64_t new_eff = effective_priority(&task);
    if ((task.in_ready_queue_ || task.in_edf_queue_) &&
        old_eff != new_eff) {
        move_priority(task, old_eff, new_eff);
    }
}

// ---------------------------------------------------------------------------
// Issue #25 C1: affinity (mailbox/quiesce/AP tick moved to scheduler_smp.cpp).
// ---------------------------------------------------------------------------

/// @brief Number of CPUs currently up (BSP + parked/running APs).
/// Issue #351 (up-cpu fix): x86_64 always counted APs; aarch64/riscv64
/// fell through to 1, clamping every set_affinity to CPU0. All three
/// arches publish kernel::smp::ap_count() from bring-up, so the
/// conditional covers all three (verified on -smp2: AP parked + IPI/SGI
/// loopback prove the counts before this gate opens).
static uint64_t sched_up_cpus() noexcept {
#if defined(CONFIG_ARCH_X86_64) || defined(CONFIG_ARCH_AARCH64) || \
    defined(CONFIG_ARCH_RISCV64)
    return 1 + kernel::smp::ap_count();
#else
    return 1;
#endif
}

// Allowed-CPU mask for `up` online CPUs (issue #255 H5: named helper for
// the nested ternary at the set_affinity_err site; cheap-compare-first
// order preserved; the up>=64 arm avoids the UB shift 1ULL<<64).
static uint64_t affinity_allowed_mask(uint64_t up) noexcept {
    if (up >= 64) {
        return ~0ULL;
    }
    if (up == 0) {
        return 0ULL;
    }
    return (1ULL << up) - 1;
}

/// @brief Issue #736: send the arch reschedule IPI to a remote target CPU
///        AFTER the enclosing scheduler_lock_ guard has been released.
///        Declared before SchedulerLockGuard so its destructor runs after the
///        lock guard's (reverse declaration order).  Unarmed (admission /
///        early-return refusals) destruction is a no-op; no lock is held at
///        send time (CROSS_CPU leaf, matching set_task_ready's contract).
class RemoteReschedOnExit {
  public:
    RemoteReschedOnExit() noexcept = default;
    void record_target(uint64_t cpu) noexcept {
        target_ = cpu;
        armed_ = true;
    }
    ~RemoteReschedOnExit() noexcept {
        if (armed_ && target_ != Scheduler::sched_cpu() &&
            target_ < sched_up_cpus())
            (void)arch::send_resched_ipi(target_);
    }
    RemoteReschedOnExit(const RemoteReschedOnExit &) = delete;
    RemoteReschedOnExit &operator=(const RemoteReschedOnExit &) = delete;

  private:
    uint64_t target_ = UINT64_MAX;
    bool armed_ = false;
};

// Issue #323 watchdog strand: budget/watchdog predicates live in scheduler_watchdog.cpp (file-static there).

errors::SchedulerError
Scheduler::set_affinity_err(TaskControlBlock &task, uint64_t mask) noexcept {

    ENSURE(scheduler_lock_depth_own() == 0); // issue #369 T2b: no reentrant take (non-recursive)
    ENSURE(validate_task_ptr(&task, "set_affinity_err"));
    // Quiesce window fences the lock-free AP current-apply path (spec
    // §3.4.5): with arms cancelled and AP dispatch parked, the running
    // check below is stable across the dequeue+enqueue.
    arch::IrqGuard irq_guard{};
    affinity_step(AffinitySteps::Validate);
    quiesce_enter();
    affinity_step(AffinitySteps::QuiesceEnter);
    SchedulerLockGuard guard(scheduler_lock_);
    uint64_t up = sched_up_cpus();
    uint64_t allowed = affinity_allowed_mask(up);
    if ((mask & allowed) == 0) {
        Logger::warn(
            "sched: set_affinity id=%u mask=0x%lx clamps to CPU0", task.id,
            mask);
        mask = 1;
    }
    mask &= allowed;
    if (task.is_user_ && mask != 1) {
        // Shared-TSS limitation (spec §3.4.5): user tasks stay on CPU0.
        static bool warned = false;
        if (!warned) {
            warned = true;
            Logger::warn(
                "sched: user task id=%u forced to CPU0 (no per-CPU TSS)",
                task.id);
        }
        mask = 1;
    }
    affinity_step(AffinitySteps::MaskClamp);
    if (is_current_on_any_cpu(&task) && &task != current_task()) {
        Logger::warn("sched: set_affinity id=%u refused (running)", task.id);
        affinity_step(AffinitySteps::Refuse);
        quiesce_exit();
        affinity_step(AffinitySteps::QuiesceExit);
        return errors::SCHED_ERR_OK; // no-op refuse: legacy success contract
    }
    if (task.cpu_affinity != mask) {
        // Issue #23: partitioned-EDF destination probe BEFORE any mutation.
        // The candidate is counted on the destination partition; denial
        // leaves mask, queues, EDF lists and tracker untouched
        // (fail-closed).  Exempt moves are always allowed.
        uint64_t m = (mask != 0) ? mask : 1U;
        uint64_t new_target =
            static_cast<uint64_t>(__builtin_ctzll(m));
        if (new_target >= CONFIG_MAX_CPUS)
            new_target = 0;
        if (new_target != queue_target(task) &&
            !admission_exempted(task)) {
            uint64_t util = 0;
            uint32_t bound = 0;
            errors::SchedulerError adm =
                admission_check_cpu_locked(task, new_target, &util, &bound);
            if (adm != errors::SCHED_ERR_OK) {
                Logger::warn("sched: set_affinity id=%u denied move to "
                             "CPU%u (err=%u, util=%u > bound=%u)",
                             task.id, new_target,
                             static_cast<uint64_t>(adm), util, bound);
                // Issue #234: partition admission denial enters the ring.
                log::dmesg_push_sev(log::ErrorSubsystem::TIMING,
                                    log::kDmesgBase_TIMING + 3,
                                    log::LogSeverity::WARN, task.name,
                                    static_cast<uintptr_t>(adm));
                affinity_step(AffinitySteps::Refuse);
                quiesce_exit();
                affinity_step(AffinitySteps::QuiesceExit);
                return adm;
            }
        }
        // Issue #25 C1: preserve queue membership across the move.  A
        // queued-but-BLOCKED task (legal: placement is stable across ticks
        // since nothing can dispatch it) must land in the new CPU's queue;
        // the old code only re-enqueued READY tasks and silently dropped
        // BLOCKED ones (smp_sched_cross_move).  was_queued covers every
        // state; the READY disjunct keeps the unqueued-READY enqueue.
        // Issue #23: route through the single enqueue/dequeue points so an
        // EDF-eligible task moves between deadline lists, not bitmaps
        // (a direct bitmap move would strand it in the wrong queue; the
        // EDF pop lazily drops non-READY heads, so BLOCKED placement is
        // equally safe in either queue).
        bool was_queued = task.in_ready_queue_ || task.in_edf_queue_;
        if (was_queued) {
            dequeue_ready(task);
        }
        affinity_step(AffinitySteps::DequeueOld);
        task.cpu_affinity = mask;
        // Issue #25 C1: never enqueue a task the scheduler doesn't own.
        // create → set_affinity → add_task is the API pattern: at
        // set_affinity time the task isn't registered yet, and the direct
        // enqueue below (no enqueue_ready H2 guard on this path) would link
        // it into a ready queue; add_task then resets its runq links while
        // still linked → intrusive-list corruption → AP next_task garbage
        // → #GP at iret (smp_sched_ap_runs_pinned).  Record the mask now;
        // add_task enqueues after registration.
        bool owned = (Scheduler::find_task(task.id) == &task);
        if (was_queued ||
            (owned && task.state == TaskState::READY &&
             !task.in_ready_queue_ && !task.in_edf_queue_)) {
            enqueue_ready(task);
        }
        affinity_step(AffinitySteps::ReenqueueTarget);
        affinity_step(AffinitySteps::PinUpdate);
    }
    quiesce_exit();
    affinity_step(AffinitySteps::QuiesceExit);
    return errors::SCHED_ERR_OK;
}

void Scheduler::set_affinity(TaskControlBlock &task, uint64_t mask) noexcept {
    // Issue #23: legacy warn-only wrapper — denial is logged inside
    // set_affinity_err and swallowed here; fallible callers use _err.
    (void)set_affinity_err(task, mask);
}

errors::SchedulerError
Scheduler::set_tls_base_err(TaskControlBlock &task, uint64_t base) noexcept {

    ENSURE(scheduler_lock_depth_own() == 0); // issue #369 T2b: no reentrant take (non-recursive)
    // Issue #74: IrqGuard spans the gate + live write (re-audit S3) — a
    // preemption between is_current and the register write would load a
    // stale base. The spinlock covers the store only, never a reschedule.
    arch::IrqGuard irq_guard{};
    {
        SchedulerLockGuard guard(scheduler_lock_);
        TaskControlBlock *cur = current_task();
        if (!cur)
            return errors::SCHED_ERR_NO_CURRENT;
        (void)cur;
        task.tls_base_ = base;
    }
    if (&task == Scheduler::current_task()) {
        // Target is the running task: apply now (§13 crt0 sequence).
#if defined(CONFIG_ARCH_X86_64)
        arch::wrmsr(arch::MSR_FS_BASE, base);
#elif defined(CONFIG_ARCH_AARCH64)
        arch::write_tpidr_el0(base);
#elif defined(CONFIG_ARCH_RISCV64)
        arch::write_tp(base);
        // P2 rv64: the trap epilogue restores TP from the per-trap OFF_TP
        // save area (syscall_entry.S exit-consume), clobbering the live
        // write above before userspace resumes — the first errno touch
        // then faults at VA 0. Publish through the deferred slot as well
        // so this trap's exit-consume applies the base to the save area.
        // Trap-context only (nesting depth > 0): direct Syscall::handle
        // calls from kernel/test context have no trap exit to consume
        // the slot, and a stale slot would leak into the next trap's
        // epilogue on this hart (single-hart, SIE-clear: no other
        // publisher can interleave a genuine trap's arm).
        // Issue #718: an arm-free slot owns this non-arm deferred update.
        // While an arm is pending, its TLS must never be overwritten by
        // this publication - fail closed (skip) when save_rsp_to != 0 or
        // next_task_id != UINT64_MAX; the arm's own committed apply
        // publishes the correct base.  The rv64 no-arm exit consumes the
        // slot only under the same predicate (save-first clear order).
        if (isr_nesting_own() != 0 &&
            __atomic_load_n(&Scheduler::SwSlots::save_rsp_to(),
                            __ATOMIC_ACQUIRE) == nullptr &&
            __atomic_load_n(&Scheduler::SwSlots::next_task_id(),
                            __ATOMIC_ACQUIRE) == UINT64_MAX) {
            __atomic_store_n(&Scheduler::SwSlots::load_tls_from(), base,
                             __ATOMIC_RELEASE);
        }
#endif
    }
    return errors::SCHED_ERR_OK;
}

// ---------------------------------------------------------------------------
// balancer_tick — RT load balancer (issue #61)
// ---------------------------------------------------------------------------

uint64_t Scheduler::migration_count(uint64_t cpu) noexcept {
    return __atomic_load_n(&migration_count_[cpu % CONFIG_MAX_CPUS],
                           __ATOMIC_ACQUIRE);
}

uint64_t Scheduler::get_affinity(const TaskControlBlock &task) noexcept {
    ENSURE(validate_task_ptr(&task, "get_affinity"));
    return task.cpu_affinity;
}

bool Scheduler::is_rt_task(const TaskControlBlock &task) noexcept {
    ENSURE(validate_task_ptr(&task, "is_rt_task"));
    return task.period_ticks != 0 &&
           task.period_ticks != TaskControlBlock::NO_PERIOD;
}

uint64_t Scheduler::up_cpu_count() noexcept {
    return sched_up_cpus();
}

void Scheduler::reset_migration_counts() noexcept {
    for (uint64_t c = 0; c < CONFIG_MAX_CPUS; ++c)
        __atomic_store_n(&migration_count_[c], 0ULL, __ATOMIC_RELAXED);
}

void Scheduler::reset_starvation_breaker() noexcept {
    // Issue #242: unwatched (NONE) with zero count on every CPU.
    // Zero-init would fake-watch level 0 (the idle band); like
    // scheduler_next_task_id above, the explicit reset is the owner.
    // Issue #667 INV-EDF-8: the yield-release latch and denial counter
    // ride the same single reset point.
    for (uint64_t c = 0; c < CONFIG_MAX_CPUS; ++c) {
        starve_level_[c] = PriorityMap::STARVABLE_NONE;
        starve_ticks_[c] = 0;
        edf_yield_release_[c] = 0;
        edf_deny_ticks_[c] = 0;
    }
}

bool Scheduler::edf_yield_release_armed() noexcept {
    return edf_yield_release_[sched_cpu() % CONFIG_MAX_CPUS] != 0;
}

bool Scheduler::edf_yield_release_take(uint64_t cpu) noexcept {
    const uint64_t c = cpu % CONFIG_MAX_CPUS;
    const bool latched = edf_yield_release_[c] != 0;
    edf_yield_release_[c] = 0;
    return latched;
}

uint64_t Scheduler::edf_deny_ticks() noexcept {
    return edf_deny_ticks_[sched_cpu() % CONFIG_MAX_CPUS];
}

void Scheduler::note_rqm_enqueue_refused_already() noexcept {
    __atomic_fetch_add(&rqm_enqueue_refused_already_, 1ULL, __ATOMIC_RELAXED);
}

void Scheduler::note_rqm_enqueue_refused_invalid() noexcept {
    __atomic_fetch_add(&rqm_enqueue_refused_invalid_, 1ULL, __ATOMIC_RELAXED);
}

void Scheduler::note_runq_desync_forced_clear() noexcept {
    __atomic_fetch_add(&runq_desync_forced_clear_, 1ULL, __ATOMIC_RELAXED);
}

void Scheduler::note_restore_drop_rebuilt() noexcept {
    __atomic_fetch_add(&restore_drop_rebuilt_, 1ULL, __ATOMIC_RELAXED);
}

void Scheduler::note_runq_link_flag_desync() noexcept {
    __atomic_fetch_add(&runq_link_flag_desync_count_, 1ULL, __ATOMIC_RELAXED);
}

void Scheduler::clear_park_test_members() noexcept {
    SchedulerLockGuard guard(scheduler_lock_);
    uint64_t scanned = 0;
    for (auto *t = all_tasks_.first_ptr();
         t != nullptr && scanned < CONFIG_MAX_TASKS;
         t = all_tasks_.next_ptr(t)) {
        ++scanned;
        if (t->magic != TaskControlBlock::TCB_MAGIC)
            continue;
        t->park_test_member = false;
    }
}

Scheduler::SchedOracles Scheduler::read_sched_oracles() noexcept {
    SchedOracles o{};
    o.stuck_rescue = __atomic_load_n(&stuck_rescue_count_, __ATOMIC_RELAXED);
    o.flagged_orphan_rescue = __atomic_load_n(&orphan_rescue_count_, __ATOMIC_RELAXED);
    o.edf_orphan_rescue = __atomic_load_n(&edf_orphan_rescue_count_, __ATOMIC_RELAXED);
    o.runq_nowhere_linked = __atomic_load_n(&runq_nowhere_linked_count_, __ATOMIC_RELAXED);
    o.edf_chain_drop = __atomic_load_n(&edf_chain_drop_count_, __ATOMIC_RELAXED);
    o.link_flag_desync = __atomic_load_n(&runq_link_flag_desync_count_, __ATOMIC_RELAXED);
    o.desync_forced_clear = __atomic_load_n(&runq_desync_forced_clear_, __ATOMIC_RELAXED);
    o.restore_drop_rebuilt = __atomic_load_n(&restore_drop_rebuilt_, __ATOMIC_RELAXED);
    o.enqueue_refused_already = __atomic_load_n(&rqm_enqueue_refused_already_, __ATOMIC_RELAXED);
    o.enqueue_refused_invalid = __atomic_load_n(&rqm_enqueue_refused_invalid_, __ATOMIC_RELAXED);
    o.ipc_wake_rescue = __atomic_load_n(&ipc_wake_rescue_count_, __ATOMIC_RELAXED);
    o.edf_unreachable = __atomic_load_n(&edf_unreachable_count_, __ATOMIC_RELAXED);
    return o;
}

void Scheduler::reset_sched_oracles_for_test() noexcept {
    __atomic_store_n(&stuck_rescue_count_, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&orphan_rescue_count_, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&edf_orphan_rescue_count_, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&runq_nowhere_linked_count_, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&edf_chain_drop_count_, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&runq_link_flag_desync_count_, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&runq_desync_forced_clear_, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&restore_drop_rebuilt_, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&rqm_enqueue_refused_already_, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&rqm_enqueue_refused_invalid_, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&ipc_wake_rescue_count_, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&edf_unreachable_count_, 0ULL, __ATOMIC_RELAXED);
}

void Scheduler::balancer_tick() noexcept {
    // BSP-only cadence point (AP ticks are dispatch-only, spec §3.4.4).
    if (sched_cpu() != 0)
        return;
    uint64_t up = sched_up_cpus();
    if (up < 2)
        return;
    if (up > CONFIG_MAX_CPUS)
        up = CONFIG_MAX_CPUS;
    arch::IrqGuard irq_guard{};
    quiesce_enter();
    if (!scheduler_lock_.try_lock()) {
        quiesce_exit();
        return;
    }
    SchedulerLockGuard guard(scheduler_lock_, adopt_lock);
    // Bounded moves per tick (RT budget); depths recomputed per move.
    for (uint64_t move = 0; move < BALANCER_MAX_MIGRATIONS_PER_TICK;
         ++move) {
        uint64_t busy = 0;
        uint64_t idle = 0;
        uint64_t busy_depth = rq_for(0).depth();
        uint64_t idle_depth = busy_depth;
        for (uint64_t c = 1; c < up; ++c) {
            uint64_t depth = rq_for(c).depth();
            if (depth > busy_depth) {
                busy_depth = depth;
                busy = c;
            }
            if (depth < idle_depth) {
                idle_depth = depth;
                idle = c;
            }
        }
        if (busy == idle || busy_depth <= idle_depth + BALANCER_THRESHOLD)
            break;
        // Busiest queue: first movable task (set_affinity move fence:
        // queued, quiesced, non-RT/user/idle/current, owned, affine).
        TaskControlBlock *candidate = nullptr;
        for (auto *t = all_tasks_.first_ptr(); t != nullptr;
             t = all_tasks_.next_ptr(t)) {
            if (t->magic != TaskControlBlock::TCB_MAGIC)
                continue;
            if (!t->in_ready_queue_ || queue_target(*t) != busy)
                continue;
            if (t->state != TaskState::READY &&
                t->state != TaskState::BLOCKED)
                continue;
            if (t->is_user_ || is_idle_task(t) || is_rt_task(*t))
                continue;
            if (is_current_on_any_cpu(t) || find_task(t->id) != t)
                continue;
            if ((t->cpu_affinity & (1ULL << idle)) == 0)
                continue;
            candidate = t;
            break;
        }
        if (candidate == nullptr)
            break;
        // Issue #23: partitioned-EDF destination probe BEFORE the move.
        // Today's candidates are always non-RT (is_rt_task filter above),
        // hence admission-exempt, so this passes — it is the enforcement
        // point that keeps migration schedulable if an RT class ever
        // becomes migratable, and the hook #167 CPU-pinning will reuse.
        // Denial stops balancing for this tick (break: depths are
        // unchanged, so re-scanning would reselect the same candidate;
        // next tick retries).  No move, no count bump, no logging.
        if (!admission_exempted(*candidate) &&
            admission_check_cpu_locked(*candidate, idle, nullptr, nullptr) !=
                errors::SCHED_ERR_OK) {
            break;
        }
        // Move + re-pin (queue==target invariant, same as set_affinity;
        // remove() clears the queue flags, enqueue() re-arms them).
        rq_for(busy).remove(*candidate, candidate->rq_priority_);
        candidate->cpu_affinity = 1ULL << idle;
        rq_for(idle).enqueue(*candidate, effective_priority(candidate));
        __atomic_fetch_add(&migration_count_[busy], 1ULL, __ATOMIC_RELAXED);
    }
    guard.unlock();
    quiesce_exit();
}

void Scheduler::set_task_ready(TaskControlBlock &task) noexcept {
    ENSURE(validate_task_ptr(&task, "set_task_ready"));
    if (!sched_context_mark_ready_guarded(task)) {
        return;
    }
    if (scheduler_lock_depth_own() != 0) {
        set_task_ready_locked(task);
        return;
    }
    arch::IrqGuard irq_guard{};
    // F4 INV-ADM-1 layer a (issue #557): absorb before the liveness
    // capture below, hence before the READY write, the progress note,
    // the remote mailbox publish, the wake-while-current deferral, the
    // remote direct enqueue and the local enqueue_ready fallthrough.
    if (Scheduler::admin_absorb_wake(task)) {
        return;
    }
    // Issue #250 (audit): capture liveness BEFORE the READY write below.
    // The wake-while-current defer guard must observe the pre-wake state:
    // TERMINATED/REAPED tasks are never deferred (§12.1).
    const bool wake_live = (task.state != TaskState::TERMINATED &&
                            task.state != TaskState::REAPED);
    task.state = TaskState::READY;
    // Issue #285: wake = forward progress for the stall detector.
    idle_note_progress(task, arch::Timer::ticks());
    uint64_t target = queue_target(task);
    if (task.is_user_ && target != 0)
        target = 0; // shared-TSS backstop (see enqueue_ready)
    uint64_t here = sched_cpu();
    if (target != here) {
        uint64_t up = sched_up_cpus();
        if (target < up && up > 1) {
            // Remote up CPU: mailbox + SCHED IPI via the arch interface
            // (issue #351, slice-4: x86 LAPIC, aa64 SGI, rv64 SBI).
            // Target drains in its IPI handler and dispatches on its next
            // tick (≤1 tick latency). The send result stays unchecked (as
            // before): a refused send leaves the mailbox queued for the
            // next IPI/tick.
            mailbox_publish(target, task);
            (void)arch::send_resched_ipi(target);
            return;
        }
        // Target not up (or single-core build): direct-enqueue under the
        // global lock; the task waits like single-core parked work.
        // Issue #250: same wake-while-current deferral as enqueue_ready
        // (a task affine elsewhere can still be the local current after
        // an affinity change under it).  Issue #369 T2b: assert no
        // reentrant take exactly where the deadlock would occur (callers
        // such as on_tick wake paths may hold the lock on other branches).
        ENSURE(scheduler_lock_depth_own() == 0);
        SchedulerLockGuard guard(scheduler_lock_);
        if (&task == Scheduler::current_task()) {
            // Mirror enqueue_ready's defensive unlink (audit): the local
            // current may still be linked on another CPU's queue after an
            // affinity change under it; clearing flags without unlinking
            // orphans the node. `target` is already user-clamped above.
            if (wake_live) {
                task.state = TaskState::READY;
                task.ready_deferred_ = true;
            }
            if (task.in_ready_queue_) {
                rq_for(target).remove(task, task.rq_priority_);
            }
            if (task.in_edf_queue_)
                edf_remove(task, target);
            return;
        }
        // Typed commit (remove cleared flag+links+prio internally):
        // refusals are counted + reported, never silent.
        note_runq_enqueue_outcome(
            rq_for(target).enqueue(task, effective_priority(&task)), task,
            target);
        return;
    }
    enqueue_ready(task);
}

void Scheduler::set_task_ready_locked(TaskControlBlock &task) noexcept {
    ENSURE(validate_task_ptr(&task, "set_task_ready_locked"));
    if (!sched_context_mark_ready_guarded(task)) {
        return;
    }
    if (Scheduler::admin_absorb_wake(task)) {
        return;
    }
    if (task.state == TaskState::TERMINATED ||
        task.state == TaskState::REAPED) {
        return;
    }
    task.state = TaskState::READY;
    idle_note_progress(task, arch::Timer::ticks());
    enqueue_ready(task);
}

void Scheduler::init(const SchedulerConfig &cfg) {
    for (uint64_t i = 0; i < ID_TABLE_SIZE; ++i)
        id_table_[i] = nullptr;

    idle_task_ = TaskControlBlock::create(kernel::integrity::idle_task_main, 0,
                                          TaskControlBlock::NO_PERIOD);
    if (!idle_task_) panic("Scheduler::init: idle task OOM");
    // G2: after the panic guard the object is provably live — bind a
    // reference (docs/irqguard-ledger.md §G2-A).
    TaskControlBlock &idle = *idle_task_;
    if (sched_context_mark_ready_guarded(idle)) {
        idle.state = TaskState::READY;
    }
    __builtin_strncpy(idle.name, "idle", CONFIG_TASK_NAME_LEN - 1);
    idle.name[CONFIG_TASK_NAME_LEN - 1] = '\0';

    all_tasks_.append(*idle_task_);
    ENSURE(id_table_insert(idle_task_->id, idle_task_) && "id_table full at init");
    idle_tasks_[0] = idle_task_;
    set_current_ptr(idle_task_);
    sporadic_task_count_ = cfg.sporadic_task_count;
    preempt_enabled_ = cfg.preempt_enabled;
    suppress_terminated_log_ = cfg.suppress_terminated_log;

    // Static kernel CR3 for the isr_stubs.asm fallback when returning to the
    // kernel/harness context (VMM::init has already captured kernel_pml4_).
    scheduler_kernel_cr3 = VMM::get_kernel_pml4();
    // Issue #25 C1: next_id starts empty (UINT64_MAX) on every CPU.
    // Zero-init would fake-arm CPUs 1..7 (task ID 0, the idle, is valid).
    // Single owner here: init runs on the BSP before any AP exists.
    for (uint64_t c = 0; c < CONFIG_MAX_CPUS; ++c)
        scheduler_next_task_id[c] = UINT64_MAX;
    // Issue #242: breaker starts unwatched (zero-init would fake-watch the
    // idle band on every CPU).
    reset_starvation_breaker();
    // Issue #546-D: liveness ages/waits start cleared (no inherited denial).
    kernel::liveness::reset_liveness_ledger();

    // M2 §6.2 item 6: TSC-domain tick watchdog (fail-closed when the raw
    // counter is not calibrated yet; note_tick() retries enablement).
    tick_watchdog::init();

#if CONFIG_DEADLINE_MONITOR_TASK
    ensure_monitor();
#endif
}

TaskControlBlock *Scheduler::create_ap_idle(uint64_t cpu) noexcept {
    cpu %= CONFIG_MAX_CPUS;
    if (cpu == 0 || idle_tasks_[cpu] != nullptr)
        return idle_tasks_[cpu];
    // Table mutations under the global lock (blocking; the AP runs IF=0
    // here and the BSP never waits on the AP, so the take completes).
    ENSURE(scheduler_lock_depth_own() == 0); // issue #369 T2b: no reentrant take (non-recursive)
    SchedulerLockGuard guard(scheduler_lock_);
    if (idle_tasks_[cpu] != nullptr)
        return idle_tasks_[cpu];
    TaskControlBlock *idle = TaskControlBlock::create(
        kernel::integrity::ap_idle_main, 0, TaskControlBlock::NO_PERIOD);
    if (!idle)
        return nullptr;
    if (sched_context_mark_ready_guarded(*idle)) {
        idle->state = TaskState::READY;
    }
    idle->cpu_affinity = static_cast<uint64_t>(1) << cpu;
    __builtin_strncpy(idle->name, "apidle", CONFIG_TASK_NAME_LEN - 1);
    idle->name[CONFIG_TASK_NAME_LEN - 1] = '\0';
    all_tasks_.append(*idle);
    if (!id_table_insert(idle->id, idle))
        return nullptr;
    idle_tasks_[cpu] = idle;
    return idle;
}

// Issue #704 test-isolation seam: admit a live foreign task into the restored
// registry (see scheduler.hpp for the premise and the lock-free rationale).
bool Scheduler::admit_foreign_task(TaskControlBlock &t) noexcept {
    if (!validate_task_ptr(&t, "admit_foreign_task"))
        return false;
    if (find_task(t.id) == &t)
        return true; // idempotent
    if (all_tasks_.size() >= MAX_TASKS)
        return false;
    all_tasks_.append(t);
    if (!id_table_insert(t.id, &t)) {
        all_tasks_.remove(t);
        return false;
    }
    if (t.id >= next_task_id_)
        reset_next_task_id(t.id + 1);
    // #706 INV-1b: preserve the task's LIVE scheduling label - never launder
    // a blocked/terminated foreign task into RUNNING (that labelled a task
    // the AP was not running as RUNNING and blocked the idle dispatch).
    // Fail closed on anything outside the lifecycle enum's live set.
    switch (t.state) {
    case TaskState::RUNNING:
    case TaskState::READY:
    case TaskState::BLOCKED:
    case TaskState::TERMINATED:
        break;
    default:
        all_tasks_.remove(t);
        id_table_remove(&t);
        return false;
    }
    // Only runq/edf membership is neutralised: those links point into
    // pre-restore queue nodes that no longer exist, and the flags must match.
    t.in_ready_queue_ = false;
    t.in_edf_queue_ = false;
    t.runq_next_ = nullptr;
    t.runq_prev_ = nullptr;
    t.edf_next_ = nullptr;
    t.edf_prev_ = nullptr;
    return true;
}

void Scheduler::detach_foreign_task(TaskControlBlock &t) noexcept {
    if (find_task(t.id) != &t)
        return; // not a member
    all_tasks_.remove(t);
    id_table_remove(&t);
}

void Scheduler::register_task(TaskControlBlock &task) {
    ENSURE(scheduler_lock_depth_own() == 0); // issue #369 T2b: no reentrant take (non-recursive)
    ENSURE(validate_task_ptr(&task, "register_task"));
    SchedulerLockGuard guard(scheduler_lock_);
    ENSURE(id_table_insert(task.id, &task) && "id_table full");
    all_tasks_.append(task);
    if (task.period_ticks > 0 && task.deadline_ticks > 0) {
        deadline_list_.insert(task);
    }
    // Issue #582: typed detach (fresh TCB — splice no-ops, membership
    // cleared as one unit) instead of raw field writes.
    rq_for(queue_target(task)).detach(task);
    // Issue #542: no track_task_add here — birth accounting lives in the
    // TCB factories (init_task_common/clone/spawn_thread); registration
    // is not accounting.
}

void Scheduler::add_task(TaskControlBlock &task) {

    ENSURE(scheduler_lock_depth_own() == 0); // issue #369 T2b: no reentrant take (non-recursive)
    RemoteReschedOnExit wake{}; // #736: destructor runs after lock guard
    SchedulerLockGuard guard(scheduler_lock_);
    ENSURE(validate_task_ptr(&task, "add_task"));
    ENSURE(task.state == TaskState::READY);
    ENSURE(id_table_insert(task.id, &task) && "id_table full");
    all_tasks_.append(task);
    if (task.period_ticks > 0 && task.deadline_ticks > 0) {
        deadline_list_.insert(task);
    }
    // Issue #19: route through enqueue_ready so EDF-eligible tasks land in
    // the deadline-ordered list.  A direct bitmap enqueue here would make
    // every new deadline task priority-dispatched (EDF silently dead).
    // Issue #582: typed detaches (fresh TCB — splices no-op, membership
    // cleared as one unit) instead of raw field writes.
    rq_for(queue_target(task)).detach(task);
    edf_detach(task);
    enqueue_ready(task);
    wake.record_target(queue_target(task)); // #736: remote kick after lock release
    // Issue #542: no track_task_add here (see register_task).

    Logger::info("Scheduler: task '%s' (ID=%u, prio=%u) started", task.name,
                 task.id, task.priority);

    // Issue #636: fixtures-only path — warn-only by design (void return
    // cannot report denial; silently deferring would break every caller
    // that assumes enqueue). No production caller remains; production
    // publication is add_task_err(), enforced by the admission_path style
    // gate. Retained for test fixtures, with advisory LUB logging.
    // Liu-Leyland LUB admission test
    if (task.period_ticks > 0 && task.period_ticks <= 100) {
        uint64_t total_util = 0;
        uint64_t real_tasks = 0;
        TaskControlBlock *t = all_tasks_.first_ptr();
        for (; t; t = all_tasks_.next_ptr(t)) {
            if (is_idle_task(t) || t->magic != TaskControlBlock::TCB_MAGIC)
                continue;
            if (t->period_ticks > 0) {
                ++real_tasks;
                uint64_t wcet = server_budget_for_admission(*t);
                uint64_t util = (wcet * 1000000) / t->period_ticks;
                total_util += util;
            }
        }
        uint32_t bound = real_tasks <= LIU_LEYLAND_MAX_TASKS
                             ? LIU_LEYLAND_BOUNDS[real_tasks]
                             : LIU_LEYLAND_LIMIT;
        if (total_util > bound) {
            Logger::warn("Scheduler: task %d (prio=%d, period=%d) exceeds "
                         "Liu-Leyland bound (%d > %d) — overrun possible",
                         task.id, task.priority, task.period_ticks, total_util,
                         bound);
            // Issue #234: the bound check fires per admission (thousands of
            // times per test run) — the ring records the first exceed only;
            // every occurrence stays on the serial console above.
            static bool liu_exceed_recorded = false;
            if (!liu_exceed_recorded) {
                liu_exceed_recorded = true;
                log::dmesg_push_sev(log::ErrorSubsystem::TIMING,
                                    log::kDmesgBase_TIMING + 4,
                                    log::LogSeverity::WARN, task.name,
                                    total_util);
            }
        }
    }
}

void Scheduler::remove_task(TaskControlBlock &task) {

    ENSURE(scheduler_lock_depth_own() == 0); // issue #369 T2b: no reentrant take (non-recursive)
    SchedulerLockGuard guard(scheduler_lock_);
    if (task.magic != TaskControlBlock::TCB_MAGIC) [[unlikely]] {
        Logger::error("remove_task: TCB %p magic=0x%lx (expected 0x%lx)",
                      &task, (uint64_t)task.magic,
                      (uint64_t)TaskControlBlock::TCB_MAGIC);
        // Issue #234: TCB corruption is an integrity violation — FATAL.
        log::dmesg_push_sev(log::ErrorSubsystem::TASK,
                            log::kDmesgBase_TASK + 9, log::LogSeverity::FATAL,
                            "TCB magic mismatch",
                            reinterpret_cast<uintptr_t>(&task));
        kernel::diag::dump_tcb_write_log("[REMOVE_TASK] corrupted TCB");
        // Despite the corruption, try to remove from all_tasks_ to prevent
        // cascading corruption.  If all_bucket_ is also corrupted (poisoned
        // to >= NUM_PRIORITIES), fall back to a full priority scan.
        if (task.all_bucket_ < CONFIG_PRIORITY_CEILING + 1) {
            all_tasks_.remove(task);
        } else {
            all_tasks_.remove_unsafe(task);
        }
        return;
    }
    // BUGS.md#019/#020: never leave current_task() aliasing a TCB that is
    // about to be freed.  If the removed task is the current task, redirect
    // current_task() to the idle task (always valid, the scheduler's safe
    // fallback) BEFORE the block is recycled.  Otherwise a later
    // TaskControlBlock::create() can MemPool::alloc() the same block and
    // memset() it to zero, zeroing the live current task's context (ctx.rip=0)
    // and corrupting the scheduler / producing 0xDD-poisoned use-after-free
    // crashes.  The next tick's deferred switch will pick a real successor.
    if (&task == current_task() && own_idle() && own_idle() != &task) {
        set_current_ptr(own_idle());
    }
    all_tasks_.remove(task);
    deadline_list_.remove(task);
    id_table_remove(&task);
    dequeue_ready(task);

    // Issue #730: only an arm that TARGETS this removed task may be
    // cancelled; a blind this-CPU clear would also drop an unrelated
    // in-flight arm (leaving its target RUNNING-unlinked / its preempted
    // current READY-queued).  Target-aware invalidation restores symmetry.
    invalidate_pending_switch_to(task.id);

    // Issue #542: no track_task_* calls in registration or removal.
    // Tasks are counted at TCB birth (factories) and removed once in
    // TaskControlBlock::complete_teardown(); the loader's manual-free
    // bypass (ElfLoader::destroy_completed_tcb) pairs its own remove.
}

bool Scheduler::unregister_task(TaskControlBlock &task) noexcept {
    ENSURE(validate_task_ptr(&task, "unregister_task"));
    if (!scheduler_lock_.try_lock())
        return false;
    SchedulerLockGuard guard(scheduler_lock_, adopt_lock);
    ENSURE(scheduler_lock_.holder() != nullptr); // issue #369 T2a: adopted global held before any leaf take below

    if (&task == current_task() && own_idle() && own_idle() != &task) {
        set_current_ptr(own_idle());
    }
    all_tasks_.remove(task);
    deadline_list_.remove(task);
    id_table_remove(&task);
    dequeue_ready(task);

    // Issue #730: target-aware invalidation only (do not clear an
    // unrelated in-flight arm; see remove_task).
    invalidate_pending_switch_to(task.id);

    return true;
}

// ---------------------------------------------------------------------------
// Current-task / lookup
// ---------------------------------------------------------------------------

TaskControlBlock *Scheduler::current_task() noexcept {
    // INV-1/§11.6: ACQUIRE load - the cache is written by this CPU's ISR
    // paths and read cross-CPU (is_current_on_any_cpu).
    return __atomic_load_n(&current_cpu().current, __ATOMIC_ACQUIRE);
}

uint64_t Scheduler::task_count() noexcept {
    return all_tasks_.size();
}

uint64_t Scheduler::current_index() noexcept {
    uint64_t i = 0;
    for (auto *t = all_tasks_.first_ptr(); t; t = all_tasks_.next_ptr(t)) {
        if (t == current_task())
            return i;
        ++i;
    }
    return 0; // Current not listed: index 0 (idle slot), not an error.
}

TaskControlBlock *Scheduler::task_at(uint64_t index) noexcept {
    // Index 0 is reserved for the idle (reaper) task, the root adoptive parent.
    // It is NOT necessarily the highest-priority bucket head in
    // AllTasksRegistry (idle is clamped to CONFIG_PRIORITY_CEILING and shares
    // that bucket with the deadline-monitor task), so return it explicitly
    // rather than via first_ptr().
    if (index == 0)
        return idle_task_;
    // Indices 1..N-1 map to the remaining (non-idle) tasks, by priority then
    // insertion order, so callers iterating 0..task_count()-1 still visit every
    // task exactly once (task_count() includes idle).
    uint64_t i = 0;
    for (auto *t = all_tasks_.first_ptr(); t; t = all_tasks_.next_ptr(t)) {
        if (t == idle_task_)
            continue;
        if (i++ == index - 1)
            return t;
    }
    return nullptr;
}

}  // namespace kernel

namespace kernel {
using namespace errors;

SchedulerError Scheduler::init_err(const SchedulerConfig &cfg) {
    init(cfg);
    return SCHED_ERR_OK;
}

SchedulerError Scheduler::add_task_err(TaskControlBlock &task) {

    ENSURE(scheduler_lock_depth_own() == 0); // issue #369 T2b: no reentrant take (non-recursive)
    ENSURE(validate_task_ptr(&task, "add_task_err"));
    RemoteReschedOnExit wake{}; // #736: armed only on successful admission
    SchedulerLockGuard guard(scheduler_lock_);
    if (all_tasks_.size() >= MAX_TASKS) [[unlikely]]
        return SCHED_ERR_TABLE_FULL;
    if (id_table_find(task.id) != nullptr) [[unlikely]]
        return SCHED_ERR_DUPLICATE_ID;
    // Issue #20: enforced admission BEFORE any mutation — a denial leaves
    // tables, queues, and the ResourceTracker untouched (fail-closed); the
    // caller retries later (defer) or frees the TCB.  Logging stays outside
    // the helper (allocation-free path); one warn here is cold-path only.
    // Issue #23: partitioned gate — the candidate is checked against its
    // own target CPU's bound (queue_target), not the global sum.
    uint64_t util = 0;
    uint32_t bound = 0;
    uint64_t target = queue_target(task);
    SchedulerError adm =
        admission_check_cpu_locked(task, target, &util, &bound);
    if (adm != SCHED_ERR_OK) {
        Logger::warn("Scheduler: admission denied task %u (err=%u, "
                     "util=%u > bound=%u)",
                     task.id, static_cast<uint64_t>(adm), util, bound);
        // Issue #234: by-design refusal, system healthy — WARN, not ERROR.
        log::dmesg_push_sev(log::ErrorSubsystem::TIMING,
                            log::kDmesgBase_TIMING + 3, log::LogSeverity::WARN,
                            task.name, static_cast<uintptr_t>(adm));
        return adm;
    }
    all_tasks_.append(task);
    if (task.period_ticks > 0 && task.deadline_ticks > 0) {
        deadline_list_.insert(task);
    }
    ENSURE(id_table_insert(task.id, &task) && "id_table full in add_task_err");
    // Issue #19/#20: single routing point via enqueue_ready (the old direct
    // bitmap enqueue was EDF-blind — every deadline task dispatched by
    // priority).  id_table_ membership precedes enqueue (H2 orphan guard).
    // Issue #582: typed detaches (fresh TCB) instead of raw field writes.
    rq_for(queue_target(task)).detach(task);
    edf_detach(task);
    enqueue_ready(task);
    wake.record_target(queue_target(task)); // #736: remote kick after lock release
    // Issue #542: no track_task_add here (see register_task).
    return SCHED_ERR_OK;
}

SchedulerError Scheduler::remove_task_err(TaskControlBlock &task) {

    ENSURE(scheduler_lock_depth_own() == 0); // issue #369 T2b: no reentrant take (non-recursive)
    ENSURE(validate_task_ptr(&task, "remove_task_err"));
    SchedulerLockGuard guard(scheduler_lock_);
    if (id_table_find(task.id) == nullptr) [[unlikely]]
        return SCHED_ERR_NOT_FOUND;
    all_tasks_.remove(task);
    deadline_list_.remove(task);
    id_table_remove(&task);
    dequeue_ready(task);

    // Issue #730: target-aware invalidation only (see remove_task).
    invalidate_pending_switch_to(task.id);

    // Issue #542: no track_task_* calls here (see Scheduler::remove_task).
    return SCHED_ERR_OK;
}

} // namespace kernel
