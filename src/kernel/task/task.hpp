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

/// @file task.hpp
/// @brief Task control block and state definitions for the kernel scheduler.

#include <types.hpp>
#include <constants.hpp>
#include <kernel/sync/spinlock.hpp>
#include <kernel/sync/spinlock_guard.hpp>
#include <kernel/nexios_config.h>
#if defined(CONFIG_ARCH_AARCH64)
#include <kernel/arch/aarch64/hal/fpu.hpp>
#elif defined(CONFIG_ARCH_RISCV64)
#include <kernel/arch/riscv64/hal/fpu.hpp>
#endif
#include <kernel/task/task_errors.hpp>
#include <kernel/cap/fd_table.hpp>
#include <kernel/cap/cwd.hpp>
#include <kernel/sync/notify.hpp>
#include <kernel/sync/eventgroup.hpp>
#include <kernel/time/timer_wheel.hpp>
#include <kernel/memory/kernel_object.hpp>
#include <kernel/memory/mempool.hpp>
#include <kernel/task/sporadic_server.hpp>
#include <signal.hpp>

namespace kernel {

// Forward declaration for init_task_common
struct TaskControlBlock;
/// @brief Initialize common task fields after allocation.
void init_task_common(TaskControlBlock &tcb);

/// @brief Maximum payload size in bytes for an IPC message.
static constexpr size_t IPC_MAX_MSG_SIZE = CONFIG_IPC_MAX_MSG_SIZE;
/// @brief Maximum number of messages in a single queue.
static constexpr size_t IPC_MAX_QUEUE_MSG = CONFIG_IPC_MAX_QUEUE_MSG;
/// @brief Number of priority levels (0 = highest urgency).
static constexpr size_t IPC_PRIORITY_LEVELS = CONFIG_IPC_PRIORITY_LEVELS;
/// @brief Register-payload budget for the in-register IPC fastpath (issue #11).
static constexpr size_t IPC_FAST_PAYLOAD_BYTES =
    CONFIG_IPC_FAST_PAYLOAD_BYTES;
/// The register budget must fit the message payload (design paper #11 §3.8).
static_assert(IPC_FAST_PAYLOAD_BYTES <= IPC_MAX_MSG_SIZE,
              "IPC fastpath register budget must fit the message payload");

/// @brief A single IPC message with sender ID, type, priority, and payload.
struct Message {
    uint64_t sender_id;
    uint64_t type;
    uint64_t priority;
    uint8_t data[IPC_MAX_MSG_SIZE];
    size_t data_size;
    uint64_t buf_handle = 0;
};

/// @brief Priority-ordered circular message queue embedded in each TCB.
struct MessageQueue {
    Message msgs[IPC_MAX_QUEUE_MSG];
    /// @brief M3 one-shot reply tokens, parallel to msgs[] (same ring
    ///        indices; 0 = untokened).  Sidecar instead of a Message
    ///        field: keeps sizeof(Message) (and the 16-slot queue) at the
    ///        pool8 budget.  Mutated only under lock_ via push_locked /
    ///        remove_at (which compact both arrays identically) and
    ///        init() (which clears both).
    uint32_t reply_tok[IPC_MAX_QUEUE_MSG] = {};
    uint64_t prio_bitmap;
    volatile size_t head;
    volatile size_t tail;
    volatile size_t count;

    TaskControlBlock *blocked_senders_head;
    TaskControlBlock *blocked_senders_tail;

    TaskControlBlock *owner;

    MessageQueue()
        : prio_bitmap(0), head(0), tail(0), count(0),
          blocked_senders_head(nullptr), blocked_senders_tail(nullptr),
          owner(nullptr) {
    }

    ~MessageQueue();

    sync::SpinLock lock_;

    void init();
    bool push(const Message &msg);
    /// @brief push() body for a caller already holding lock_ (M3 token
    ///        rule needs rule+push atomicity).  Caller MUST hold lock_.
    ///        @p tok is stored in the parallel reply_tok slot (0 =
    ///        untokened ordinary message).
    bool push_locked(const Message &msg, uint32_t tok = 0);
    bool pop(Message &msg);
    /// @brief Pop the highest-priority message only if it fits @p max_size.
    ///        Fail-closed for the IPC fastpath (issue #11, paper §3.9):
    ///        an oversized best match is NOT removed (returns false).
    ///        Callers disambiguate empty-vs-oversized with is_empty().
    bool pop_clamped(Message &msg, uint32_t max_size);
    /// @brief Pop the highest-priority message from @p sender_id only
    ///        (issue #296): non-matching messages are never touched, so a
    ///        send_sync waiter cannot eat another sender's message as its
    ///        reply. FIFO within a priority among matching (INV-P kept).
    /// @return true with @p out filled; false when no message from
    ///         @p sender_id is queued.
    bool pop_from_sender(Message &out, uint64_t sender_id);
    /// @brief pop_from_sender with the issue #11 clamp: an oversized best
    ///        matching message stays queued (returns false); non-matching
    ///        messages never count as oversized and are never consumed.
    bool pop_from_sender_clamped(Message &out, uint32_t max_size,
                                 uint64_t sender_id);
    /// @brief Non-destructive probe: is any message from @p sender_id
    ///        queued? Used for the send_sync dest-death path (a reply that
    ///        arrived before the peer died must still be consumed).
    bool has_from(uint64_t sender_id);
    /// @brief Stamp every queued message from @p sender_id with @p token
    ///        (M3 one-shot reply).  Closes the send→publish race: a reply
    ///        pushed before the waiter armed its ticket lands unstamped
    ///        and would otherwise never match pop_reply_from (tick-spin
    ///        until peer death).  Stamping is legacy-equivalent: the old
    ///        pop_from_sender consumed the same messages as replies
    ///        (the accepted #296 staleness residual).
    ///        Non-blocking try: returns false without touching anything
    ///        when contended (the next tick recheck retries — the park
    ///        hlt wakes every tick, so a skip self-heals).
    /// @return true when the sweep ran, false when contended.
    bool stamp_from_try(uint64_t sender_id, uint32_t token, uint64_t reply_type = 0);

    /// @brief Try-once queue probe outcome (F1 #545, INV-4b).  A probe is a
    ///        single try_lock: it never pauses, parks, spins, allocates
    ///        or reschedules.  Contended = no side effect (the lock was
    ///        never taken).  PresentOversized = a matching/any message
    ///        exists but exceeds the clamp and was NOT removed.
    ///        Must be called with IF=0 when the result feeds a BLOCKED
    ///        decision (atomic vs tick preemption — a preempted take
    ///        while BLOCKED strands the lock with no INV-C1 warning).
    enum class QueueProbe : uint8_t {
        Consumed,         ///< Message removed into @p out.
        Empty,            ///< No (matching) message queued.
        PresentOversized, ///< Matching/any message present but oversized.
        Contended,        ///< Lock busy; nothing touched.
    };

    /// @brief Pop the highest-priority message only if the lock is free.
    ///        Never waits.  See QueueProbe contract above.
    QueueProbe probe_pop(Message &out);
    /// @brief pop_pop with the issue #11 clamp, non-blocking.
    QueueProbe probe_pop_clamped(Message &out, uint32_t max_size);
    /// @brief pop_from_sender, non-blocking.
    QueueProbe probe_pop_from_sender(Message &out, uint64_t sender_id);
    /// @brief pop_from_sender_clamped, non-blocking.
    QueueProbe probe_pop_from_sender_clamped(Message &out,
                                             uint32_t max_size,
                                             uint64_t sender_id);
    /// @brief probe_pop_from_sender restricted to @p token (M3 one-shot
    ///        reply).  Non-blocking; see QueueProbe contract above.
    QueueProbe probe_pop_reply_from(Message &out, uint64_t sender_id,
                                    uint32_t token, uint64_t reply_type = 0);
    /// @brief probe_pop_from_sender_clamped restricted to @p token.
    QueueProbe probe_pop_reply_from_clamped(Message &out, uint32_t max_size,
                                            uint64_t sender_id,
                                            uint32_t token, uint64_t reply_type = 0);
    /// @brief Pop the best message from @p sender_id carrying @p token
    ///        (M3 one-shot reply).  Non-matching senders and token-less or
    ///        wrong-token messages are never touched.
    bool pop_reply_from(Message &out, uint64_t sender_id, uint32_t token, uint64_t reply_type = 0);
    /// @brief pop_reply_from with the issue #11 clamp.
    bool pop_reply_from_clamped(Message &out, uint32_t max_size,
                                uint64_t sender_id, uint32_t token, uint64_t reply_type = 0);
    /// @brief Non-destructive probe: is a message from @p sender_id with
    ///        @p token queued?
    bool has_reply_from(uint64_t sender_id, uint32_t token, uint64_t reply_type = 0);

    bool is_empty() const {
        return __atomic_load_n(&count, __ATOMIC_RELAXED) == 0;
    }
    bool is_full() const {
        return __atomic_load_n(&count, __ATOMIC_RELAXED) >= IPC_MAX_QUEUE_MSG;
    }
    bool is_full_locked();

    size_t highest_priority() const;

  private:
    /// @brief Index of the highest-priority message (FIFO within a priority).
    ///        Caller MUST hold lock_.  Returns IPC_MAX_QUEUE_MSG when empty.
    ///        Shared by pop() and pop_clamped() so the selection never drifts
    ///        (INV-P, paper §3.9).
    size_t find_best_index() const;
    /// @brief find_best_index restricted to @p sender_id (issue #296).
    ///        Same priority-min/first-index-wins order among matching, so
    ///        selective removal cannot reorder or invert INV-P.
    ///        Caller MUST hold lock_.  Returns IPC_MAX_QUEUE_MSG when none.
    size_t find_best_from_sender(uint64_t sender_id) const;
    /// @brief find_best_from_sender additionally restricted to @p token
    ///        (M3 one-shot reply).  Same order; token-less/wrong-token
    ///        messages never match.  Caller MUST hold lock_.
    size_t find_best_reply_from(uint64_t sender_id, uint32_t token, uint64_t reply_type = 0) const;
    /// @brief Remove the message at @p best_idx (compaction + prio_bitmap
    ///        rebuild).  Caller MUST hold lock_.
    void remove_at(size_t best_idx);
};

namespace sync {
class Mutex;
class Semaphore;
class EventGroup;
class Queue;
} // namespace sync

namespace ipc {
struct PagerFault; // issue #107 (pager_registry.hpp) — pointer only
} // namespace ipc

namespace task {
class SporadicServer;
enum class TaskBirthKind : uint8_t;
void dmesg_task_main();
/// @brief VA of the user-mode yield stub mapped into create_user() tasks
///        whose saved entry is a kernel-half placeholder (issue #226:
///        tests plant faults at a VA the task is guaranteed to execute;
///        issue #533: a caller-supplied real user entry is executed as-is
///        and the stub is never installed for it; issue #660: on all
///        three arches the installer rewrites the dispatched frame slot
///        when the stacked entry is kernel-half, so kUserYieldStubVa is
///        only ever installed for placeholders).
constexpr uint64_t kUserYieldStubVa = 0x40000000ULL;
} // namespace task

namespace cap {
class CNode;
} // namespace cap

/// @brief States a task can be in during its lifecycle.
enum class TaskState : uint8_t {
    READY,
    RUNNING,
    BLOCKED,
    WAITING,
    TERMINATED,
    REAPED,
};

/// @brief Admin-park previous-state latch (F4, issue #557, INV-ADM-1..16).
///        Records what the target was doing when admin_suspend_err parked
///        it, so admin_resume_err restores exactly that disposition.  Value
///        pins are stable (persisted in the latch only, never on a wire).
///        Orthogonal to TaskState: NO new TaskState enumerator exists — the
///        parked task stays BLOCKED (or RUNNING-becoming-BLOCKED via the
///        deferred stop) while this latch remembers where to return it.
enum class AdminPrevState : uint8_t {
    READY = 0, ///< was READY+queued: resume re-enqueues
    RUNNING = 1, ///< was RUNNING: deferred stop parked it mid-dispatch
    BLOCKED = 2, ///< was BLOCKED: resume returns it to its channel
};

/// @brief CPU register save area for context switching.
#if defined(CONFIG_ARCH_X86_64)
struct TaskContext {
    uint64_t rax, rbx, rcx, rdx;
    uint64_t rsi, rdi, rbp;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t vector, error_code;
    uint64_t rip, cs, rflags, rsp, ss;
};
#elif defined(CONFIG_ARCH_AARCH64)
struct TaskContext {
    uint64_t x[31];      // X0-X30
    uint64_t sp_el0;     // SP_EL0 (user stack pointer)
    uint64_t elr_el1;    // ELR_EL1 (return address)
    uint64_t spsr_el1;   // SPSR_EL1 (processor state)
    uint64_t vector;     // exception vector number
    uint64_t error_code; // exception error code
};
#elif defined(CONFIG_ARCH_RISCV64)
struct TaskContext {
    uint64_t ra, sp, gp, tp;
    uint64_t s0, s1, s2, s3, s4, s5, s6, s7, s8, s9, s10, s11;
    uint64_t sepc;       // exception return address
    uint64_t sstatus;    // supervisor status register
    uint64_t stvec;      // trap vector base
    uint64_t vector;     // exception vector number
    uint64_t error_code; // exception error code
};
#endif

/// @brief Snapshot of a task's execution-time accounting (issue #21).
///        SYS_TIMES out-param: copied to the caller's buffer, never a
///        kernel pointer handed to user space.
struct TaskTimes {
    uint64_t exec_ns_total;  ///< lifetime executed ns (saturating)
    uint64_t exec_period_ns; ///< current-period executed ns (saturating)
    uint64_t executed_ticks; ///< tick-granular executed count (#154)
    uint64_t wcet_ticks;     ///< configured WCET bound (0 = implicit 100%)
};

/// @brief Dispatch-policy selector (issue #19, global EDF with exemptions).
///        AUTO (default): finite-deadline non-exempt tasks dispatch EDF,
///        everything else FIXED.  FIXED/EDF force the class explicitly.
enum class SchedPolicy { AUTO = 0, FIXED = 1, EDF = 2 };

/// @brief Task control block — represents a single thread of execution.
/// @note Includes scheduling parameters, register context, and stack info.
struct TaskControlBlock {
    static constexpr size_t STACK_SIZE = CONFIG_STACK_SIZE;
    static constexpr uint64_t KERNEL_CS = 0x08;
    static constexpr uint64_t KERNEL_SS = 0x10;
    static constexpr uint64_t USER_CS = 0x1B;
    static constexpr uint64_t USER_SS = 0x23;
    static constexpr uint64_t FLAGS_IF = 0x200;
    static constexpr uint64_t TCB_MAGIC = 0x5443424D41474943ULL;

    /// @brief Sentinel for aperiodic tasks (idle, deadline-monitor, IRQ
    /// threads): no real period/deadline.  Stored in `period_ticks`.
    static constexpr uint64_t NO_PERIOD = 0xFFFFFFFFULL;

    /// @brief True if `addr` lies in the kernel address half (issue #323:
    ///        arch-independent pointer compare).  The kernel base is the
    ///        arch-dependent CONFIG_HHDM_OFFSET.  Mirrors the kernel-half test
    ///        in core/global_state.cpp.  (Other subsystems still carry raw
    ///        arch-literal HHDM comparisons — e.g. memory/address.hpp; their
    ///        migration is tracked under #323.)
    static inline bool is_kernel_address(uint64_t addr) noexcept {
        return addr >= CONFIG_HHDM_OFFSET;
    }

    /// @brief True if `p` lies in the kernel address half (see
    ///        is_kernel_address()).
    static inline bool is_kernel_pointer(const void *p) noexcept {
        return is_kernel_address(reinterpret_cast<uint64_t>(p));
    }

    /// @brief True if `t` is a live, valid TCB.
    ///        The address-range check MUST come first: a corrupted list
    ///        pointer (e.g. a freed/overwritten node whose runq_/pri_ links
    ///        hold a low poison value such as 0xDD or 0x55) would otherwise
    ///        fault with a General-Protection Fault the moment we read
    ///        t->magic.  MemPool::free() poisons freed blocks with 0xDD under
    ///        CONFIG_DEBUG, so a freed/reused TCB fails this check and can be
    ///        skipped safely instead of being dereferenced into a #GP.
    static inline bool is_valid(const TaskControlBlock *t) noexcept {
        if (!is_kernel_pointer(t))
            return false;
        return t->magic == TCB_MAGIC;
    }
    /// @brief Human-readable name for logging / debugging.
    char name[CONFIG_TASK_NAME_LEN];

#ifdef CONFIG_DEBUG
    /// @brief One entry in the per-TCB context-switch trace ring buffer.
    struct DebugSwitchRecord {
        uint64_t entry_addr; ///< return address at switch_to_task() call site
        uint64_t exit_rip;   ///< saved RIP from context (where task was last
                             ///< interrupted)
        TaskContext regs;    ///< saved register set from context
        uint64_t thread_id;  ///< this task's ID
        uint64_t consumed_ticks; ///< executed_ticks at switch-out
    };
    static constexpr size_t DEBUG_SWITCH_RING_SIZE = 4;
    DebugSwitchRecord debug_switch_ring[DEBUG_SWITCH_RING_SIZE];
    uint64_t debug_switch_idx;
#endif

    TaskControlBlock()
        :
#ifdef CONFIG_DEBUG
          debug_switch_idx(0),
#endif
          id(0), parent_id(0), state(TaskState::READY), priority(0),
           base_priority(0), period_ticks(0), deadline_ticks(0),
           deadline_missed(false), deadline_miss_count(0), executed_ticks(0),
           remaining_ticks(0), exec_ns_total(0), exec_period_ns(0),
           exec_window_start_tick(0), exec_stamp_ns(0),
           sched_policy(SchedPolicy::AUTO),
           edf_exempt(false), edf_next_(nullptr), edf_prev_(nullptr),
           in_edf_queue_(false), wcet_ticks(0), wcet_overrun_fired(false),
          wcet_observed_ns(0),
          ss_state_on_deadline_miss(0), ss_budget_on_deadline_miss(0),
          exit_code(0), death_cause(0), context({}), kernel_stack(nullptr), kernel_stack_top(0),
           stack_phys_(0), kstack_slot_va_(0), kstack_slot_size_(0),
           page_table_(0), pcid_(0), stack_pdpt_phys_(0), user_stack_(0),
           user_stack_size_(0), user_stack_va_(0), thread_group_(0),
           user_data(nullptr), is_user_(false),
          canary_before{0, 0, 0, 0}, canary_after{0, 0, 0, 0},
          canary_installed(0), fpu_used(false), fpu_state_gen(0), fpu_state{}, program_break(0),
           program_break_start(0), kstack_low_water_(0), text_size_(0),
           data_size_(0), bss_size_(0), ro_crc32_(0),
           ro_verify_state_(RoVerifyState::UNVERIFIED), ro_verify_off_(0),
           ro_verify_acc_(0), ro_seg_count_(0), fd_table(), cwd(),
          needed_lib_count(0),
          runq_next_(nullptr), runq_prev_(nullptr), dl_next_(nullptr),
          dl_prev_(nullptr), pri_next_(nullptr), pri_prev_(nullptr),
            in_ready_queue_(false), ready_deferred_(false),
           rq_priority_(0), all_bucket_(0),
            zombie_next_(nullptr), waiting_child_pid(0),
            waiting_child_status(nullptr), join_waiter_(nullptr),
            join_target_id_(0), join_detached_(false), join_status_(0),
            join_ready_(false), join_reaped_(false),
            wait_collect_pending_(false),
            pending_signals(0), alarm_ticks(0),
           alarm_armed(false), wdog_armed(false), wdog_period_ticks(0),
           wdog_last_kick_tick(0), wdog_expiry_tick(0), wdog_gen(0),
           recv_timeout_armed(false),
          recv_timed_out(false),
          recv_timeout_handle{0, 0, time::TimerWheel::kInvalidGeneration},
           recv_timeout_gen(0), irq_wait_armed(false),
           irq_wait_timed_out(false),
           irq_wait_handle{0, 0, time::TimerWheel::kInvalidGeneration},
           irq_wait_gen(0), sleep_armed(false), sleep_expired(false),
          sleep_handle{0, 0, time::TimerWheel::kInvalidGeneration},
          sleep_gen(0), sleep_expiry_ns(0), sporadic_server(nullptr), cspace_(nullptr),
           iopb_slot_(IOPB_SLOT_NONE),
           tls_base_(0),
           buf_list_head(0), task_obj_head_(nullptr), task_obj_tail_(nullptr),
          blocked_next(nullptr), blocked_prev(nullptr),
          blocked_on_queue(nullptr), reply_wait(false),
          reply_wait_dest_id(0), reply_wait_dest_gen(0),
          blocked_in_recv(false), isr_depth_save(0),
          irq_depth_save(0), irq_owner_save(0),
          reply_ticket(0),
          last_caller_id(0), last_caller_gen(0),
          ipc_direct_attempts(0),
           waiting_on_mutex(nullptr), waiting_on_semaphore(nullptr),
           waiting_on_eventgroup(nullptr), waiting_on_queue(nullptr),
           blocked_on_pager_fault(nullptr), debugger_id(0),
           debug_stop_requested(false), debug_parked(false),
           has_utrap_frame(false),
           admin_parked(false), admin_wake_pending(false),
           admin_stop_requested(false),
           admin_prev_state(
               static_cast<uint8_t>(AdminPrevState::BLOCKED)),
           debug_stop_kind(0), debug_stop_va(0),
           debug_rearm_va(0),
           admin_suspend_tick(0), admin_deadline_ticks(0),
           admin_wdog_expiry_tick(0),
           held_ceiling_depth_(0), system_ceiling_(0), first_child(nullptr),
            next_sibling(nullptr), prev_sibling(nullptr), num_children(0),
            generation(0), park_test_member(false) {
     }

    uint64_t magic;
    uint64_t id;
    uint64_t parent_id;
    TaskState state;
    uint64_t priority;
    uint64_t base_priority;
    /// @brief Placement sentinel: running_on_cpu value for a task that was
    ///        never dispatched (issue #172 — cpuinfo/top CPU column).
    static constexpr uint64_t CPU_PLACEMENT_NONE =
        static_cast<uint64_t>(-1);
    /// @brief CPU the task was last dispatched on (issue #172).  Single
    ///        writer (the dispatching CPU in switch_to_task, release-store);
    ///        concurrent shell readers use acquire loads.  Never
    ///        CPU_PLACEMENT_NONE after the first dispatch.
    uint64_t running_on_cpu = CPU_PLACEMENT_NONE;
    /// @brief CPU affinity bitmask (issue #25 C1): bit N = may run on CPU N.
    ///        Default 0x1 (CPU0 — all pre-C1 behavior unchanged).
    uint64_t cpu_affinity = 1;
    uint64_t period_ticks;
    uint64_t deadline_ticks;
    bool deadline_missed;
    uint64_t deadline_miss_count;
    /// @brief Idle-monitor foundation fields (issues #43/#282, P1a).
    ///        Integer per-mille only (no float in kernel); all zero after
    ///        every memset site (create/create_user/clone/elf finalize).
    ///        Utilization aggregation lands in P4 (#283); stall
    ///        escalation in P6-thin (#285); this cycle only publishes.
    uint32_t util_per_mille = 0;
    uint32_t block_per_mille = 0;
    uint32_t preempt_per_mille = 0;
    /// @brief Count of met deadlines (misses: deadline_miss_count).
    uint32_t deadline_meets = 0;
    uint64_t executed_ticks;
    uint64_t remaining_ticks;
    /// @brief Lifetime executed time in ns, saturating at UINT64_MAX
    ///        (issue #21 — feeds admission, WCET validation, SYS_TIMES).
    uint64_t exec_ns_total;
    /// @brief Current-period executed time in ns, saturating; reset at
    ///        each period reload (issue #21).
    uint64_t exec_period_ns;
    /// @brief Tick-domain start of the current PD_USE window (issue #331).
    ///        Stamped on every RUNNING/READY reload and advanced for
    ///        non-runnable periodic tasks so a blocked task's window
    ///        still advances (zero in-window exec then reads 0%).
    ///        Observability only — dispatch never reads it.
    uint64_t exec_window_start_tick;
    /// @brief ns_monotonic() sample at the last charge point; the next
    ///        charge bills (now - stamp) (issue #21).
    uint64_t exec_stamp_ns;
    /// @brief Dispatch class override (issue #19).  AUTO = decided by the
    ///        eligibility rule (finite deadline + not exempt -> EDF).
    SchedPolicy sched_policy;
    /// @brief Exempt from EDF dispatch even with a finite deadline
    ///        (issue #19 — daemons, harness/PID 1).
    bool edf_exempt;
    /// @brief Intrusive links for the per-CPU EDF-ready list (issue #19).
    ///        A task is in at most one dispatch queue (bitmap or EDF).
    TaskControlBlock *edf_next_;
    TaskControlBlock *edf_prev_;
    /// @brief True while linked in the EDF-ready list (issue #19).
    bool in_edf_queue_;
    uint64_t
        wcet_ticks; ///< explicit WCET for utilisation calc; 0 = implicit 100%
    bool wcet_overrun_fired; ///< latch to fire WCET handler once per period
    /// @brief Lifetime observed-maximum current-period execution, in
    ///        nanoseconds (issues #43/#283, P4). Bumped in the tick path
    ///        only (max, never reset, never written by idle). Exceed
    ///        -vs-design only logs (spec §2.5: never re-buckets, never
    ///        fails admission).
    uint64_t wcet_observed_ns = 0;
    uint8_t ss_state_on_deadline_miss; ///< captured SporadicServer::state() at
                                       ///< deadline miss
    uint64_t ss_budget_on_deadline_miss; ///< captured remaining_budget() at
                                         ///< deadline miss
    uint64_t exit_code;

    /// @brief Why this task died (M1 record identity, INV-MK-6).
    ///        Plain uint64_t holding a DeathCause (freestanding POD TCB:
    ///        no enum type here).  0 = None.  Written once by the first
    ///        publish_task_death caller (first writer wins); read by the
    ///        DeathNotify latch.  Zero-initialised with the TCB (memset
    ///        sites + init list cover all creation paths).
    uint64_t death_cause;

    TaskContext context;
    uint8_t *kernel_stack;
    uint64_t kernel_stack_top;
    uint64_t stack_phys_;

    /// @brief Virtual address of the kernel-stack window slot (0 = HHDM).
    ///        Includes guard page at slot_va.
    uint64_t kstack_slot_va_;
    /// @brief Total slot size (stack + guard page).  0 if HHDM.
    uint64_t kstack_slot_size_;

    /// @brief Authoritative charged kernel-stack page count (INV-BUD-9).
    ///        Derived from live geometry (kernel_stack_top - kernel_stack),
    ///        which equals the birth reserve size; falls back to
    ///        ceil(STACK_SIZE / PAGE_SIZE) when the geometry is absent.
    ///        This is the INV-BUD-9 single source for the teardown credit
    ///        AND the PMM free count: it must equal the birth reserve, and
    ///        the birth reserve is ceil(birth stack_size / PAGE_SIZE).
    [[nodiscard]] size_t kstack_pages() const noexcept {
        if (kernel_stack != nullptr &&
            kernel_stack_top >
                reinterpret_cast<uint64_t>(kernel_stack)) {
            return (kernel_stack_top - reinterpret_cast<uint64_t>(kernel_stack) +
                    arch::PAGE_SIZE - 1) /
                   arch::PAGE_SIZE;
        }
        return (STACK_SIZE + arch::PAGE_SIZE - 1) / arch::PAGE_SIZE;
    }

  private:
    /// @brief Root physical address of the task's private PML4 (issue #377).
    ///        Privatized: the factory installs exactly once (MP-1.2), exec
    ///        swaps, teardown clears.  Raw writes orphaned the factory PML4
    ///        (+1 PMM, issue #371) — all writes go through install /
    ///        swap / clear below, all reads through get_page_table().
    uint64_t page_table_;

    /// @brief Shared page-level worker for release_address_space() and
    ///        release_replaced_root() (issue #564, F11 Stage C):
    ///        kind-branched page reclamation only — never touches pcid_
    ///        or the page_table_ slot (the caller's window).
    void release_root_pages(uint64_t root) noexcept;

  public:
    /// @brief Read the task's PML4 root (0 = none installed yet).
    [[nodiscard]] uint64_t get_page_table() const noexcept {
        return page_table_;
    }
    /// @brief Install the factory PML4 on a fresh TCB (issue #377).
    ///        ENSUREs the slot is empty: a second install without an
    ///        intervening free orphans a live table (the #371 shape).
    void install_page_table(uint64_t pml4) noexcept;
    /// @brief Exec-style live swap (issue #377): replaces a live table.
    ///        The caller frees the old table (exec frees after the swap so
    ///        the running task never observes a dead root).
    void swap_page_table(uint64_t new_pml4) noexcept;
    /// @brief Teardown clear (issue #377): the caller freed the table.
    void clear_page_table() noexcept;
    /// @brief Storage class of this TCB's own block (issue #564, F11
    ///        Stage C): POOL = MemPool-owned (create/clone/threads —
    ///        freed with MemPool::free), CARVED = carved-region-owned
    ///        (carve-composed fork child — the region belongs to a pinned
    ///        CarvedObjectCap and is released via the CarveBinding drain,
    ///        never MemPool::free).  Zeroed at every memset birth site.
    enum class TcbStorage : uint8_t {
        POOL = 0,
        CARVED = 1,
    };
    /// @brief Ownership class of this task's address space (issue #564,
    ///        F11 Stage C): CLONE = PMM-owned root (clone/ELF — teardown
    ///        is free_user_pages + PMM::free_page), CARVED = cap-owned
    ///        root (carve-composed fork — teardown is links-only
    ///        invalidate + foreign-map drain + binding-deactivate, the
    ///        pages die with the caps at drain_task).  Exec re-kinds to
    ///        CLONE after installing its fresh PMM root.
    enum class VspaceKind : uint8_t {
        CLONE = 0,
        CARVED = 1,
    };
    /// @brief Adopt a TCB over a carved region (issue #564, F11 Stage C):
    ///        memset-then-fields (magic, id, fresh generation from
    ///        next_task_generation, CARVED storage/kind, hierarchy,
    ///        periods zeroed with the #312 user-child comment, FPU left
    ///        zero for the composer copy, register frame left unset for
    ///        the composer's push).  The caller pins the region cap; the
    ///        TCB block address IS the region (no separate identity
    ///        stored — plan drift C3-D1).
    /// @return The adopted TCB (infallible after the region is carved).
    static TaskControlBlock *create_carved(TaskControlBlock &parent,
                                           uint64_t region_phys) noexcept;
    /// @brief Zero TCB data members for SchedContext reset (INV-SC-16):
    ///        rebuild the saved entry frame from the task birth metadata,
    ///        cancel wheel/reply/timers, clear wait fields and assert the
    ///        forbidden wait pointers are null.  Returns false when no
    ///        valid birth metadata exists (NO_RESET_CONTEXT).
    /// @return true on a rebuilt entry frame.
    bool reset_to_entry() noexcept;
    /// @brief Reset-safe wait-state clear used by reset_to_entry (no
    ///        locking; the task is BLOCKED and off-CPU).
    void clear_wait_state_for_reset() noexcept;
    /// @brief Build the exact per-kind/per-arch reset frame (INV-SC-16).
    /// @param kind Birth task kind.
    /// @param entry Entry address (or trampoline rewrite rule).
    /// @param entry_arg First argument/thread context.
    /// @param thread_tid Thread tid (THREAD kind).
    /// @param initial_user_rsp Initial user stack pointer.
    void build_birth_frame(task::TaskBirthKind kind, uint64_t entry,
                           uint64_t entry_arg, uint64_t thread_tid,
                           uint64_t initial_user_rsp) noexcept;
    /// @brief Park a task at a reset-receive point under the scheduler
    ///        lock (INV-SC-20); dequeue_ready is idempotent.
    /// @param abort_code SchedContextError numeric latch (0 keeps).
    void park_reset_receive_locked(uint8_t abort_code) noexcept;

    /// @brief Install a carved VSpace root + context ID on an unpublished
    ///        TCB (issue #564, F11 Stage C activation): sets page_table_
    ///        + pcid_ + VspaceKind::CARVED.  No register write (INV-CARVE-6
    ///        — the scheduler publishes the root at first dispatch), no
    ///        flush (the root was never live).
    void install_carved_root(uint64_t root_phys, uint16_t pcid) noexcept;
    /// @brief The ONE address-space releaser (issue #564, F11 Stage C):
    ///        CLONE takes today's free_user_pages + context_id_free +
    ///        PMM::free_page + clear sequence (statement-identical);
    ///        CARVED takes invalidate-links-only + foreign-map drain +
    ///        binding-deactivate + context_id_free + clear (the caps own
    ///        the pages — nothing here frees).  No-op on a null root.
    void release_address_space() noexcept;
    /// @brief Reclaim a REPLACED root on the exec path (issue #564,
    ///        F11 Stage C): the current root is already the new table,
    ///        so only the old root's pages are reclaimed — the context
    ///        ID survives exec and the slot is untouched.  CLONE frees
    ///        (same calls, same order as today's exec tail); CARVED
    ///        drops links, drains foreign frames and clears the
    ///        activation flag (caps die at teardown drain, never here).
    ///        No-op on a null root, the kernel root, or the live root.
    void release_replaced_root(uint64_t old_root) noexcept;
    /// @brief Context identifier for TLB tagging (issue #156 x86_64 PCID,
    ///        generalized issue #352: aarch64/riscv64 ASID).  0 = untagged
    ///        (kernel tasks + unsupported CPUs); user tasks hold an
    ///        allocated ID.  Owned by the TCB (not the PML4): survives exec
    ///        PML4 swaps, dies with the task so IDs are never reused
    ///        while live.
    uint16_t pcid_;
    /// @brief Generic context-ID accessor (issue #352).  The stored
    ///        `pcid_` field carries the PCID on x86_64 and the ASID on
    ///        aarch64/riscv64; 0 means untagged on every arch.
    uint16_t context_id() const noexcept {
        return pcid_;
    }
    /// @brief Physical address of the private PDPT page allocated in
    /// clone() for the user stack region. Zero when not applicable.
    /// Used by cleanup() to free the private PDPT and its child PD/PT
    /// pages that would otherwise leak.
    uint64_t stack_pdpt_phys_;
    uint64_t user_stack_;
    uint64_t user_stack_size_;
    /// @brief VA of this task's own thread-window stack mapping (issue
    ///        #52).  Private tasks use mem::STACK_VADDR + PAGE_SIZE
    ///        (never recorded — stays 0); threads record their window
    ///        slot so teardown unmaps exactly its own pages from the
    ///        shared root.  Zeroed at every memset birth site
    ///        (create/create_user/clone/spawn_thread).
    uint64_t user_stack_va_;
    /// @brief Thread address-space group (issue #52).  0 = private
    ///        address space (fork/ELF semantics — cleanup frees the root).
    ///        Nonzero = slot index + 1 into the thread group table
    ///        (task.cpp): the task shares that group's root PML4 and
    ///        frees only its own stack pages at teardown; the last
    ///        member frees the root.  Group metadata lives independent
    ///        of any single TCB, so owner death never frees a live root.
    ///        Zeroed at every memset birth site.
    uint64_t thread_group_;
    void *user_data;
    /// @brief True for user-mode tasks (own user half in page_table_).
    ///        v0.4.0 MP-1: every task — kernel AND user — now owns a private
    ///        PML4 whose kernel half is copied from the kernel PML4, so
    ///        `page_table_ != 0` is no longer a valid user-task
    ///        discriminator.  This flag is the authoritative one.
    bool is_user_;

    // ------------------------------------------------------------------
    // Software sentinel canaries (v0.4.0 MP-3)
    // ------------------------------------------------------------------
    /// @brief Base magic for segment-boundary canaries.
    static constexpr uint64_t CANARY_MAGIC = 0x4E45584943414E59ULL;

    /// @brief User-visible segment kinds guarded by a before/after sentinel.
    enum CanarySegment : uint8_t {
        SEG_TEXT = 0,
        SEG_DATA = 1,
        SEG_HEAP = 2,
        SEG_STACK = 3,
        CANARY_SEGMENTS = 4,
    };

    /// @brief VA of the canary slot before each segment (0 = not installed).
    ///        The expected value is derived: CANARY_MAGIC ^ (segment + 1).
    uint64_t canary_before[CANARY_SEGMENTS];
    /// @brief VA of the canary slot after each segment (0 = not installed).
    uint64_t canary_after[CANARY_SEGMENTS];
    /// @brief Bitmask: bit i set when segment i's canaries are installed;
    ///        bit CANARY_SEGMENTS set when the kernel-stack canary is armed.
    uint8_t canary_installed;

    /// @brief FPU save area (issue #353): x86 FXSAVE/FXRSTOR 512 bytes;
    ///        aarch64 NEON (Q0-Q31 + FPCR/FPSR) or riscv64 F/D (f0-f31 +
    ///        fcsr) via arch::FPU_STATE_AREA_SIZE.  64-byte aligned (issue
    ///        #93; avoids split-line stores; matches docs/specs/fpu-context.md
    ///        §3.3).  Zeroed on task creation; populated lazily (x86 #NM)
    ///        or eagerly (non-x86 switch).  INV-FPU1: this is the ONLY FPU
    ///        save location — never allocated at IRQ time.
    bool fpu_used;
    /// @brief Debug/invariant generation counter, bumped on every fxsave of
    ///        this task's state (issue #93).  0 = never saved.  Unconditional
    ///        (not CONFIG_DEBUG-gated) to preserve debug/release symmetry.
    uint32_t fpu_state_gen;
    /// @brief Storage class of this TCB's block (issue #564, F11 Stage C;
    ///        see TcbStorage).  Placed in the FPU preamble: the pair below
    ///        absorbs the alignas(64) padding ahead of fpu_state, so the
    ///        debug TCB stays within the 8192 pool class (F21 — the class
    ///        is exactly full on x86_64 debug).  The carved region identity
    ///        and page count are NOT stored here: the region address is the
    ///        TCB block itself and the size is the compile-time constant
    ///        kObjectBytesTcb/PAGE_SIZE — the binding slot's TCB pin is the
    ///        single source of truth (plan drift C3-D1: two informational
    ///        fields folded to keep F21 green).
    TcbStorage tcb_storage_ = TcbStorage::POOL;
    /// @brief Ownership class of this task's address space (see
    ///        VspaceKind).
    VspaceKind vspace_kind_ = VspaceKind::CLONE;
    /// @brief Sync-srv wait token (F12, issue #565): per-syscall stamp
    ///        distinguishing consecutive EVENT_WAIT arms of one task, so a
    ///        stale tagged-notify wake can never satisfy a newer wait.
    ///        32-bit like the M3 reply_ticket (single-outstanding per
    ///        waiter — wrap-aliasing a live token is impossible). Written
    ///        only by the owner's own syscall context; 0 = disarmed.
    ///        Placed in the FPU preamble: lands in the alignas(64)
    ///        padding ahead of fpu_state (like tcb_storage_ above), so
    ///        the debug TCB stays within the 8192 pool class (F21).
    ///        Transient wait state: never added to TaskFields (MemPool
    ///        rewind covers it, same treatment as reply_ticket).
    uint32_t sync_srv_wait_token = 0;
#if defined(CONFIG_ARCH_X86_64)
    alignas(64) uint8_t fpu_state[512];
#else
    alignas(64) uint8_t fpu_state[arch::FPU_STATE_AREA_SIZE];
#endif

    uint64_t program_break;
    uint64_t program_break_start;

    /// @brief Lowest kernel-stack RSP observed for this task (stack low-water
    ///        mark, grows downward from kernel_stack_top).  Sampled in the
    ///        context-switch path.  0 until the task has been switched out at
    ///        least once.  Used by the `tasks` command to report stack
    ///        high-water (bytes consumed) / low-water (bytes remaining).
    uint64_t kstack_low_water_;
    /// @brief Published stack low-water snapshot in bytes (issues
    ///        #43/#282, P2). The switch path samples kstack_low_water_;
    ///        the idle slice publishes the saturated byte count here.
    uint32_t stack_low_water_bytes = 0;
    /// @brief Last progress tick (issues #43/#282, P1a). Bumped on
    ///        state change; the stall scanner (P6-thin, #285) compares
    ///        against CONFIG_IDLE_MONITOR_STALL_THRESHOLD_TICKS.
    uint64_t last_progress_tick = 0;
    /// @brief Stall suspected flag (issues #43/#282). Set by the
    ///        scanner only — never kills, reaps, or escalates by
    ///        itself (M6: escalation is P6-thin scope).
    bool stuck_suspected = false;
    /// @brief Stall episode reported (issues #43/#285, P6). Set when
    ///        the escalate seam reports/routes this flag episode;
    ///        cleared by progress (idle_note_progress). One report per
    ///        episode, never log spam.
    bool stall_reported = false;

    /// @brief Loaded user-image segment sizes (bytes), captured at ELF load
    ///        from the program-header table (PT_LOAD, memsz):
    ///          text_size_  — executable (PF_X) segments
    ///          data_size_  — writable (PF_W) segments
    ///          bss_size_   — zero-filled tail (memsz - filesz), summed
    ///        0 for kernel-only tasks (never elf::load'd).
    uint64_t text_size_;
    uint64_t data_size_;
    uint64_t bss_size_;

    /// @brief Read-only image authenticity state (issue #46): the loader
    ///        captures a CRC32 baseline over the mapped read-only PT_LOAD
    ///        ranges ([vaddr, vaddr+filesz), post-relocation) and the idle
    ///        task re-verifies it incrementally, killing the task on
    ///        mismatch.  Single-writer invariant: the loader owns the
    ///        baseline + ranges + progress until completed_tcb_
    ///        publication; the idle slice owns the progress triple after
    ///        (the lock_ → take_completed → add_task mutex chain orders
    ///        the handoff).  Zero for kernel tasks and direct elf::load
    ///        images (never verified, never killed).
    enum class RoVerifyState : uint8_t {
        UNVERIFIED = 0, ///< Baseline stored, idle re-verify pending.
        VERIFYING = 1,  ///< Idle slice partway through the ranges.
        VERIFIED = 2,   ///< Recomputed CRC matches the baseline.
        FAILED = 3,     ///< Mismatch latched; kill issued or pending.
    };
    /// @brief One covered read-only range (vaddr + filesz, never BSS tail).
    struct RoRange {
        uint64_t vaddr;
        uint64_t len;
    };
    static constexpr size_t kMaxRoRanges = 8;
    uint32_t ro_crc32_;
    RoVerifyState ro_verify_state_;
    uint64_t ro_verify_off_;
    uint32_t ro_verify_acc_;
    uint64_t ro_seg_count_;
    RoRange ro_ranges_[kMaxRoRanges];

    /// @brief Maximum pages this task may allocate from PMM.  0 = unlimited.
    ///        Write-once before publish (create paths); plain reads safe
    ///        after (issue #375: the limit never mutates on a live task).
    uint64_t memory_budget_pages_;
    /// @brief Current pages charged to this task (issue #375: §11.6
    ///        all-or-nothing — every access via __atomic builtins; only
    ///        pre-publish zeroing in create paths uses plain stores).
    uint64_t memory_used_pages_;
    /// @brief Idle-monitor P5a counters (issues #43/#284). Successful PMM
    ///        alloc calls attributed to this task (bumped beside every
    ///        memory_used_pages_ charge) and explicit credits (bumped in
    ///        credit_task_memory only — PMM::free_page is globally
    ///        unattributed by design, see spec §2.3). Ops, not pages:
    ///        page balance already lives in memory_used_pages_.
    ///        Issue #375: same atomic discipline as memory_used_pages_.
    uint64_t mem_alloc_ops_ = 0;
    uint64_t mem_free_ops_ = 0;
    /// @brief Leak-heuristic snapshot state (issues #43/#284). Previous
    ///        pass outstanding ops + used pages, and the current
    ///        consecutive-suspicious-pass streak. Owned by idle_scan_mem.
    uint64_t mem_prev_outstanding_ = 0;
    uint64_t mem_prev_used_ = 0;
    uint32_t mem_leak_streak_ = 0;
    /// @brief Per-row TCB object budget (F10, #563): maximum KernelObjects
    ///        this task may own on its intrusive object list. 0 = row
    ///        default (CONFIG_MAX_PER_TASK_OBJECTS): every TCB memset site
    ///        zeroes the block and the smallest live object count is 1 (the
    ///        CSpace itself), so 0 stays unambiguous. Set once by
    ///        sdf_compose() via set_object_budget(); the stored value is
    ///        always read through effective_object_budget() (clamped), so a
    ///        poisoned/restored field can never unbound the detach walk.
    uint16_t object_budget_{0};
    /// @brief Live count of owned objects (attach/detach accounting,
    ///        floor 0). Reuses the 32-bit budget group's padding.
    uint16_t object_count_{0};

    cap::FdTable fd_table;
    cap::CwdState cwd;
    /// @brief Shared libs acquired for this task's mappings (issue #95):
    ///        sonames owned in SharedLibCache.  Released — with shared RO
    ///        pages unmapped first — in TCB::cleanup before page-table
    ///        teardown (else the blind free_user_pages double-frees
    ///        shared phys).  Zeroed by the TCB memset sites; count also
    ///        in the ctor init-list for stack-constructed TCBs.
    static constexpr size_t kMaxTaskLibs = 8;
    static constexpr size_t kMaxLibSoname = 128;
    uint64_t needed_lib_count;
    char needed_libs[kMaxTaskLibs][kMaxLibSoname];
    /// @brief Guards the cwd state read-modify-write in sys_chdir (VULN-C5/C6).
    sync::SpinLock cwd_lock_;

    /// @brief Intrusive linked-list pointers for O(1) ready queue.
    TaskControlBlock *runq_next_;
    TaskControlBlock *runq_prev_;

    /// @brief Intrusive linked-list pointers for DeadlineList
    /// (sorted by deadline_ticks ascending).
    TaskControlBlock *dl_next_;
    TaskControlBlock *dl_prev_;

    /// @brief Intrusive linked-list pointers for AllTasksRegistry
    /// (per-priority doubly-linked list of all tasks).
    TaskControlBlock *pri_next_;
    TaskControlBlock *pri_prev_;
    /// @brief True if this task is currently in the ready queue.
    /// Used to prevent double-enqueue.
    bool in_ready_queue_;
    /// @brief Wake-while-current deferral (issue #250): a wake targeting
    ///        the executing task marks READY + sets this instead of
    ///        linking (current-never-queued). Consumed (cleared +
    ///        enqueued) at the next deschedule point; cleared on every
    ///        dequeue. Never set on a non-current task.
    bool ready_deferred_;
    /// @brief Priority at which this task was enqueued in the ready queue.
    uint64_t rq_priority_;
    /// @brief Priority bucket in AllTasksRegistry (set at append, never
    /// changes).
    uint64_t all_bucket_;

    /// @brief Singly-linked list pointer for the zombie list.
    /// Non-null only while the TCB is in the zombie list (between
    /// release_zombie and idle cleanup_step).
    TaskControlBlock *zombie_next_ = nullptr;

    uint64_t waiting_child_pid;
    uint64_t *waiting_child_status;
    // Issue #590 INV-WAIT-5 latch lives with the bool cluster below
    // (after join_reaped_): a bool here would pad to 8 bytes between
    // the two pointers and break the F21 pool-size static_assert.

    /// @brief Join rendezvous state (issue #53, phase ii).  A thread may
    ///        have at most one joiner: join_waiter_ points at the joiner
    ///        TCB while a JOIN is outstanding (null otherwise).  Installed
    ///        by an atomic compare-exchange in sys_thread_join so exactly
    ///        one concurrent joiner wins (double-join fails closed); read
    ///        by the termination handoff.  Never dereferenced without
    ///        validating the joiner's join_target_id_ first (joiner death
    ///        clears this slot in cleanup() before any free, so a set slot
    ///        always names a live-or-zombie-but-unfreed TCB).
    TaskControlBlock *join_waiter_ = nullptr;
    /// @brief Join target of this task (issue #53).  Set when this task
    ///        blocks in THREAD_JOIN; the target is always re-resolved via
    ///        Scheduler::find_task (never dereferenced from a stored
    ///        pointer), so id-reuse after reap+recycle cannot alias a new
    ///        task: the rescan additionally requires the slot back-pointer
    ///        (target->join_waiter_ == this).  Zero when not joining.
    uint64_t join_target_id_ = 0;
    /// @brief Detached flag (issue #53): set by THREAD_JOIN with the
    ///        detach selector.  A detached thread auto-reaps on death
    ///        (orphaned for the reaper); JOIN on a detached thread fails
    ///        closed; detach fails closed when a joiner is registered.
    bool join_detached_ = false;
    /// @brief Handoff payload (issue #53): written by the termination
    ///        handoff when a joiner is registered, read by the joiner's
    ///        rescan.  Lets a woken joiner return the status even if the
    ///        target zombie was reaped (e.g. by a racing parent waitpid)
    ///        before the rescan runs.
    uint64_t join_status_ = 0;
    /// @brief Handoff latch (issue #53): set by the termination handoff
    ///        alongside join_status_; cleared when the joiner consumes it.
    bool join_ready_ = false;
    /// @brief Collect claim (issue #53): set under IrqGuard + the thread
    ///        group lock by the single party that reaps a TERMINATED
    ///        thread (JOIN-collect or detached-consume).  Serializes
    ///        concurrent collectors on SMP; the loser takes the fail-closed
    ///        path (or the handoff status if it was the woken joiner).
    bool join_reaped_ = false;
    /// @brief Wait-collect ownership latch (issue #590, INV-WAIT-5).
    ///        Placed in the bool cluster (zero size growth — shares the
    ///        tail padding before signal_handlers).  Set ONLY by the
    ///        terminator at the wake match point (single writer, in its
    ///        own critical section — never by the waiter, so no
    ///        store-buffering pair is introduced).  While set, no zombie
    ///        path (flush/drain/cleanup_step[_try]) and no deferred-kill
    ///        destroy may free this corpse while the owner (parent_id)
    ///        lives and is not TERMINATED.  Exactly two frees: (i) the
    ///        owner's waitpid collect, (ii) the owner-death escape once
    ///        the parent leaves the tables.
    bool wait_collect_pending_ = false;

    /// @brief Signal handler table — one handler per signal number (max 32).
    ///        nullptr means default action (terminate on fatal signals).
    sighandler_t signal_handlers[MAX_SIGNAL_HANDLERS];

    /// @brief Pending signal bitmask (bit n set = signal n is pending).
    uint64_t pending_signals;

    /// @brief Alarm expiration tick (absolute tick count when alarm fires).
    uint64_t alarm_ticks;

    /// @brief True if alarm is armed.
    bool alarm_armed;

    /// @brief Per-task software watchdog armed flag (issue #41).
    /// False after every memset site (create/create_user/clone/elf) and
    /// on teardown — the on_tick scan skips disarmed tasks outright.
    bool wdog_armed = false;

    /// @brief True once cleanup() ran ExitStats..Finalize to completion
    ///        (issue #373). Distinguishes "REAPED-with-resources-pending"
    ///        (pinned at first destroy: REAPED but teardown skipped) from
    ///        "REAPED-after-full-teardown" (second destroy must be a safe
    ///        no-op, never a re-teardown). False after every memset site;
    ///        debug/release parity: plain bool, never CONFIG_DEBUG-gated.
    bool teardown_completed_ = false;

    /// @brief Teardown ownership claim (issue #409). Set once, under
    ///        interrupts-off, by the single party that will run this
    ///        occupancy's teardown to completion; every other party that
    ///        reaches a freeing path must skip the ENTIRE teardown
    ///        including the free. The winner is obliged to complete the
    ///        full tail (never abandoned, never doubled). False after
    ///        every memset site / init_task_common (per-occupancy state).
    bool teardown_claimed_ = false;

    /// @brief Watchdog period in ticks (from SYS_WATCHDOG_CREATE arg0).
    uint64_t wdog_period_ticks = 0;

    /// @brief Tick of the last arm/kick (absolute tick count).
    uint64_t wdog_last_kick_tick = 0;

    /// @brief Absolute tick at which the watchdog fires (one-shot: the
    /// scan disarms before dispatching the expiry action, re-CREATE to
    /// re-arm). Zero when never armed.
    uint64_t wdog_expiry_tick = 0;

    /// @brief TCB generation snapshot at arm time (ABA guard on TCB slot
    /// reuse: 0 = never armed; the scan skips generation mismatches).
    uint32_t wdog_gen = 0;

    /// @brief Bounded-receive timeout armed on the wheel (issue #18).
    bool recv_timeout_armed;

    /// @brief Set by the wheel callback when the receive budget expires.
    bool recv_timed_out;

    /// @brief Wheel receipt for the armed timeout (gen 0 = invalid).
    time::TimerWheel::Handle recv_timeout_handle;

    /// @brief TCB generation snapshot at arm time (ABA guard on reuse).
    uint32_t recv_timeout_gen;

    /// @brief Bounded IRQ wait armed on the wheel (issue #47 step-b2).
    /// Zero-compatible (false): memset sites need no sentinel.
    bool irq_wait_armed;

    /// @brief Set by the wheel callback when the IRQ wait budget expires.
    bool irq_wait_timed_out;

    /// @brief Wheel receipt for the armed IRQ wait (gen 0 = invalid).
    time::TimerWheel::Handle irq_wait_handle;

    /// @brief TCB generation snapshot at IRQ-wait arm time (ABA guard).
    uint32_t irq_wait_gen;

    /// @brief Bounded nanosleep armed on the wheel (issue #76).
    bool sleep_armed;

    /// @brief Set by the wheel callback when the sleep budget expires.
    bool sleep_expired;

    /// @brief Wheel receipt for the armed sleep (gen 0 = invalid).
    time::TimerWheel::Handle sleep_handle;

    /// @brief TCB generation snapshot at sleep-arm time (ABA guard).
    uint32_t sleep_gen;

    /// @brief Absolute monotonic-ns expiry of the armed sleep (for rem).
    /// Not snapshot-captured: derived from the arm, no arm survives rewind.
    uint64_t sleep_expiry_ns;

    /// @brief Embedded message queue (no separate heap allocation).
    MessageQueue msg_queue;

    /// @brief Per-task notification object (embedded).  Issue #155: PID 1's
    ///        instance doubles as the reaper sleep object — PID 1 is the
    ///        sole waiter on its own notify (no other subsystem may wait
    ///        on it); wakers are zombie-birth (terminate), daemon IPC
    ///        (generic BLOCKED wake on send), and the selftest kick.
    sync::Notify notify;

    /// @brief Per-task event-group object (embedded).
    sync::EventGroup event_group;

    /// @brief Optional per-task SporadicServer for aperiodic
    /// daemon budget management (vfsd, iocd).  nullptr for normal tasks.
    /// Allocated from MemPool in init_sporadic_server() and attached to
    /// the intrusive object list (task_obj_head_/task_obj_tail_).  This
    /// pointer is an O(1) read cache kept in sync with the list by
    /// attach_object()/detach_object(); ownership lives in the list.
    task::SporadicServer *sporadic_server;

    /// @brief This task's root CNode (its CSpace), lazily created on first
    ///        capability use (cap::ensure_cspace).  nullptr for tasks that
    ///        never touch capabilities.  Allocated from MemPool, pool-backed,
    ///        and attached to the intrusive object list (task_obj_head_/
    ///        task_obj_tail_); this pointer is an O(1) read cache kept in
    ///        sync with the list by attach_object()/detach_object() — the
    ///        same ownership model as sporadic_server.
    cap::CNode *cspace_;

    /// @brief I/O permission bitmap pool slot (x86_64, issue #3).  The task
    /// must hold a slot to receive port-I/O grants via sys_ioport_grant.
    /// Freed by cleanup() -> arch::iopb_release().  IOPB_SLOT_NONE = none.
    static constexpr uint8_t IOPB_SLOT_NONE = 0xFF;
    uint8_t iopb_slot_;

    /// @brief Thread-local-storage base, user VA (issue #74). 0 = unset
    /// (kernel loads nothing). Set via TLS_SET(85); published in
    /// switch_to_task alongside CR3 and applied in the ISR epilogue
    /// (x86_64 FS_BASE, aarch64 TPIDR_EL0, riscv64 tp) before user return.
    /// Explicitly zeroed at all TCB memset sites (create/create_user/clone
    /// + elf finalize); clone inherits the parent value.
    uint64_t tls_base_;

    /// @brief Head of doubly-linked list of buffer handles owned by
    /// this task. -1 means the list is empty. Used by the BufferPool
    /// for zero-copy IPC.
    int32_t buf_list_head;

    /// @brief Head of the intrusive doubly-linked list of heap-allocated,
    /// pool-backed KernelObject objects owned by this task (e.g. its
    /// SporadicServer).  The list is the single source of truth for
    /// per-task object lifecycle: teardown walks this list and releases
    /// every node; snapshot restore detaches every node without releasing.
    /// Only mutated outside IRQ context (before add_task, or inside
    /// cleanup() under scheduler_lock_ / IrqGuard).
    KernelObject *task_obj_head_;
    KernelObject *task_obj_tail_;

    /// @brief Linked-list pointers for the blocked-sender chain
    /// (singly linked via next).
    TaskControlBlock *blocked_next;
    TaskControlBlock *blocked_prev;

    /// @brief Pointer to the message queue this task is blocked on
    /// (as a sender).  Non-null only while the task is in another
    /// task's blocked_senders list.  Used by cleanup() to detach
    /// before the TCB is freed, preventing dangling pointers in the
    /// queue's list.
    MessageQueue *blocked_on_queue;

    /// @brief True while a task is blocked inside IPC::send_sync waiting for a
    /// reply on its own message queue.  Lets IPC::send wake a reply-waiter
    /// when its reply is delivered (otherwise send_sync senders are never
    /// unblocked and hang forever).
    bool reply_wait;

    /// @brief Reply-wait destination tag (M1/F7, issues #559/#560).
    ///        Transient wait state: the id + generation of the task the
    ///        owner is blocked on in IPC::send_sync(_bounded), or 0 when
    ///        no reply wait is outstanding.  Written BEFORE reply_wait
    ///        (RELEASE store) and read ACQUIRED by IPC::wake_reply_waiters_of,
    ///        so a fault-kill drain (ISR context) can never observe
    ///        reply_wait == true with a stale tag (§11.6, §12.2: a
    ///        recycled TCB id can never alias the tag).  Cleared on every
    ///        waiter loop exit; never added to TaskFields (same treatment
    ///        as reply_wait).
    uint64_t reply_wait_dest_id;
    uint32_t reply_wait_dest_gen;

    /// @brief True while a task is BLOCKED in a receive wait (sys_receive /
    /// sys_recv_fast) for a message on its own queue.  Lets IPC::send wake
    /// a recv-waiter on message arrival.  Set immediately before the BLOCKED
    /// transition, cleared on every loop exit (ok / timeout / oversized).
    /// Issue #208: without this channel marker, the arrival wake cannot
    /// distinguish recv-waiters from tasks blocked in non-IPC channels
    /// (waitpid, pager, IRQ) and resumes them with stale wait state.
    bool blocked_in_recv;

    /// @brief #678: per-task ISR-frame save slot (uint16_t ON PURPOSE - it
    ///        occupies the alignment padding after `blocked_in_recv`, so the
    ///        TCB does not grow; the class is exactly full).  The
    ///        deferred-switch epilogue stores the outgoing task's live
    ///        `isr_nesting_depth` here and publishes the incoming task's
    ///        value into the live counter, so ISR-frame accounting travels
    ///        with the stack that owns the frames.  0 = no parked frames;
    ///        bounded by kIsrDepthParkedMax at BOTH ends of the travel, so
    ///        a stale/poisoned slot can never publish an implausible depth.
    ///        Zero at every memset birth site (create/create_user/clone/
    ///        spawn_thread/create_carved/elf finalize/rerun).  Unlike
    ///        irq_depth_save it IS captured in TaskFields, because it must
    ///        rewind together with `context`.  Do NOT relocate into the
    ///        last_caller_gen / ipc_direct_attempts / ipc_wake_obs_tick16
    ///        cluster - that 8-byte group is exactly full.
    uint16_t isr_depth_save;

    /// @brief M2 follow-up (#545 Phase-1b): per-task IrqGuard depth/owner
    ///        save slots.  The deferred-switch epilogue saves the outgoing
    ///        task's live depth/owner here and restores the incoming task's,
    ///        so the count travels with the task instead of leaking across
    ///        abandoned stacks.  Transient switch state: never added to
    ///        TaskFields (same treatment as reply_wait — the MemPool rewind
    ///        covers it).  Zero means no suspended scope.
    uint64_t irq_depth_save;
    uint64_t irq_owner_save;

    /// @brief #678: upper bound accepted from the live counter or a saved
    ///        slot; anything larger is clamped and counted.
    static constexpr uint64_t kIsrDepthParkedMax = 8;

    /// @brief M3 one-shot reply token state (F3/Q2, INV-MK-3/INV-MK-11).
    ///        reply_ticket: 0 = none, else token|kReplyTicketLive (single
    ///        u32 atomic word; consumed by one __atomic_exchange_n(&ticket,
    ///        0)).  Tokens are 31-bit, single-outstanding per waiter, so
    ///        they never alias a live token.  last_caller_*: recorded by
    ///        note_delivered_request for the server's REPLY_RECV.
    ///        ipc_direct_attempts: bounded direct-switch retries per wait.
    ///        Packed tail to respect the pool8 static_assert.
    uint32_t reply_ticket = 0;
    uint64_t last_caller_id = 0;
    uint32_t last_caller_gen = 0;
    uint8_t ipc_direct_attempts = 0;
    /// @brief IPC wake-sweep confirmation stamp (#642).  Packed
    ///        `[elapsed:8 | tick8]`: low 8 bits = `current_tick & 0xFF` at
    ///        the last sweep observation of this task parked with a
    ///        non-empty inbox; high 8 bits = consecutive busy-deferred
    ///        observations since the arm (0 at arm, saturating at N-1).
    ///        `obs_tick + 1 == now` on the next tick is the persistence leg; the busy leg decides confirm vs
    ///        bounded defer.  0 = never observed.  Sweep-side only, single
    ///        writer = the tick under the adopted scheduler_lock_ (elapsed
    ///        saturates at N-1; the backstop fires on the Nth consecutive
    ///        observation).
    ///        Transient scheduler state: captured in TaskFields so it
    ///        rewinds with the snapshot.
    ///        Packed tail to respect the pool8 static_assert.
    uint16_t ipc_wake_obs_tick16 = 0;

    /// @brief Pointer to the mutex this task is blocked on (as a waiter).
    /// Used for transitive priority inheritance propagation.
    /// Non-null only while the task is in a Mutex's waiter array.
    /// Set in Mutex::lock(), cleared in Mutex::wake_one().
    sync::Mutex *waiting_on_mutex;

    /// @brief Pointer to the semaphore this task is blocked on (as a waiter).
    /// Non-null only while the task is in a Semaphore's waiter array.
    /// Set in Semaphore::add_waiter(), cleared in Semaphore::wake_one() and
    /// Semaphore::remove_waiter().  Used by cleanup() to detach a reaped task
    /// from a semaphore's waiter list before the TCB is freed, preventing a
    /// dangling waiter entry from being re-queued by a later post().
    sync::Semaphore *waiting_on_semaphore;

    /// @brief Pointer to the event group this task is blocked on (as a waiter).
    /// Non-null only while the task is in an EventGroup's waiter array.
    /// Set in EventGroup::add_waiter(), cleared in EventGroup::wake_matching(),
    /// ~EventGroup() and EventGroup::remove_waiter().  Used by cleanup() to
    /// detach a reaped task before the TCB is freed, preventing a dangling
    /// waiter entry from being re-queued by a later set_bits().
    sync::EventGroup *waiting_on_eventgroup;

    /// @brief Pointer to the message queue this task is blocked on (as a
    /// sender or receiver).  Non-null only while the task is in a Queue's
    /// send- or recv-waiter array.  Set in Queue::add_send_waiter() /
    /// add_recv_waiter(), cleared in the wake/remove paths.  Used by cleanup()
    /// to detach a reaped task before the TCB is freed.
    sync::Queue *waiting_on_queue;

    /// @brief Non-null while this task is BLOCKED on a delegated pager fault
    ///        (issue #107, paper §4.8).  Set by the block path, cleared by the
    ///        single wake path (never read stale).  The record pointer is
    ///        valid for the block duration (the registry slot owns it).
    kernel::ipc::PagerFault *blocked_on_pager_fault;

    /// @brief Debugger task id attached to this task (issue #225, spec
    ///        docs/specs/debugd.md §3–§4).  Zero when unattached; at most
    ///        one debugger per target (second attach fails EBUSY).
    ///        Written at attach/detach (debugger's syscall context),
    ///        read by data calls and the tick park hook.
    uint64_t debugger_id;

    /// @brief Deferred-stop request (issue #225).  Set by data calls on a
    ///        RUNNING/READY target (returns EAGAIN); consumed by the tick
    ///        park hook.  ISR-vs-task race: accessed with __atomic ops.
    bool debug_stop_requested;

    /// @brief True while parked by the tick hook for the debugger
    ///        (issue #225).  Distinguishes debugger-parks (detach resumes)
    ///        from other BLOCKED channels (detach leaves them blocked).
    ///        Written under scheduler_lock_, read by detach/data calls.
    bool debug_parked;

    /// @brief True once this task has entered the kernel through a
    ///        user-mode trap (issue #225).  Gates debugger register reads:
    ///        the U-trap frame slot (kstack_top - frame size) is only
    ///        meaningful after the first trap.  Set in Syscall::handle,
    ///        never cleared (monotonic: the slot always holds the last
    ///        U-trap once set).  Never-dispatched tasks read EAGAIN.
    bool has_utrap_frame;

    /// @brief F4 admin-stop latch, smalls (issue #557, INV-ADM-6/8).
    ///        These four bytes ride the existing pad after the debug
    ///        bools (3 bools + 4 bytes + 1 pad = 8: net-zero growth —
    ///        the TCB sits exactly at the MemPool class limit, so every
    ///        byte here is borrowed, not added).  Transient, zero at
    ///        every memset/ctor site; __atomic discipline (same class
    ///        as the debug park fields above).
    /// @brief True while parked by Scheduler::admin_suspend_err.
    bool admin_parked;
    /// @brief A wake arrived while parked (latch, never a drop): resume
    ///        consumes it exactly once (-> READY).  Set by
    ///        admin_absorb_wake, cleared by resume.
    bool admin_wake_pending;
    /// @brief Deferred stop requested for a RUNNING target: the tick
    ///        consumes it at a user-mode boundary (same shape as
    ///        debug_stop_requested).
    bool admin_stop_requested;
    /// @brief AdminPrevState numerics of the pre-park disposition.
    uint8_t admin_prev_state;

    /// @brief Stop kind latched when the fault router parks this task
    ///        (issue #226, StopKind numerics; 0 = cleanly parked, not
    ///        fault-stopped).  Decides the detach disposition (fault-stopped
    ///        targets terminate, cleanly-stopped resume).  ISR-vs-task race:
    ///        accessed with __atomic ops.
    uint64_t debug_stop_kind;

    /// @brief Stop VA latched with debug_stop_kind (issue #226): fault
    ///        address or breakpoint VA (x86: RIP-1 adjusted by the caller).
    ///        Drives continue step-over + re-arm.  __atomic discipline.
    uint64_t debug_stop_va;

    /// @brief Step-over re-arm VA (issue #226): continue on a breakpoint
    ///        restores orig bytes and arms one step; STEP completion
    ///        re-inserts the breakpoint here.  0 when no re-arm is pending.
    ///        __atomic discipline.
    uint64_t debug_rearm_va;

    /// @brief F4 admin-stop latch, saved ticks (issue #557,
    ///        INV-ADM-11/16).  The three words resume shifts by the
    ///        suspension (saturating).  Transient, zero at every memset/
    ///        ctor site; __atomic discipline.
    /// @brief Tick at which the park took effect (suspend or deferred
    ///        stop); resume shifts deadline + watchdog by (now - this).
    uint64_t admin_suspend_tick;
    /// @brief Latched deadline_ticks at park time; resume re-inserts the
    ///        deadline node shifted by the suspension (INV-ADM-16).
    uint64_t admin_deadline_ticks;
    /// @brief Latched wdog_expiry_tick at park time (INV-ADM-11: the
    ///        expiry is PRESERVED, never zeroed — unlike disarm_target).
    ///        0 means the target was unarmed (no phantom re-arm).
    uint64_t admin_wdog_expiry_tick;

    /// @brief Number of mutexes currently held by this task (for PCP ceiling
    /// tracking).
    size_t held_ceiling_depth_;
    /// @brief Stack of priority_ceiling values of all held mutexes.
    uint64_t held_ceilings_[CONFIG_MAX_HELD_CEILINGS];
    /// @brief Current system ceiling — max priority_ceiling of all held
    /// mutexes. 0 when no mutex is held. Used by PCP to block lock attempts.
    uint64_t system_ceiling_;

    /// @brief Process hierarchy: first child, next sibling, previous sibling.
    TaskControlBlock *first_child;
    TaskControlBlock *next_sibling;
    TaskControlBlock *prev_sibling;

    /// @brief Number of live child processes.
    uint64_t num_children;

    /// @brief Monotonically-increasing generation counter, incremented at
    ///        every task creation.  Stored in waiter arrays alongside the
    ///        task pointer to detect stale references (use-after-reuse).
    uint32_t generation;

    /// @brief #578 park-test membership (DEBUG test seam only; always false
    ///        in production).  Set for the harness task by ParkSeamScope and
    ///        for tasks created while the seam is armed; gates the timed-park
    ///        waiver together with the per-CPU seam flag.  Plain bool with a
    ///        memset-zero default; cleared by scope teardown and by snapshot
    ///        restore (baseline rewind).
    bool park_test_member;

    /// @brief Checks if the task has a handler registered for a signal.
    bool has_signal_handler(uint64_t sig) const {
        return sig < MAX_SIGNAL_HANDLERS && signal_handlers[sig] != nullptr;
    }

    /// @brief Registers a signal handler for the given signal.
    void set_signal_handler(uint64_t sig, sighandler_t handler) {
        if (sig < MAX_SIGNAL_HANDLERS)
            signal_handlers[sig] = handler;
    }

    /// @brief Returns the registered handler for the signal, or nullptr.
    sighandler_t get_signal_handler(uint64_t sig) const {
        return (sig < MAX_SIGNAL_HANDLERS) ? signal_handlers[sig] : nullptr;
    }

    /// @brief Creates a new kernel task with the given entry and
    /// scheduling parameters.
    static TaskControlBlock *create(void (*entry)(), uint64_t priority,
                                    uint64_t period_ticks);
    /// @brief Creates a new kernel task with error code.
    /// @param entry Entry function for the task.
    /// @param priority Task priority.
    /// @param period_ticks Task period in ticks.
    /// @param[out] out_tcb Pointer to the created TCB on success.
    /// @return TaskError code.
    static errors::TaskError create_err(void (*entry)(), uint64_t priority,
                                        uint64_t period_ticks,
                                        TaskControlBlock *&out_tcb);

    /// @brief Creates a new user task running in ring 3 with its own
    /// page table.
    static TaskControlBlock *create_user(void (*entry)(), uint64_t priority,
                                         uint64_t period_ticks,
                                         size_t user_stack_size = 32_KiB);
    /// @brief Creates a new user task with error code.
    /// @param entry Entry function for the task.
    /// @param priority Task priority.
    /// @param period_ticks Task period in ticks.
    /// @param user_stack_size Size of the user stack (default 32 KiB).
    /// @param[out] out_tcb Pointer to the created TCB on success.
    /// @return TaskError code.
    static errors::TaskError create_user_err(void (*entry)(), uint64_t priority,
                                             uint64_t period_ticks,
                                             size_t user_stack_size,
                                             TaskControlBlock *&out_tcb);

    /// @brief Clones the current task — creates a child with copied
    /// context.
    /// @param regs Register save area from the interrupt (to copy
    /// RIP/RSP/regs).
    /// @return Pointer to the new child TaskControlBlock, or nullptr
    /// on failure. A user-marked parent must own a live, page-aligned
    /// PMM USER block of user_stack_size_ bytes (issue #400); synthetic
    /// parents fail closed with nullptr and zero side effects.
    static TaskControlBlock *clone(uint64_t *regs);
    /// @brief Clones the current task with error code.
    /// @param regs Register save area from the interrupt.
    /// @param[out] out_tcb Pointer to the created TCB on success.
    /// @return TaskError code.
    static errors::TaskError clone_err(uint64_t *regs,
                                        TaskControlBlock *&out_tcb);

    /// @brief Spawns a thread sharing the owner's address space (issue
    ///        #52) — TCB-per-thread scheduler integration.  The child
    ///        shares the owner's root PML4 (no deep copy, no kernel-half
    ///        re-merge), owns a private stack carved from the thread
    ///        window, starts at @p entry with a zeroed register frame,
    ///        inherits priority/affinity, and is admission-exempt
    ///        (period 0, mirroring user-child clone).
    /// @param owner   Live user task whose address space is shared.  Must
    ///                own a private root (thread_group_ == 0) or already
    ///                belong to a group.
    /// @param entry   User-mode entry PC (must be mapped + executable in
    ///                the shared root).
    /// @param stack_bytes Private stack size in bytes (page-rounded,
    ///                bounded by CONFIG_THREAD_MAX_STACK_SIZE).
    /// @return The new thread TCB (READY, not yet admitted), or nullptr
    ///         on any validation/allocation failure (zero side effects).
    static TaskControlBlock *spawn_thread(TaskControlBlock &owner,
                                          uint64_t entry,
                                          uint64_t stack_bytes,
                                          uint64_t entry_arg);
    /// @brief True when this task shares its address space with others.
    bool is_thread() const noexcept { return thread_group_ != 0; }

    /// @brief Join-rendezvous handoff (issue #53, phase ii): if a joiner
    ///        is registered on @p t (a terminating thread), deliver
    ///        t.exit_code to the joiner and wake it.  Called from every
    ///        termination path (sys_exit inline, Scheduler::terminate)
    ///        after TERMINATED + exit_code are set.  Fail-closed: a stale
    ///        slot (joiner died without cleanup — defensive; cleanup
    ///        clears it first) is dropped, never dereferenced.  Mirrors
    ///        wake_waiting_parent's delivery discipline; the joiner's
    ///        rescan collects and reaps.
    static void thread_join_note_termination(TaskControlBlock &t) noexcept;

    /// @brief Clear a dying joiner's registration (issue #53): if this
    ///        task is blocked in THREAD_JOIN, drop its slot on the target
    ///        so the target's termination handoff never touches freed
    ///        memory.  Called from TCB::cleanup() before any free.
    ///        Resolves the target by id (never a stored pointer).
    void thread_join_unregister() noexcept;

    /// @brief Try to claim a TERMINATED thread for collection (issue
    ///        #53): exactly one collector wins (JOIN-collect, DETACH
    ///        consume, waitpid thread-reap, reaper thread-reap); losers
    ///        back off (the woken joiner uses its handoff latch, everyone
    ///        else fails closed).  Call only on a validated TERMINATED
    ///        thread; the winner must reap (remove_child + cleanup +
    ///        remove_task + free).
    /// @return True when this caller won the claim.
    static inline bool thread_join_try_claim(TaskControlBlock &t) noexcept {
        bool expected = false;
        return __atomic_compare_exchange_n(&t.join_reaped_, &expected, true,
                                           false, __ATOMIC_ACQ_REL,
                                           __ATOMIC_RELAXED);
    }

    /// @brief Provision a TCB's kernel stack through the kslot window
    ///        (#434 P2): slot attempt via the shared pool, backend map
    ///        per page, slot fields/stack VAs set; on exhaustion-0 the
    ///        HHDM fallback with zeroed slot fields (same funnel as
    ///        create_user — ELF birth sites use this, no arch ifdefs).
    ///        Restricted to ELF birth use (C3); the task.cpp birth
    ///        sites keep their open-coded form. Not a test seam.
    /// @param tcb Target TCB (stack_phys_ already allocated by caller).
    /// @param kstack_phys Contiguous physical pages for the stack.
    /// @param stack_size Kernel stack size in bytes (STACK_SIZE).
    static void provision_kstack(TaskControlBlock *tcb,
                                 uint64_t kstack_phys,
                                 size_t stack_size) noexcept;

    /// @brief Destroys a TCB and returns its MemPool block (H-5: single
    ///        pool-aware teardown path replacing raw `delete` on RT error
    ///        paths — CODING_STYLE §4 forbids new/delete on RT paths).
    ///        State-aware three-way branch (issue #373): a live TCB runs
    ///        cleanup() + remove_task(); a REAPED-with-resources-pending
    ///        TCB (pinned at first destroy, unpinned since) completes the
    ///        deferred teardown without re-running table removal; a
    ///        REAPED-after-full-teardown TCB is only freed (safe no-op).
    ///        No-op on nullptr. Mirrors operator delete() semantics exactly.
    ///        Issue #409: claims teardown ownership at entry
    ///        (try_claim_teardown); a rival-owned or already-torn-down TCB
    ///        is a no-op — the owner completes the full tail exactly once.
    static void destroy(TaskControlBlock *tcb) noexcept;

    /// @brief Tries to claim this occupancy's teardown (issue #409).
    ///        One atomic check-and-set under interrupts-off: succeeds once
    ///        per occupancy. False on nullptr, poisoned/freed blocks, and
    ///        when another party already claimed the teardown. A completed-
    ///        but-unclaimed tail still claims successfully (the claim gates
    ///        the free, not the tail); completed_/REAPED/unregistered decline
    ///        a NEW teardown only via the ISR-side predicate.
    static bool try_claim_teardown(TaskControlBlock *tcb) noexcept;

    /// @brief Releases a claim taken without completing the tail (issue
    ///        #409): used only by destroy()'s pinned early-return (pinned
    ///        blocks are never freed, so no race exists while pinned; the
    ///        #373 second destroy re-claims fresh once unpinned).
    static void release_teardown_claim(TaskControlBlock *tcb) noexcept;

    /// @brief Save the current register context into this TCB.
    /// @param rsp Reference to current stack pointer (updated on save).
    void save_context(uint64_t &rsp) noexcept;
    /// @brief Restore the saved register context into CPU registers.
    /// @param rsp Reference to restore the stack pointer into.
    void restore_context(uint64_t &rsp) noexcept;

    /// @brief Frees all resources owned by this task (FDs, pages, page tables).
    ///        Called by WAITPID after reaping a TERMINATED child.
    void cleanup() noexcept;

    /// @brief Completes a teardown deferred by the pinned early-return
    ///        (issue #373): runs ExitStats..Finalize exactly as cleanup()
    ///        would after the pinned check, without re-running table
    ///        removal (the first destroy already removed this task) and
    ///        without touching scheduler membership beyond the idempotent
    ///        unregister. Only destroy() calls this, only on
    ///        REAPED-with-resources-pending TCBs.
    void complete_teardown() noexcept;

    /// @brief Unregisters this TCB from the scheduler (tasks_[] / id_table_ /
    ///        ready queue) and returns its memory to the MemPool.
    ///        Mandatory before the block is reused: a TCB freed via `delete`
    ///        without unregistration leaves a dangling tasks_[] entry that
    ///        aliases the next allocation (use-after-free dispatch).
    void operator delete(void *ptr) noexcept;

    /// @brief Allocates and initialises a SporadicServer for this task
    ///        (e.g. a Ring 3 daemon like vfsd / iocd).
    /// @param budget_c           Execution budget per period (ticks).
    /// @param period_t           Replenishment period (ticks).
    /// @param bg_prio            Priority level when budget exhausted.
    /// @param budget_granularity Ticks per budget unit (default:
    /// CONFIG_SPORADIC_SERVER_BUDGET_GRANULARITY).
    /// @param mode               Replenishment discipline (issue #22;
    /// default SPORADIC keeps existing callers unchanged).
    void init_sporadic_server(
        uint64_t budget_c, uint64_t period_t, uint64_t bg_prio,
        uint64_t budget_granularity = CONFIG_SPORADIC_SERVER_BUDGET_GRANULARITY,
        task::ServerMode mode = task::ServerMode::SPORADIC) noexcept;

    /// @brief Effective object budget (F10, #563): the row-set budget
    ///        clamped to [CONFIG_MAX_PER_TASK_OBJECTS,
    ///        CONFIG_MAX_PER_TASK_OBJECTS_INFRA]; 0 reads the row default.
    ///        The detach walk and the attach refusal share this bound, so a
    ///        task owning N objects always has a walk of >= N.
    uint32_t effective_object_budget() const noexcept;
    /// @brief Sets the row object budget (sdf_compose success path only).
    ///        Clamped to the effective window; 0 keeps the row default.
    void set_object_budget(uint32_t budget) noexcept;

    /// @brief Attaches @p obj to this task's intrusive object list.
    ///        The task takes ownership of exactly one reference
    ///        (refcount == 1 at attach).  O(1), head insert.
    /// @return true on attach; false (no mutation) when the task already
    ///         owns effective_object_budget() objects — fail closed.
    [[nodiscard]] bool attach_object(KernelObject *obj) noexcept;

    /// @brief Unlinks @p obj from this task's object list WITHOUT releasing
    ///        it.  O(1).  Used when ownership transfers or when snapshot
    ///        restore must drop links without freeing (the pool restore has
    ///        already rewound the block).
    void detach_object(KernelObject *obj) noexcept;

    /// @brief Unlinks every node from this task's object list WITHOUT
    ///        releasing any of them.  Bounded by effective_object_budget()
    ///        pop-head iterations (runaway-link protection).  Used by
    ///        snapshot restore where blocks are reclaimed by the pool rewind,
    ///        never by release().
    /// @param keep_cspace When true, the task's CSpace pointer is preserved
    ///        (issue #275): daemon CSpaces hold persistent system grants
    ///        (ramdisk frames, watchdog supervision) created pre-snapshot,
    ///        so rewinding never frees them and nulling would orphan live
    ///        grants.  Test-created tasks must keep the default false.
    void detach_all_objects(bool keep_cspace = false) noexcept;

    /// @brief Releases every node on this task's object list (teardown).
    ///        Runs the kind-specific hook (e.g. Scheduler::dec_sporadic_count)
    ///        then drops the ownership reference, freeing pool-backed blocks.
    ///        Called exactly once from cleanup().
    void release_all_objects() noexcept;

    /// @brief Returns this task's SporadicServer (or nullptr).  O(1) read
    ///        cache kept in sync with the intrusive object list; safe to
    ///        call from ISR context (never mutates).
    task::SporadicServer *get_sporadic_server() const noexcept {
        return sporadic_server;
    }

    /// @brief Returns this task's root CNode (CSpace), or nullptr if it has
    ///        never touched capabilities.  O(1) read cache kept in sync with
    ///        the intrusive object list; safe to call from ISR context.
    cap::CNode *get_cspace() const noexcept {
        return cspace_;
    }

    /// @brief Lazily creates and attaches this task's root CNode (CSpace).
    ///        Idempotent: a second call with an existing CSpace is a no-op.
    ///        Called from task context on first capability use.
    void ensure_cspace() noexcept;

    /// @brief Adds a child to this task's process hierarchy.
    void add_child(TaskControlBlock *child) noexcept;

    /// @brief Removes a child from this task's process hierarchy.
    void remove_child(TaskControlBlock *child) noexcept;

    /// @brief Finds a child by PID.
    TaskControlBlock *find_child(uint64_t pid) noexcept;
};

// F21 (#573): the TCB must fit the largest MemPool class on every arch
// (x86_64 8064 B, aarch64 8256 B). A TCB that outgrows the pool cannot be
// allocated and would fail boot — fail at compile time instead.
static_assert(sizeof(TaskControlBlock) <= kernel::kMemPoolMaxBlockSize,
              "TaskControlBlock exceeds largest MemPool class");

// Issue #353: FPU save area must exactly fit the arch save layout and
// stay 64-byte aligned (the switch asm stores 16-byte vectors).
#if defined(CONFIG_ARCH_X86_64)
static_assert(sizeof(((TaskControlBlock *)nullptr)->fpu_state) == 512,
              "x86 FPU area must stay 512 (FXSAVE)");
#else
static_assert(sizeof(((TaskControlBlock *)nullptr)->fpu_state) ==
                  arch::FPU_STATE_AREA_SIZE,
              "FPU area must equal the arch save layout");
#endif
// Note: 64-byte alignment of fpu_state is enforced by its alignas(64)
// member specifier (offsetof is unavailable: TCB is non-standard-layout).

/// @brief Guard-fault predicate shared by all arch fault entries (#434 P3):
///        true iff @p t owns a kslot window (slot VA != 0, i.e. non-HHDM)
///        and @p fault_va lies in the unmapped guard page
///        [kstack_slot_va_, kstack_slot_va_ + PAGE_SIZE).
///        Arch-neutral (no CONFIG_ARCH/ifdefs at call sites): the x86 #PF
///        block calls this behavior-identically, the aa64 EL1 fault entry
///        uses it to arm the guard-abort path.
bool is_stack_guard_fault(const TaskControlBlock &t,
                          uint64_t fault_va) noexcept;

/// @brief Total snapshot bytes for the kernel-stack window state
///        (v0.4.0 MP-6.3): 8 PT page contents + slot bookkeeping.
/// @return Byte count consumed by kslot_snapshot_capture/restore.
size_t kslot_snapshot_bytes();

/// @brief Capture the kstack-window PT contents and slot bookkeeping into
///        @p dst (must hold >= kslot_snapshot_bytes() bytes).
void kslot_snapshot_capture(uint8_t *dst);

/// @brief Restore the kstack-window PT contents and slot bookkeeping from
///        @p src, and flush the TLB for every window VA.
void kslot_snapshot_restore(const uint8_t *src);

/// @brief Issue #704 (P2): keep a live task's kstack slot mapping alive across
///        a snapshot restore.  Purges the restored free list of every entry
///        overlapping @p slot_va, raises the bump floor and re-maps the stack
///        pages; MUST run after kslot_snapshot_restore().
///        CURRENTLY UNREACHABLE for admittable shapes: an in-harness create()
///        takes the HHDM fallback (no kslot) so kstack_slot_va_ == 0, and
///        riscv64 rests at 0 too.  It exists as insurance for the triggers
///        that would re-activate it: a boot-time (pre-harness) task dispatched
///        to the AP, a future in-harness kslot enablement, or user tasks
///        becoming admittable.
///        HAZARD: the re-map is a BSP-local PTE rewrite + invlpg with no AP
///        shootdown - if this ever becomes load-bearing it must be replaced by
///        a skip inside kslot_snapshot_restore (no erase-then-remap window) or
///        a broadcast invalidation (tracked follow-up).
/// @return false when the slot is not a valid window slot (caller fails
///         closed).
bool kslot_quarantine(uint64_t slot_va, uint64_t slot_size,
                      uint64_t stack_phys, size_t stack_pages) noexcept;

// --- Software sentinel canaries (v0.4.0 MP-3) ---
/// @brief Write an 8-byte canary value at @p va through @p pml4.
void canary_write_at(uint64_t va, uint64_t value, uint64_t pml4);
/// @brief Install the user-stack and initial-heap canaries for @p t.
void canary_install_user_segments(TaskControlBlock *t);
/// @brief Install the kernel-stack canary at kernel_stack[0..8).
void canary_install_kernel_stack(TaskControlBlock *t);
/// @brief Verify all installed user-segment canaries (pure reads).
bool canary_verify_user_segments(const TaskControlBlock *t,
                                 uint8_t &bad_segment, uint64_t &bad_va);
/// @brief Verify the kernel-stack canary (pure read).
bool canary_verify_kernel_stack(const TaskControlBlock *t);

} // namespace kernel
