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

/// @file task.cpp
/// @brief TaskControlBlock lifecycle: creation, initialisation, cloning, and
/// cleanup.

#include <kernel/task/task.hpp>
#include <kernel/task/task_path.hpp> // issue #347 Slice C
#include <kernel/task/exit_record.hpp>
#include <kernel/log/dmesg.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/time/posix_time.hpp>
#include <kernel/time/timer_srv.hpp>
#include <kernel/elf/elf_shared.hpp>
#include <kernel/elf/elf_loader.hpp>
#include <kernel/task/tcb_write_log.hpp>
#include <kernel/task/sporadic_server.hpp>
#include <kernel/task/sched_context.hpp>
#include <kernel/task/sched_context_hooks.hpp>
#include <kernel/debug/dump.hpp>
#include <logger.hpp>
#include <string.hpp>
#include <kernel/vfs/vfs.hpp>
#if CONFIG_VFS_SRV
#include <kernel/vfs/vfs_srv.hpp>
#include <kernel/vfs/vfs_chan.hpp>
#include <kernel/vfs/vfs_route.hpp>
#endif
#include <kernel/memory/pmm.hpp>
#include <kernel/memory/vmm.hpp>
#include <kernel/arch/page_table.hpp>
#include <kernel/memory/kernel_object.hpp>
#include <kernel/memory/mempool.hpp>
#include <kernel/cap/cap.hpp>
#include <kernel/cap/carve_binding.hpp>
#include <kernel/cap/frame_foreign_map.hpp>
#include <kernel/cap/vspace_map.hpp>
#include <kernel/ipc/ipc.hpp>
#include <kernel/ipc/buffer_pool.hpp>
#include <kernel/ipc/death_notify.hpp>
#include <kernel/debug/debug_stop.hpp>
#include <kernel/debug/debug_bind.hpp>
#include <kernel/ipc/pager_registry.hpp>
#include <kernel/daemon/daemon_mgr.hpp>
#include <kernel/arch/hal/context_id.hpp>
#include <kernel/sync/notify.hpp>
#include <kernel/sync/eventgroup.hpp>
#include <kernel/sync/sync_srv.hpp>
#include <kernel/ipc/shm_mgr.hpp>
#include <kernel/entropy/entropy_srv.hpp>
#include <kernel/task/sched_policy_srv.hpp>
#include <kernel/log/log_srv.hpp>
#include <kernel/sync/semaphore.hpp>
#include <kernel/sync/mutex.hpp>
#include <kernel/sync/queue.hpp>
#include <kernel/test/resource_tracker.hpp>
#include <kernel/test/park_seam.hpp> // Issue #556: seam_mark_on_create
#include <kernel/core/global_state.hpp>
#include <kernel/arch/hal/irq_guard.hpp>
#include <kernel/arch/hal/iopb.hpp>
#include <kernel/cap/mmio.hpp>
#include <kernel/cap/frame_map.hpp>
#include <kernel/task/kslot_backend.hpp>
#include <kernel/irq_delivery.hpp>
#include <kernel/memory/address.hpp> // issue #52: entry-PC canonical check
#include <kernel/sync/spinlock_guard.hpp> // issue #52: group-table lock
#include <assert.hpp>

#if defined(CONFIG_DEBUG)
// Fault-injection mask for task_step() (issue #347 Slice C, declared in
// task_path.hpp). Test-only; absent in release.
uint64_t kernel::g_test_skip_task_step = 0;
#endif

// BUGS.md#020: ring buffer of recently-created tasks so that when a wild
// write plants a task's `entry` (code address) into some other field, the
// scheduler's effective_priority() guard can name WHICH task's entry was
// copied and (by tcb address) which victim it landed in.
namespace {
struct RecentTask {
    uint64_t entry;
    uint64_t tcb;
    uint64_t ticks;
};
constexpr size_t kRecentTasks = 64;
RecentTask g_recent_tasks[kRecentTasks]{};
size_t g_recent_tasks_idx = 0;
} // namespace


namespace kernel {
namespace debug {
// Issue #264: per-slot single-writer contract. The slot index is claimed
// with an atomic fetch-add (no new lock: creation paths must not acquire
// spinlocks for diagnostics — lock-order risk), so concurrent writers land
// in distinct slots: no mixed entry-from-A/tcb-from-B records, no lost
// updates. The ring is write-only diagnostics (also GDB-readable
// post-mortem); any future READER must pair acquire semantics with these
// slot writes.
void record_task_entry(uint64_t entry, uint64_t tcb) {
    size_t my_idx = __atomic_fetch_add(&g_recent_tasks_idx, 1UL,
                                       __ATOMIC_RELAXED) %
                    kRecentTasks;
    auto &r = g_recent_tasks[my_idx];
    r.entry = entry;
    r.tcb = tcb;
    r.ticks = 0;
}
/// @brief If `value` equals the low 32 bits or full value of a recently
/// created task's `entry`, return that task's tcb address; else 0.
uint64_t find_entry_owner(uint64_t value) {
    for (size_t i = 0; i < kRecentTasks; ++i) {
        const auto &r = g_recent_tasks[i];
        if (r.entry == value ||
            (r.entry & 0xFFFFFFFFULL) == (value & 0xFFFFFFFFULL))
            return r.tcb;
    }
    return 0;
}
} // namespace debug
} // namespace kernel
#include <kernel/task/task_errors.hpp>
#include <string.hpp>
#include <constants.hpp>
#include <kernel/arch/io.hpp>
#include <kernel/arch/timer.hpp>

namespace kernel {

/// @brief Join-rendezvous handoff (issue #53, phase ii): if a joiner is
///        registered on the terminating thread @p t, hand it t.exit_code
///        and wake it.  Lock-free like the waitpid wake path: the slot is
///        installed by an atomic CAS and cleared by the joiner's collect
///        path or its death cleanup, so a set slot always names a live or
///        zombie-but-unfreed TCB; the is_valid + back-pointer checks below
///        drop a stale slot without touching it.  The joiner's rescan
///        collects and reaps, so a missed wake (spurious, or a reap racing
///        the rescan) still converges via the handoff latch (join_ready_).
void TaskControlBlock::thread_join_note_termination(
    TaskControlBlock &t) noexcept {
    if (!t.is_thread()) {
        return;
    }
    auto *joiner = __atomic_load_n(&t.join_waiter_, __ATOMIC_ACQUIRE);
    if (joiner == nullptr) {
        return;
    }
    if (!TaskControlBlock::is_valid(joiner) ||
        __atomic_load_n(&joiner->join_target_id_, __ATOMIC_ACQUIRE) !=
            t.id) {
        // Stale slot (joiner died without cleanup — defensive; cleanup
        // clears it first).  Drop it; the joiner is gone either way.
        __atomic_store_n(&t.join_waiter_, nullptr, __ATOMIC_RELEASE);
        return;
    }
    __atomic_store_n(&joiner->join_status_, t.exit_code, __ATOMIC_RELEASE);
    __atomic_store_n(&joiner->join_ready_, true, __ATOMIC_RELEASE);
    // Wake only a blocked joiner (mirrors wake_waiting_parent: never
    // resurrect a TERMINATED task via set_task_ready).  Plain read like
    // the waitpid wake paths (same trap/IRQ discipline).
    if (joiner->state == TaskState::BLOCKED) {
        Scheduler::set_task_ready(*joiner);
    }
    // Slot cleared by the joiner's collect path (or its death cleanup).
}

/// @brief Clear a dying joiner's registration (issue #53): resolve the
///        target by id (never a stored pointer — the target may have been
///        reaped) and drop this task's slot only if it still names us.
///        Called from TCB::cleanup() before any free, so a later EXIT of
///        the target never touches freed memory.
void TaskControlBlock::thread_join_unregister() noexcept {
    const uint64_t target_id =
        __atomic_load_n(&join_target_id_, __ATOMIC_ACQUIRE);
    if (target_id == 0) {
        return;
    }
    auto *target = Scheduler::find_task(target_id);
    if (target != nullptr && TaskControlBlock::is_valid(target) &&
        __atomic_load_n(&target->join_waiter_, __ATOMIC_ACQUIRE) == this) {
        __atomic_store_n(&target->join_waiter_, nullptr, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&join_target_id_, static_cast<uint64_t>(0),
                     __ATOMIC_RELEASE);
}

/// @brief Trampoline wrapper for kernel task entry points.
/// Set as RIP in the ISR save frame; RDI (first argument) is set to the
/// actual entry function. After entry() returns, the task is terminated so
/// its state transitions to TERMINATED and any waiter (e.g. a test harness
/// spinning on task->state) observes completion.  Previously this fell into
/// an infinite hlt loop, leaving the task RUNNING forever and deadlocking
/// any caller that waits for termination (ipc_blocking test hang).
/// All arches: the initial frame leaves the link register zeroed (x86: no
/// return address above RBP; aarch64: x30=0; riscv: ra=0), so a task whose
/// entry returns would branch to 0 without this catcher (#356: ELR/sepc=0
/// faults on aarch64/riscv64).
// NOT instrumented (coverage builds): _task_trampoline is entered by the
// context switch with a synthetic frame — there is no return address above
// RBP, so the -finstrument-functions hook would read the unmapped stack top
// and page-fault before the task ever runs (issue #122).
static void __attribute__((no_instrument_function))
_task_trampoline(void (*entry)()) {
    entry();
    auto *self = Scheduler::current_task();
    if (self)
        Scheduler::terminate(*self, 0, kernel::ipc::DeathCause::Exit);
    // Issue #513: a parked corpse must never blackout the hart.  The
    // self-termination above normally switches away (terminate_err arms
    // idle on empty runq), but if this park is ever reached with SIE=0
    // (inherited IRQ-off window — the sti/hlt/cli wait pattern leaves
    // SIE=0), a bare hlt would sleep through all wakeups with no timer
    // to rescue it.  Enable first: ticks keep flowing and the next tick
    // schedules away from this dead task.
    arch::sti();
    for (;;)
        arch::hlt();
}

/// @brief Allocates and initialises a SporadicServer for a daemon task
///        from the MemPool.  Idempotent (returns early if already set).
void TaskControlBlock::init_sporadic_server(
    uint64_t budget_c, uint64_t period_t, uint64_t bg_prio,
    uint64_t budget_granularity, task::ServerMode mode) noexcept {
    if (sporadic_server)
        return;
    auto *ss = static_cast<task::SporadicServer *>(
        MemPool::alloc(sizeof(task::SporadicServer)));
    if (!ss)
        return;
    // Vptr hazard: memset(0) would wipe the KernelObject vptr, so the block is
    // memset FIRST (preserving zero-init of the derived POD members), then
    // placement-news the default ctor to install the vptr + base state, then
    // mark_pool_backed (stack test instances stay unmarked), then init() sets
    // every derived member.
    memset(ss, 0, sizeof(task::SporadicServer));
    new (ss) task::SporadicServer;
    ss->mark_pool_backed();
    ss->init(budget_c, period_t, bg_prio, budget_granularity, mode);
    ss->set_base_priority(priority);
    // Over-budget attach fails closed: release the server and leave the
    // task without one (typed path, no panic — the same shape as the
    // failed MemPool::alloc above, which returns before touching state).
    if (!attach_object(ss)) {
        ss->release();
        return;
    }
    sporadic_server = ss;
    Scheduler::inc_sporadic_count();
}

/// @brief Lazily creates this task's root CNode (CSpace) from the MemPool.
///        Idempotent: returns early if the CSpace already exists.  The node
///        is pool-backed and attached to this task's intrusive object list so
///        teardown (release_all_objects) reclaims it deterministically.
///        The task's own id serves as the cspace_id decoded from handles
///        (no global registry in iteration-1 CSpace; handles are validated
///        against the current task's root CNode only).
///        Issue #265 contract note: the 8-bit truncation is a same-CNode
///        self-consistency tag, NOT a global identity.  lookup() always
///        resolves inside the caller's own CNode with slot+gen+rights fully
///        mediating, so aliased tags across tasks grant no cross-task access
///        and nothing can exhaust (CNodes free on task death).  The mask is
///        load-bearing: storing the full id while the wire format stays
///        8-bit would self-reject every task with id > 255.  A future global
///        cspace registry must widen CAP_HANDLE_IDBITS first.
///        Bootstrapping side (issue #171 P4): null-until-first-use IS the
///        creator-seeding invariant — nothing installs caps at task birth,
///        so a driver that never makes a cap syscall keeps a null CSpace
///        and can hold nothing.  Idempotent: safe to call on every cap
///        path (syscalls, daemon startup, tests).
void TaskControlBlock::ensure_cspace() noexcept {
    if (cspace_)
        return;
    auto *node = cap::CNode::create(static_cast<uint32_t>(id & 0xFFu));
    if (!node)
        return;
    // Over-budget attach fails closed: release the node and leave the
    // CSpace null ("no cap, no crash" — the same shape as a failed
    // CNode::create above).
    if (!attach_object(node)) {
        node->release();
        return;
    }
    cspace_ = node;
}

/// @brief Attaches @p obj to this task's intrusive object list.
///        Only called while the task is not visible to the scheduler
///        (pre-add_task or inside cleanup under IrqGuard), so the list
///        is never mutated from IRQ context.
///        Refuses (no mutation) past effective_object_budget() — fail closed.
bool TaskControlBlock::attach_object(KernelObject *obj) noexcept {
    if (!obj)
        return false;
    if (object_count_ >= effective_object_budget())
        return false;
    obj->task_obj_prev_ = nullptr;
    obj->task_obj_next_ = task_obj_head_;
    if (task_obj_head_)
        task_obj_head_->task_obj_prev_ = obj;
    else
        task_obj_tail_ = obj;
    task_obj_head_ = obj;
    ++object_count_;
    return true;
}

/// @brief Unlinks @p obj from this task's object list WITHOUT releasing it.
void TaskControlBlock::detach_object(KernelObject *obj) noexcept {
    if (!obj)
        return;
    if (obj->task_obj_prev_)
        obj->task_obj_prev_->task_obj_next_ = obj->task_obj_next_;
    else
        task_obj_head_ = obj->task_obj_next_;
    if (obj->task_obj_next_)
        obj->task_obj_next_->task_obj_prev_ = obj->task_obj_prev_;
    else
        task_obj_tail_ = obj->task_obj_prev_;
    obj->task_obj_prev_ = nullptr;
    obj->task_obj_next_ = nullptr;
    if (sporadic_server == obj)
        sporadic_server = nullptr;
    if (cspace_ == obj)
        cspace_ = nullptr;
    // Floor at 0: detach_object is also the snapshot-restore path, where
    // the count may already have been rewound.
    if (object_count_ > 0) {
        --object_count_;
    }
}

/// @brief Effective row budget: row-set value clamped to the configured
///        window; 0 reads the row default (every TCB memset site zeroes the
///        block, so pre-compose tasks always read the default).
uint32_t TaskControlBlock::effective_object_budget() const noexcept {
    if (object_budget_ == 0) {
        return CONFIG_MAX_PER_TASK_OBJECTS;
    }
    if (object_budget_ < CONFIG_MAX_PER_TASK_OBJECTS) {
        return CONFIG_MAX_PER_TASK_OBJECTS;
    }
    if (object_budget_ > CONFIG_MAX_PER_TASK_OBJECTS_INFRA) {
        return CONFIG_MAX_PER_TASK_OBJECTS_INFRA;
    }
    return object_budget_;
}

/// @brief Row budget setter (sdf_compose success path). Clamped on read,
///        so the stored value is verbatim — never trusted directly.
void TaskControlBlock::set_object_budget(uint32_t budget) noexcept {
    if (budget > CONFIG_MAX_PER_TASK_OBJECTS_INFRA) {
        budget = CONFIG_MAX_PER_TASK_OBJECTS_INFRA;
    }
    object_budget_ = static_cast<uint16_t>(budget);
}

/// @brief Unlinks every node from this task's object list WITHOUT releasing
///        any of them.  Bounded by effective_object_budget() pop-head
///        iterations (runaway-link protection) — the same clamped bound the
///        attach refusal enforces, so the walk always covers every owned
///        node.
/// @note Snapshot-restore path: the MemPool restore (pool rewind) runs BEFORE
///       this in snapshot_restore(), so blocks freed during the test have been
///       returned to the free list and may be 0xDD-poisoned.  This routine only
///       ever unlinks (never releases) and stops the walk if it encounters a
///       poisoned block, so it can never double-free or follow a garbage chain.
void TaskControlBlock::detach_all_objects(bool keep_cspace) noexcept {
    for (uint32_t i = 0; i < effective_object_budget() && task_obj_head_;
         ++i) {
        KernelObject *obj = task_obj_head_;
        // Poison guard: a pool-rewound block's first qword is 0xDDDD... under
        // CONFIG_DEBUG.  A live object's first qword is its vptr (a kernel-high
        // address, at/above arch::HHDM_OFFSET), which passes the low-address
        // check.  Stop the walk rather than following garbage links.
        if (reinterpret_cast<uintptr_t>(obj) < arch::HHDM_OFFSET ||
            *reinterpret_cast<const uint64_t *>(obj) == 0xDDDDDDDDDDDDDDDDULL) {
            break;
        }
        task_obj_head_ = obj->task_obj_next_;
        if (task_obj_head_)
            task_obj_head_->task_obj_prev_ = nullptr;
        else
            task_obj_tail_ = nullptr;
        obj->task_obj_next_ = nullptr;
        obj->task_obj_prev_ = nullptr;
        if (object_count_ > 0) {
            --object_count_;
        }
    }
    task_obj_head_ = nullptr;
    task_obj_tail_ = nullptr;
    // The list is unconditionally emptied above (a poison break still
    // nulls the head), so the count is exactly 0 regardless of walk length.
    object_count_ = 0;
    sporadic_server = nullptr;
    if (!keep_cspace)
        cspace_ = nullptr;
}

/// @brief Releases every node on this task's object list (teardown).
///        Drops the TCB's own reference on each node.  The last reference
///        invokes the node's virtual dispose() (SporadicServer frees itself and
///        decrements the sporadic count; a future shared object survives if
///        other holders remain).
/// @note The refcount invariant is `>= 1` universally (double-release guard);
///       `== 1` only for non-shared (private-owned) nodes, where the TCB is the
///       only long-lived holder and a stray ScopedRef pin at teardown is a bug.
///       Shared nodes (is_shared() == true) may hold references from other
///       tasks/CPUs and legitimately survive this release.
void TaskControlBlock::release_all_objects() noexcept {
    while (task_obj_head_) {
        KernelObject *obj = task_obj_head_;
        task_obj_head_ = obj->task_obj_next_;
        if (task_obj_head_)
            task_obj_head_->task_obj_prev_ = nullptr;
        else
            task_obj_tail_ = nullptr;
        obj->task_obj_next_ = nullptr;
        obj->task_obj_prev_ = nullptr;
        // Double-release guard: at teardown every node must still hold at
        // least the TCB ownership reference.  A 0-count node means a prior
        // release already ran dispose() — fail fast in debug instead of
        // freeing an object that another owner may still reference.  For
        // non-shared (private) nodes the count must be exactly 1.
#if defined(CONFIG_DEBUG)
        ENSURE(obj->refcount() >= 1U);
        if (!obj->is_shared())
            ENSURE(obj->refcount() == 1U);
#endif
        obj->release();
    }
    task_obj_head_ = nullptr;
    task_obj_tail_ = nullptr;
    object_count_ = 0;
    sporadic_server = nullptr;
    cspace_ = nullptr;
}

/// @brief Initialises common fields of a newly allocated TaskControlBlock.
/// Sets up fd table, cwd, IPC objects (MessageQueue, Notify, EventGroup),
/// process-hierarchy links, signal handlers, and buffer pool state.
static uint32_t s_next_generation = 1;

/// @brief Single allocator for fresh task generations (issue #564 F11
///        Stage B, drift 4). Every TCB gets its generation from here
///        before it becomes reachable (INV-PROC-13): init_task_common
///        today, clone from Stage B. No code treats generation == 0 as
///        "unset" (only wdog_gen, timerfd slot gens and buffer-pool slot
///        gens use 0 sentinels — never TCB.generation), so assigning a
///        fresh generation to fork children strengthens the (pid, gen)
///        key in tcb_control.cpp:104, resolve_live_target and the
///        DerivationTable without changing any consumer. S3 follow-up
///        (out of scope here): spawn_thread still leaves generation 0;
///        threads are never proc-mgr holds, so the Q9 gen check for
///        threads stays as weak as it is today.
static uint32_t next_task_generation() noexcept {
    return __atomic_fetch_add(&s_next_generation, 1, __ATOMIC_RELAXED);
}

void init_task_common(TaskControlBlock &tcb) {
    tcb.generation = next_task_generation();
    for (size_t i = 0; i < vfs::MAX_FDS; ++i) {
        tcb.fd_table.fds[i].used = false;
        tcb.fd_table.fds[i].vnode = nullptr;
        tcb.fd_table.fds[i].offset = 0;
        tcb.fd_table.fds[i].flags = 0;
#if CONFIG_VFS_SRV
        tcb.fd_table.fds[i].open_id = 0;
#endif
    }
    tcb.cwd[0] = '/';
    tcb.cwd[1] = '\0';
    tcb.cwd_vnode = vfs::get_root_vnode();
    if (tcb.cwd_vnode)
        vfs::vnode_ref_inc(tcb.cwd_vnode);

    // Initialize IPC message queue
    tcb.msg_queue.init();
    tcb.msg_queue.owner = &tcb;
    kernel::test::ResourceTracker::instance().track_msg_queue_add();
    tcb.blocked_next = nullptr;
    tcb.blocked_prev = nullptr;
    tcb.blocked_on_queue = nullptr;
    tcb.reply_wait = false;
    tcb.reply_wait_dest_id = 0;
    tcb.reply_wait_dest_gen = 0;
    tcb.reply_ticket = 0;
    tcb.last_caller_id = 0;
    tcb.last_caller_gen = 0;
    tcb.ipc_direct_attempts = 0;
    tcb.waiting_on_semaphore = nullptr;
    tcb.waiting_on_eventgroup = nullptr;
    tcb.waiting_on_queue = nullptr;
    tcb.blocked_on_pager_fault = nullptr; // issue #107
    tcb.stack_pdpt_phys_ = 0;
    tcb.is_user_ = false;
    tcb.user_stack_ = 0;
    tcb.user_stack_size_ = 0;

    tcb.notify.init();
    kernel::test::ResourceTracker::instance().track_notify_add();

    tcb.event_group.init();
    kernel::test::ResourceTracker::instance().track_event_group_add();
    // Issue #542: tasks are counted at TCB birth (this funnel, clone,
    // spawn_thread), removed once in complete_teardown(); registration
    // is not accounting. Pairs with the remove in complete_teardown and
    // the manual remove in ElfLoader::destroy_completed_tcb.
    kernel::test::ResourceTracker::instance().track_task_add();

    // Process hierarchy initialization
    tcb.first_child = nullptr;
    tcb.next_sibling = nullptr;
    tcb.prev_sibling = nullptr;
    tcb.num_children = 0;

    // Buffer pool list starts empty
    tcb.buf_list_head = -1;

    // Issue #409: teardown ownership is per-occupancy state. The deferred-
    // kill generation snapshot rejects recycled occupants before the claim
    // is ever consulted, and the memset sites zero the block — these
    // explicit resets document that a recycled block never inherits a
    // stale claim or completion from its previous occupant.
    tcb.teardown_claimed_ = false;
    tcb.teardown_completed_ = false;

    // Issue #578/#556: park/direct-test membership — a task created
    // while either seam is armed on this CPU joins the test window
    // (harness + test-spawned tasks only). memset already zeroed the
    // field; set the live value here so clone/spawn_thread/elf paths
    // (below) share the rule.
    tcb.park_test_member = kernel::test::seam_mark_on_create() &&
                           Scheduler::is_test_active();

    // Signal handlers all default to nullptr (SIG_DFL)
    for (size_t i = 0; i < MAX_SIGNAL_HANDLERS; ++i) {
        tcb.signal_handlers[i] = nullptr;
    }
    tcb.pending_signals = 0;
}

// BUGS.md#019/#020: after MemPool::alloc() returns a TCB block (but BEFORE it
// is zeroed/reused), verify it is not still aliased by a live reference.  If
// the block we just got is pointed to by current_task_ptr_, any live task's
// child/sibling/sporadic_server/parent_id linkage, or the scheduler id_table_,
// then the previous owner was freed while still referenced — the use-after-free
// that later manifests as a 0xDD poison GPF / mass ctx.rip=0 corruption.  This
// converts the silent corruption into a precise, catchable fault naming the
// offending alias instead of corrupting random kernel state.  Called from both
// create() and create_user() (create_user previously lacked this check, which
// is how the buffer_pool_* tests reproduced the UAF).
#ifdef CONFIG_DEBUG
static void debug_check_tcb_reuse(TaskControlBlock *tcb) {
    auto *cur = Scheduler::current_task();
    if (cur == tcb) {
        kernel::Logger::fatal("BUGS.md#019/#020: create reused the CURRENT "
                              "task's TCB block %p",
                              tcb);
        kernel::debug::dump_scheduler_info();
        panic("TCB reuse of current task (UAF)");
    }
    if (Scheduler::debug_id_table_references(tcb)) {
        kernel::Logger::fatal("BUGS.md#019/#020: create reused TCB block %p "
                              "still aliased by scheduler id_table_",
                              tcb);
        kernel::debug::dump_scheduler_info();
        panic("TCB reuse of id_table_-aliased block (UAF)");
    }
    uint64_t n = Scheduler::task_count();
    for (uint64_t i = 0; i < n; ++i) {
        auto *t = Scheduler::task_at(i);
        if (!t || t == tcb)
            continue;
        if (t->first_child == tcb || t->next_sibling == tcb ||
            reinterpret_cast<void *>(t->get_sporadic_server()) ==
                reinterpret_cast<void *>(tcb) ||
            t->runq_next_ == tcb || t->blocked_next == tcb ||
            t->dl_next_ == tcb ||
            (tcb->id != 0 && static_cast<uint64_t>(t->parent_id) == tcb->id)) {
            kernel::Logger::fatal(
                "BUGS.md#019/#020: create reused TCB block %p "
                "still referenced by task %u (child=%p sib=%p "
                "spor=%p par=%lu)",
                tcb, t->id, t->first_child, t->next_sibling,
                t->get_sporadic_server(), static_cast<uint64_t>(t->parent_id));
            kernel::debug::dump_scheduler_info();
            panic("TCB reuse of live-referenced block (UAF)");
        }
    }
}
#endif

// ---------------------------------------------------------------------------
// Kernel-stack window slot allocator (indexed pool)
// ---------------------------------------------------------------------------

namespace {

struct KSlotEntry {
    uint64_t va;
    uint64_t size;
    int32_t next;
};

static constexpr int32_t KSLOT_POOL_SIZE = 64;
static_assert(KSLOT_POOL_SIZE >= CONFIG_MAX_TASKS,
              "KSLOT_POOL_SIZE must be >= CONFIG_MAX_TASKS to provide a "
              "guarded kernel-stack slot for every possible task");
static KSlotEntry s_kslot_pool[KSLOT_POOL_SIZE];
static int32_t s_kslot_free_head = -1;
static int32_t s_kslot_list = -1;
static uint64_t s_kslot_bump = CONFIG_KSTACK_WINDOW_BASE;
// kslot state is ISR-reachable: the timer ISR (on_tick -> reap_orphans ->
// idle TaskControlBlock::create) calls alloc_kslot() every 100 ticks, and
// free_kslot() runs at task exit.  A plain SpinLock would deadlock (task
// holder preempted by the ISR can never release it) — IRQ masking via
// arch::IrqGuard is REQUIRED (docs/irqguard-ledger.md T1-T3).

__attribute__((constructor)) static void init_kslot_pool() {
    for (int32_t i = 0; i < KSLOT_POOL_SIZE - 1; ++i)
        s_kslot_pool[i].next = i + 1;
    s_kslot_pool[KSLOT_POOL_SIZE - 1].next = -1;
    s_kslot_free_head = 0;
    s_kslot_list = -1;
}

static uint64_t stack_size_for_priority(uint64_t priority) {
    constexpr uint64_t table[] = CONFIG_STACK_SIZE_TABLE;
    constexpr uint64_t tiers = sizeof(table) / sizeof(table[0]);
    if (tiers == 0)
        return CONFIG_STACK_SIZE;
    uint64_t idx = priority;
    if (idx >= tiers)
        idx = tiers - 1;
    return table[idx];
}

// ---------------------------------------------------------------------------
// User-mode yield stub
//
// create_user() historically stored the caller's `entry` (a kernel .text
// address of a C++ lambda) directly into the user iret frame.  Such a task
// MUST NOT be dispatched: the CPU would fetch a kernel address in user mode
// (CS=0x1B) -> #PF, and the user page table maps only PAGE_USER frames.
// BUGS.md#020.  A C++ lambda cannot run in user mode at all (there is no
// mechanism to map it); a real user task is an ELF-loaded app.  So for
// create_user() tasks whose saved entry is a kernel-half placeholder we
// install a tiny user-mode stub that yields forever.  A caller-supplied
// real user entry (e.g. a per-test spinner page) is left executable —
// that is what makes per-test fault injection work on every arch
// (issue #533; the stub replaces a placeholder only, never a real entry).
// Parity contract (issue #660, INV-STUB-1/2): on ALL THREE arches the
// installer rewrites the frame slot the dispatcher actually consumes
// (x86_64: iret RIP/RDI at context.rsp; riscv64: stacked SEPC at
// frame[31]; aarch64: stacked ELR at frame[32] = context.sp_el0 + 256)
// and skips install for a caller-supplied user entry before any
// allocation (no orphan page/PTE on the miss path).
// The stub VA is in low user space and never collides with test buffer VAs
// (>= 0x100000000) or the stack/heap (0x60000000/0x70000000).
// ---------------------------------------------------------------------------

/// @brief VA where the user-mode yield stub is mapped for every create_user()
///        task.  Chosen to avoid mem::STACK_VADDR/HEAP_VADDR and the buffer
///        test VAs (>= 0x100000000).  Canonical value lives in task.hpp
///        (kernel::task::kUserYieldStubVa) for debugger tests.
constexpr uint64_t kUserYieldStubVa = task::kUserYieldStubVa;

#if defined(CONFIG_ARCH_AARCH64)
// Frame-slot contract for the stacked trap frame (vectors.S save_all /
// restore_all: 36 qwords / 288 B; sp+248 SP_EL0, sp+256 ELR_EL1, sp+264
// SPSR_EL1). The dispatcher restores ELR from the stacked slot
// (scheduler_switch.cpp:665 reads f[256/8]), never from context.elr_el1
// (display-only exit_rip, scheduler_switch.cpp:604). Issue #660.
constexpr size_t kAa64TrapFrameQwords = 36;
constexpr size_t kAa64FrameElrIdx = 256 / 8; // == 32: stacked ELR slot
#endif

/// @brief Per-arch machine code for "yield forever" (syscall YIELD=0 loop).
#if defined(CONFIG_ARCH_X86_64)
//   xor eax,eax     31 C0     ; rax = SyscallNumber::YIELD (0)
//   int $0x80        CD 80    ; trap gate vector 0x80 (isr_128) — GS-free path.
//                             ; NOT `syscall` (0F 05): MSR_KERNEL_GS_BASE is
//                             ; never written, so syscall_entry's swapgs would
//                             ; #PF to phys 0 (see
//                             audits/gs-base-swapgs-audit-v0.3.9.md F-1).
//   jmp -6          EB FA
static constexpr uint8_t kUserYieldStub[] = {0x31, 0xC0, 0xCD,
                                             0x80, 0xEB, 0xFA};
#elif defined(CONFIG_ARCH_AARCH64)
//   mov x8, #0      08 00 80 d2  ; x8 = SyscallNumber::YIELD (0)
//   svc #0          01 00 00 d4
//   b .-8           FE FF FF 17  ; loop to the mov (yield forever).
//   (Issue #235, disassembly-verified with aarch64-elf-objdump: the prior
//   bytes set x0 (not the x8 syscall-number register) and branched +96
//   out of the stub (18 00 00 14), so fresh tasks issued a garbage
//   syscall then fell off into unmapped memory. Offsets are relative to
//   the branch instruction itself.)
static constexpr uint8_t kUserYieldStub[] = {
    0x08, 0x00, 0x80, 0xD2, 0x01, 0x00, 0x00, 0xD4, 0xFE, 0xFF, 0xFF, 0x17};
#elif defined(CONFIG_ARCH_RISCV64)
//   li a7, 0        13 00 80 00  ; a7 = SyscallNumber::YIELD (0)
//   ecall           73 00 00 00
//   j -12           6f 00 00 00  ; (jump relative 0 — tighten below)
static constexpr uint8_t kUserYieldStub[] = {
    0x13, 0x00, 0x80, 0x00, 0x73, 0x00, 0x00, 0x00, 0x6f, 0x00, 0x00, 0x00};
#endif

/// @brief Map the user-mode yield stub into @p tcb's user PML4 and rewrite the
///        DISPATCHED frame slot to point at it (x86_64: iret RIP/RDI;
///        riscv64: stacked SEPC frame[31]; aarch64: stacked ELR frame[32]).
///        Returns false if the stub page cannot be allocated/mapped, or if
///        the saved entry is not a kernel-half placeholder (issue #533:
///        a caller-supplied real user entry is executed as-is — the stub
///        is never installed and no page is allocated or mapped; issue
///        #660: the aarch64 gate inspects the stacked slot, since
///        context.elr_el1 is display-only).
/// @post After a successful call, dispatching @p tcb enters user mode at the
///       yield stub (never a kernel address) and cooperatively yields forever.
static bool install_user_yield_stub(TaskControlBlock &tcb) {
#if defined(CONFIG_ARCH_X86_64)
    // The saved iret frame stores the (placeholder kernel) entry in two slots:
    // the iret RIP and the SysV rdi copy.  The placeholder is a kernel
    // higher-half address (TaskControlBlock::is_kernel_address()); a caller
    // supplied user entry means the caller owns the mapping — leave the
    // frame as-is.  Issue #533: hoisted before any allocation so the miss
    // path maps nothing (no orphan PTE to a freed page).
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *frame = reinterpret_cast<uint64_t *>(tcb.context.rsp);
    size_t slots = (tcb.kernel_stack_top - tcb.context.rsp) / sizeof(uint64_t);

    uint64_t original_entry = 0;
    for (size_t i = 0; i < slots; ++i) {
        if (TaskControlBlock::is_kernel_address(frame[i])) {
            original_entry = frame[i];
            break;
        }
    }
    if (original_entry == 0)
        return false;
#elif defined(CONFIG_ARCH_RISCV64)
    // SEPC at frame offset 31 (SAVE_SIZE = 37 qwords).  Issue #533:
    // x86-parity gate — only a kernel-half placeholder is rewritten.  A
    // caller-supplied user entry (e.g. a per-test spinner page) survives,
    // so the task executes its own mapped page instead of the shared stub
    // (whose stale fetch under emulation caused the control-arm flake).
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *frame = reinterpret_cast<uint64_t *>(tcb.context.sp);
    if (frame == nullptr || !TaskControlBlock::is_kernel_address(frame[31]))
        return false;
#elif defined(CONFIG_ARCH_AARCH64)
    // Issue #660 (INV-STUB-2/3): the dispatcher consumes the STACKED ELR
    // slot at context.sp_el0 + 256 (frame[32]), so the placeholder gate
    // must inspect that slot — context.elr_el1 is display-only.  Hoisted
    // above PMM::alloc_user_page() so the user-entry miss path maps
    // nothing (x86/riscv64 parity: no orphan PTE).
    uint64_t frame_va = tcb.context.sp_el0;
    if (frame_va < reinterpret_cast<uint64_t>(tcb.kernel_stack) ||
        frame_va + kAa64TrapFrameQwords * sizeof(uint64_t) >
            tcb.kernel_stack_top)
        return false;
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *frame = reinterpret_cast<uint64_t *>(frame_va);
    if (!TaskControlBlock::is_kernel_address(frame[kAa64FrameElrIdx]))
        return false;
#endif

    uint64_t stub_phys = PMM::alloc_user_page();
    if (!stub_phys)
        return false;

    // Copy the stub machine code into the physical page (HHDM alias).
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *dst = reinterpret_cast<uint8_t *>(arch::HHDM_OFFSET + stub_phys);
    for (size_t i = 0; i < sizeof(kUserYieldStub); ++i)
        dst[i] = kUserYieldStub[i];

    if (!tcb.get_page_table()) {
        PMM::free_page(stub_phys);
        return false;
    }
    // Issue #363 option-B: stub is executed in user mode — explicit CODE.
    VMM::map_page_in_pml4(kUserYieldStubVa, stub_phys, true, true,
                          tcb.get_page_table());

#if defined(CONFIG_ARCH_X86_64)
    // Entry validation hoisted above (issue #533); the miss path maps
    // nothing, so this loop only ever rewrites a found placeholder.
    for (size_t i = 0; i < slots; ++i)
        if (frame[i] == original_entry)
            frame[i] = kUserYieldStubVa;
#elif defined(CONFIG_ARCH_AARCH64)
    // Issue #660: rewrite the DISPATCHED source — the stacked ELR slot
    // (frame[kAa64FrameElrIdx], context.sp_el0 + 256).  Writing only
    // context.elr_el1 left the kernel-half placeholder dispatched, so the
    // first EL0 fetch faulted (esr=0x82000004) and the child died before
    // attach (-ESRCH).  `frame` is the hoisted gate pointer; nothing
    // between the gate and this line mutates sp_el0.  The elr_el1 write
    // stays as the display-only exit_rip source (scheduler_switch.cpp:604).
    frame[kAa64FrameElrIdx] = kUserYieldStubVa;
    tcb.context.elr_el1 = kUserYieldStubVa;
#elif defined(CONFIG_ARCH_RISCV64)
    // Entry validation hoisted above (issue #533): reaching here means the
    // stacked SEPC held a kernel-half placeholder (frame is the hoisted
    // gate's pointer).  SEPC at frame offset 31 (SAVE_SIZE = 37 qwords).
    frame[31] = kUserYieldStubVa;
#endif
    return true;
}

/// @brief True when create_user()'s saved entry is still the kernel-half
///        placeholder (same per-arch gate as install_user_yield_stub).
static bool create_user_entry_is_placeholder(const TaskControlBlock &tcb) {
#if defined(CONFIG_ARCH_X86_64)
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *frame = reinterpret_cast<uint64_t *>(tcb.context.rsp);
    if (frame == nullptr) {
        return false;
    }
    const size_t slots =
        (tcb.kernel_stack_top - tcb.context.rsp) / sizeof(uint64_t);
    for (size_t i = 0; i < slots; ++i) {
        if (TaskControlBlock::is_kernel_address(frame[i])) {
            return true;
        }
    }
    return false;
#elif defined(CONFIG_ARCH_RISCV64)
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *frame = reinterpret_cast<uint64_t *>(tcb.context.sp);
    return frame != nullptr && TaskControlBlock::is_kernel_address(frame[31]);
#elif defined(CONFIG_ARCH_AARCH64)
    const uint64_t frame_va = tcb.context.sp_el0;
    if (frame_va < reinterpret_cast<uint64_t>(tcb.kernel_stack) ||
        frame_va + kAa64TrapFrameQwords * sizeof(uint64_t) >
            tcb.kernel_stack_top) {
        return false;
    }
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *frame = reinterpret_cast<uint64_t *>(frame_va);
    return TaskControlBlock::is_kernel_address(frame[kAa64FrameElrIdx]);
#else
    (void)tcb;
    return false;
#endif
}

static uint64_t alloc_kslot(uint64_t stack_size) {
    // #434 P1: arch-neutral. Window tables are wired by the build-selected
    // backend (x86_64/aa64); rv64 stub returns false -> exhaustion-0 path
    // (general mechanism, no arch guard in callers). Lazy init: must run
    // after PMM and VMM init (first create() is in Scheduler::init()).
    if (!kslot_backend::wire_window_tables())
        return 0;

    uint64_t slot_size = ((stack_size + 4095) / 4096) * 4096 + 4096;

    { // Free list (first-fit), IRQ-safe.
        arch::IrqGuard _g{};
        int32_t *pp = &s_kslot_list;
        while (*pp >= 0) {
            KSlotEntry &e = s_kslot_pool[*pp];
            if (e.size >= slot_size) {
                uint64_t va = e.va;
                if (va < CONFIG_KSTACK_WINDOW_BASE ||
                    va + e.size >
                        CONFIG_KSTACK_WINDOW_BASE + CONFIG_KSTACK_WINDOW_SIZE)
                    panic("kslot free list corrupt");
                int32_t next = e.next;
                e.next = s_kslot_free_head;
                s_kslot_free_head = *pp;
                *pp = next;
                return va;
            }
            pp = &e.next;
        }
    }

    { // Bump allocate, IRQ-safe.
        arch::IrqGuard _g{};
        uint64_t va = s_kslot_bump;
        if (va + slot_size >
            CONFIG_KSTACK_WINDOW_BASE + CONFIG_KSTACK_WINDOW_SIZE)
            return 0;
        s_kslot_bump = va + slot_size;
        return va;
    }
}

static void free_kslot(uint64_t va, uint64_t size) {
    arch::IrqGuard _g{};
    if (va == 0 || s_kslot_free_head < 0)
        return;
    int32_t idx = s_kslot_free_head;
    s_kslot_free_head = s_kslot_pool[idx].next;
    s_kslot_pool[idx].va = va;
    s_kslot_pool[idx].size = size;
    s_kslot_pool[idx].next = s_kslot_list;
    s_kslot_list = idx;
}

// ---------------------------------------------------------------------------
// Kernel-stack window backend (build-selected TU, SPEC §3.1)
// ---------------------------------------------------------------------------
// Table wiring, map/unmap, and TLB maintenance live in
// kslot_backend::{wire_window_tables,map_window_page,unmap_window_page,
// flush_window_va}. task.cpp keeps only the shared policy (pool/bump,
// guard+stack layout, teardown order). No CONFIG_ARCH here (C3).

} // anonymous namespace

// ---------------------------------------------------------------------------
// kslot snapshot support (v0.4.0 MP-6.3)
// ---------------------------------------------------------------------------
// The kstack-window PT pages are boot-shared (referenced by value from every
// private kernel-half PML4), and the slot bookkeeping (bump pointer, free
// list, pool) is NOT rewound by the MemPool/PMM snapshots.  Tests that map /
// unmap kstack pages or allocate/free slots would otherwise leak stale PTEs
// or slots across test boundaries.  test_isolate.cpp snapshots and restores
// this state at every test boundary.

size_t kslot_snapshot_bytes() {
    return kslot_backend::snapshot_bytes() + sizeof(uint64_t) +
           2 * sizeof(int32_t) + KSLOT_POOL_SIZE * sizeof(KSlotEntry);
}

void kslot_snapshot_capture(uint8_t *dst) {
    size_t off = 0;
    size_t back = kslot_backend::snapshot_bytes();
    if (back) {
        kslot_backend::snapshot_capture(dst);
        off += back;
    }
    __builtin_memcpy(dst + off, &s_kslot_bump, sizeof(s_kslot_bump));
    off += sizeof(s_kslot_bump);
    __builtin_memcpy(dst + off, &s_kslot_list, sizeof(s_kslot_list));
    off += sizeof(s_kslot_list);
    __builtin_memcpy(dst + off, &s_kslot_free_head, sizeof(s_kslot_free_head));
    off += sizeof(s_kslot_free_head);
    __builtin_memcpy(dst + off, s_kslot_pool,
                     KSLOT_POOL_SIZE * sizeof(KSlotEntry));
}

void kslot_snapshot_restore(const uint8_t *src) {
    size_t off = 0;
    size_t back = kslot_backend::snapshot_bytes();
    if (back) {
        // Issue #263: backend framing is fixed-size; restore consumes it
        // unconditionally, mirroring capture.
        kslot_backend::snapshot_restore(src);
        off += back;
    }
    __builtin_memcpy(&s_kslot_bump, src + off, sizeof(s_kslot_bump));
    off += sizeof(s_kslot_bump);
    __builtin_memcpy(&s_kslot_list, src + off, sizeof(s_kslot_list));
    off += sizeof(s_kslot_list);
    __builtin_memcpy(&s_kslot_free_head, src + off, sizeof(s_kslot_free_head));
    off += sizeof(s_kslot_free_head);
    __builtin_memcpy(s_kslot_pool, src + off,
                     KSLOT_POOL_SIZE * sizeof(KSlotEntry));
}

// Issue #704 (P2): keep a live task's kstack slot alive across the restore.
// The restore just rewound the window PTEs, the bump pointer and the free
// list; a live AP task would lose its stack mapping (and its VA could be
// re-issued).  Expected-dead insurance for admittable shapes today (in-harness
// tasks use the HHDM fallback), see task.hpp for the trigger list.
bool kslot_quarantine(uint64_t slot_va, uint64_t slot_size,
                      uint64_t stack_phys, size_t stack_pages) noexcept {
    arch::IrqGuard _g{};
    if (slot_va == 0 || slot_va % arch::PAGE_SIZE != 0)
        return false;
    if (slot_va < CONFIG_KSTACK_WINDOW_BASE ||
        slot_va + slot_size >
            CONFIG_KSTACK_WINDOW_BASE + CONFIG_KSTACK_WINDOW_SIZE)
        return false;
    if (stack_phys == 0 || stack_pages == 0)
        return false;
    // Purge every overlapping entry from the free list (bounded by
    // KSLOT_POOL_SIZE): the slot is owned by the live task now.
    int32_t *link = &s_kslot_list;
    while (*link >= 0) {
        KSlotEntry &entry = s_kslot_pool[*link];
        bool overlaps =
            !(entry.va + entry.size <= slot_va || entry.va >= slot_va + slot_size);
        if (overlaps) {
            int32_t idx = *link;
            *link = entry.next;
            entry.next = s_kslot_free_head;
            s_kslot_free_head = idx;
        } else {
            link = &entry.next;
        }
    }
    if (s_kslot_bump < slot_va + slot_size)
        s_kslot_bump = slot_va + slot_size;
    // Re-map the stack pages; the guard page at the slot base stays unmapped.
    for (size_t i = 0; i < stack_pages; ++i)
        kslot_backend::map_window_page(slot_va + arch::PAGE_SIZE +
                                           i * arch::PAGE_SIZE,
                                       stack_phys + i * arch::PAGE_SIZE);
    return true;
}

// #434 P3: shared guard-fault predicate (arch-neutral, TCB-near).  The x86
// #PF block and the aa64 EL1 fault entry both funnel through this — the
// predicate IS the contract, never a per-arch copy.
bool is_stack_guard_fault(const TaskControlBlock &t,
                          uint64_t fault_va) noexcept {
    if (t.kstack_slot_va_ == 0) {
        return false;
    }
    return fault_va >= t.kstack_slot_va_ &&
           fault_va < t.kstack_slot_va_ + arch::PAGE_SIZE;
}

// ---------------------------------------------------------------------------
// Software sentinel canaries (v0.4.0 MP-3)
// ---------------------------------------------------------------------------
// Each user-visible segment (text/data/heap/stack) gets an 8-byte sentinel at
// its before/after boundary.  The canary_before/after TCB fields store the
// canary SLOT VAs; the expected value is derived from CANARY_MAGIC.  The
// kernel-stack canary lives at kernel_stack[0..8) (the base, normally
// untouched because stacks grow down from kernel_stack_top).

static uint64_t canary_expected(unsigned seg) {
    return TaskControlBlock::CANARY_MAGIC ^ (static_cast<uint64_t>(seg) + 1);
}

static constexpr uint64_t KERNEL_STACK_CANARY_MAGIC =
    TaskControlBlock::CANARY_MAGIC ^ 0x40ULL;

/// @brief Write an 8-byte canary value at @p va through @p pml4 (resolving
///        the frame via HHDM).  No-op when the page is not present.
void canary_write_at(uint64_t va, uint64_t value, uint64_t pml4) {
    if (!va)
        return;
    uint64_t phys = VMM::virt_to_phys_in_pml4(va, pml4);
    if (!phys)
        return;
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    __builtin_memcpy(reinterpret_cast<void *>(arch::HHDM_OFFSET + phys), &value,
                     8);
}

/// @brief Install the user-stack and initial-heap canaries for @p t
///        (call after the user stack + heap are mapped and program_break set).
void canary_install_user_segments(TaskControlBlock *t) {
    if (!t || !t->get_page_table())
        return;
    const uint64_t stk = TaskControlBlock::SEG_STACK;
    if (t->user_stack_size_ > 0) {
        t->canary_before[stk] = mem::STACK_VADDR + arch::PAGE_SIZE;
        t->canary_after[stk] =
            mem::STACK_VADDR + arch::PAGE_SIZE + t->user_stack_size_ - 8;
        canary_write_at(t->canary_before[stk], canary_expected(stk),
                        t->get_page_table());
        canary_write_at(t->canary_after[stk], canary_expected(stk),
                        t->get_page_table());
        t->canary_installed |= (1u << stk);
    }
    const uint64_t heap = TaskControlBlock::SEG_HEAP;
    if (t->program_break >= mem::HEAP_VADDR + arch::PAGE_SIZE) {
        t->canary_before[heap] = mem::HEAP_VADDR;
        t->canary_after[heap] = ((t->program_break + arch::PAGE_SIZE - 1) &
                                 ~(arch::PAGE_SIZE - 1)) -
                                8;
        canary_write_at(t->canary_before[heap], canary_expected(heap),
                        t->get_page_table());
        canary_write_at(t->canary_after[heap], canary_expected(heap),
                        t->get_page_table());
        t->canary_installed |= (1u << heap);
    }
}

/// @brief Install the kernel-stack canary at kernel_stack[0..8).
void canary_install_kernel_stack(TaskControlBlock *t) {
    if (!t || !t->kernel_stack)
        return;
    __builtin_memcpy(t->kernel_stack, &KERNEL_STACK_CANARY_MAGIC, 8);
    t->canary_installed |= (1u << TaskControlBlock::CANARY_SEGMENTS);
}

/// @brief Verify all installed user-segment canaries of @p t (pure reads).
/// @return true when intact; on mismatch sets @p bad_segment / @p bad_va.
bool canary_verify_user_segments(const TaskControlBlock *t,
                                 uint8_t &bad_segment, uint64_t &bad_va) {
    for (unsigned i = 0; i < TaskControlBlock::CANARY_SEGMENTS; ++i) {
        if (!(t->canary_installed & (1u << i)))
            continue;
        const uint64_t expected = canary_expected(i);
        const uint64_t vas[2] = {t->canary_before[i], t->canary_after[i]};
        for (int k = 0; k < 2; ++k) {
            if (!vas[k])
                continue;
            uint64_t phys = VMM::virt_to_phys_in_pml4(vas[k], t->get_page_table());
            if (!phys) {
                bad_segment = static_cast<uint8_t>(i);
                bad_va = vas[k];
                return false;
            }
            uint64_t live = 0;
            // NOLINTNEXTLINE(performance-no-int-to-ptr)
            __builtin_memcpy(
                &live, reinterpret_cast<const void *>(arch::HHDM_OFFSET + phys),
                8);
            if (live != expected) {
                bad_segment = static_cast<uint8_t>(i);
                bad_va = vas[k];
                return false;
            }
        }
    }
    return true;
}

/// @brief Verify the kernel-stack canary of @p t (pure read).
bool canary_verify_kernel_stack(const TaskControlBlock *t) {
    if (!t || !t->kernel_stack ||
        !(t->canary_installed & (1u << TaskControlBlock::CANARY_SEGMENTS)))
        return true;
    uint64_t live = 0;
    __builtin_memcpy(&live, t->kernel_stack, 8);
    return live == KERNEL_STACK_CANARY_MAGIC;
}

/// @brief Creates a new kernel-space TaskControlBlock.
/// Allocates a TCB from MemPool, sets up a kernel stack with an
/// architecture-specific initial register frame, and returns it.
/// @param entry  Kernel function pointer to execute.
/// @param priority  Initial scheduling priority.
/// @param period_ticks  Period for rate-monotonic scheduling.
/// @return  Pointer to the new TCB, or nullptr on OOM.
// NOLINTBEGIN(bugprone-easily-swappable-parameters)
//
// TCB size pin lives in task.hpp (kMemPoolMaxBlockSize); do not duplicate literals here.
void TaskControlBlock::install_page_table(uint64_t pml4) noexcept {
    // Issue #377: install-onto-live orphans the factory PML4 (+1 PMM,
    // the #371 shape) — fail loudly instead of leaking silently.
    ENSURE(page_table_ == 0);
    ENSURE(pml4 != 0);
    page_table_ = pml4;
}

void TaskControlBlock::swap_page_table(uint64_t new_pml4) noexcept {
    // Issue #377: exec-style swap of a live table (the caller frees the
    // old root; exec frees after the swap).  Zero-to-zero or zero-new
    // is a contract violation, not a teardown.
    ENSURE(page_table_ != 0);
    ENSURE(new_pml4 != 0);
    page_table_ = new_pml4;
}

void TaskControlBlock::clear_page_table() noexcept {
    // Issue #377: teardown clear — the caller freed the table (cleanup,
    // elf error paths).  Unconditional: clearing an already-zero slot
    // on fresh TCBs is a no-op.
    page_table_ = 0;
}

#if defined(CONFIG_ARCH_X86_64)
// Forward declaration (defined beside complete_teardown): frees the
// private stack PDPT + PD/PT pages; used by release_root_pages below.
static void free_stack_pdpt(uint64_t pdpt_phys) noexcept;
#endif

TaskControlBlock *TaskControlBlock::create_carved(TaskControlBlock &parent,
                                                  uint64_t region_phys) noexcept {
    // Issue #564, F11 Stage C: TCB adoption over a carved region.  The
    // region cap is pinned by the caller (CarveBinding); this adopts the
    // C++ object view over it (memset-then-fields — never ctor-built, so
    // the TCB block address IS the carved region identity and the new
    // discriminator fields are explicit here, matching the four memset
    // birth sites).
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *tcb =
        reinterpret_cast<TaskControlBlock *>(arch::HHDM_OFFSET + region_phys);
    memset(tcb, 0, sizeof(TaskControlBlock));

    TCB_WRITE(tcb, magic, TCB_MAGIC);
    TCB_WRITE(tcb, id, Scheduler::alloc_id());
    // INV-CARVE-5: the carved birth site takes its generation from
    // next_task_generation() before the child is reachable (INV-PROC-13
    // extended to every birth site).
    tcb->generation = next_task_generation();
    tcb->tcb_storage_ = TcbStorage::CARVED;
    tcb->vspace_kind_ = VspaceKind::CARVED;
    tcb->iopb_slot_ = TaskControlBlock::IOPB_SLOT_NONE;
    // Issue #41: watchdog disarmed, never-armed generation (see create).
    tcb->wdog_armed = false;
    tcb->wdog_period_ticks = 0;
    tcb->wdog_last_kick_tick = 0;
    tcb->wdog_expiry_tick = 0;
    tcb->wdog_gen = 0;
    // F4 admin latch (issue #557, INV-ADM-6): a carved child never
    // inherits a park — transient, zero at every memset site.
    tcb->admin_parked = false;
    tcb->admin_wake_pending = false;
    tcb->admin_stop_requested = false;
    tcb->admin_prev_state =
        static_cast<uint8_t>(AdminPrevState::BLOCKED);
    tcb->admin_suspend_tick = 0;
    tcb->admin_deadline_ticks = 0;
    tcb->admin_wdog_expiry_tick = 0;
    __builtin_memcpy(tcb->name, parent.name, CONFIG_TASK_NAME_LEN);
    tcb->parent_id = parent.id;
    TCB_WRITE(tcb, state, TaskState::READY);
    tcb->priority = parent.priority;
    tcb->base_priority = parent.base_priority;
    tcb->cpu_affinity = parent.cpu_affinity; // issue #25 C1: inherit mask
    tcb->tls_base_ = parent.tls_base_; // issue #74: clone inherits TLS base
    // v0.4.0 MP-1: the user flag is authoritative (every task owns a
    // private kernel-half PML4).  A carved child of a user parent is a
    // user task; the composer asserts the parent side of this.
    tcb->is_user_ = parent.is_user_;
    // Issue #312: a child forked from a USER parent is best-effort/
    // aperiodic — it must not inherit the parent's periodic window.
    // runelf stamps the parent period_ticks 100 with no WCET, so an
    // implicit-100% periodic child would be rejected by the Liu-Leyland
    // admission gate (1.0 + 1.0 = 2.0 > bound(2) = 0.828).  A child
    // forked from a KERNEL parent inherits as today.  deadline_ticks == 0
    // makes the child admission-exempt (admission_exempted, I-4).
    const bool is_user_parent = parent.is_user_;
    tcb->period_ticks = is_user_parent ? 0 : parent.period_ticks;
    tcb->deadline_ticks = is_user_parent ? 0 : parent.deadline_ticks;
    tcb->executed_ticks = 0;
    tcb->exec_ns_total = 0;
    tcb->exec_period_ns = 0;
    tcb->exec_window_start_tick = arch::Timer::ticks(); // issue #331 fresh
    tcb->exec_stamp_ns = 0;
    tcb->sched_policy = SchedPolicy::AUTO; // issue #19 (starts AUTO)
    tcb->edf_exempt = false;               // no policy inheritance
    tcb->wcet_observed_ns = 0;          // issue #283: fresh observed max
    tcb->mem_alloc_ops_ = 0;               // issue #284: fresh counters
    tcb->mem_free_ops_ = 0;
    tcb->mem_prev_outstanding_ = 0;
    tcb->mem_prev_used_ = 0;
    tcb->mem_leak_streak_ = 0;
    tcb->edf_next_ = nullptr;
    tcb->edf_prev_ = nullptr;
    tcb->in_edf_queue_ = false;
    tcb->ready_deferred_ = false;
    tcb->remaining_ticks = is_user_parent ? 0 : parent.remaining_ticks;
    tcb->exit_code = 0;
    tcb->waiting_child_pid = 0;
    tcb->waiting_child_status = nullptr;
    tcb->user_data = parent.user_data;
    tcb->program_break = parent.program_break;
    tcb->program_break_start = parent.program_break_start;

    tcb->blocked_next = nullptr;
    tcb->blocked_prev = nullptr;

    // Process hierarchy: add child to parent
    tcb->first_child = nullptr;
    tcb->next_sibling = nullptr;
    tcb->prev_sibling = nullptr;
    tcb->num_children = 0;
    parent.add_child(tcb);

    // Per-task IPC objects (child gets fresh empty queues — embedded in
    // TCB).  The FPU state copy, register frame, fd/cwd inheritance and
    // canaries are the composer's (proc_fork_carve.cpp) — the region is
    // adopted here, the content arrives there.
    tcb->msg_queue.init();
    tcb->msg_queue.owner = tcb;
    kernel::test::ResourceTracker::instance().track_msg_queue_add();

    tcb->notify.init();
    kernel::test::ResourceTracker::instance().track_notify_add();

    tcb->event_group.init();
    kernel::test::ResourceTracker::instance().track_event_group_add();
    // Issue #542: the birth add lives here. Pairs with the remove in
    // complete_teardown.
    kernel::test::ResourceTracker::instance().track_task_add();

    // Buffer pool starts empty — buffers are NOT inherited on fork
    tcb->buf_list_head = -1;

    // Issue #578/#556: same membership rule as init_task_common (clone does not
    // route through it).  Never inherit the parent's marker: membership is
    // creation-time state, and the parent may outlive the armed window.
    tcb->park_test_member = kernel::test::seam_mark_on_create() &&
                            Scheduler::is_test_active();
    sched_context_birth_copy(parent, *tcb);

    return tcb;
}

void TaskControlBlock::install_carved_root(uint64_t root_phys,
                                           uint16_t pcid) noexcept {
    // Issue #564, F11 Stage C activation (INV-CARVE-6): install the
    // carved root + context ID on an unpublished TCB.  ENSUREs the slot
    // is empty (same #371 orphan discipline as install_page_table).  No
    // register write, no flush — the scheduler publishes the root at the
    // target's first dispatch and the root was never live.
    ENSURE(page_table_ == 0);
    ENSURE(root_phys != 0);
    page_table_ = root_phys;
    pcid_ = pcid;
    vspace_kind_ = VspaceKind::CARVED;
}

void TaskControlBlock::release_address_space() noexcept {
    // Issue #564, F11 Stage C: the ONE address-space releaser.  The
    // thread-group arm in complete_teardown is untouched (carved tasks
    // are never group members — the bare-104 gate refuses shared roots).
    const uint64_t root = page_table_;
    if (root == 0)
        return;
    release_root_pages(root);
    // Issue #352 + #390: release the context ID AFTER the cross-CPU
    // purge (free_user_pages / the deactivate shootdown fan out via
    // tlb_shootdown(0,0,true)).  Releasing first lets the ID be reissued
    // while a remote CPU still holds entries tagged with it (stale-tag
    // reuse). Keyed on the live TCB, never after free; 0 is a no-op.
    // Arch-neutral.
    arch::context_id_free(pcid_);
    pcid_ = 0;
    clear_page_table();
}

void TaskControlBlock::release_replaced_root(uint64_t old_root) noexcept {
    // Issue #564, F11 Stage C exec path: the current root is already the
    // new table (swap_page_table ran before switch_address_space, the
    // #524 order), so only the old root's pages are reclaimed — the
    // context ID survives exec (tlb_purge_context already ran) and the
    // slot keeps naming the new table.
    if (old_root == 0 || old_root == VMM::get_kernel_pml4() ||
        old_root == page_table_)
        return;
    release_root_pages(old_root);
}

void TaskControlBlock::release_root_pages(uint64_t root) noexcept {
    // Shared page-level worker for both releasers: kind-branched, never
    // touches pcid_ or the page_table_ slot (the caller's window).
    if (vspace_kind_ == VspaceKind::CARVED) {
        // Cap-owned root: drop the registry links WITHOUT zeroing (the
        // pages belong to pinned carved caps), drain the foreign frames,
        // clear the activation flag with a full shootdown.  The caps own
        // the pages — nothing here frees.
        cap::VSpaceMap::invalidate_vspace_links_only(root);
        cap::ForeignFrameMap::drain_vspace(root);
        cap::CarveBinding::deactivate(id, generation);
        return;
    }
    // CLONE arm: today's sequence, statement-identical (free_user_pages
    // fans out the cross-CPU purge before the caller frees the ID).
    VMM::free_user_pages(root);
    PMM::free_page(root);
#if defined(CONFIG_ARCH_X86_64)
    if (stack_pdpt_phys_) {
        free_stack_pdpt(stack_pdpt_phys_);
        stack_pdpt_phys_ = 0;
    }
#endif // CONFIG_ARCH_X86_64
}

void TaskControlBlock::provision_kstack(TaskControlBlock *tcb,
                                        uint64_t kstack_phys,
                                        size_t stack_size) noexcept {
    // #434 P2: single funnel for ELF birth sites (mirrors create_user —
    // same slot formula, same backend map, same HHDM fallback).
    // Arch-neutral: all table mechanics live in the backend (C3).
    // Restricted to ELF use; task.cpp birth sites keep their form.
    size_t stack_pages = (stack_size + arch::PAGE_SIZE - 1) / arch::PAGE_SIZE;
    uint64_t slot_va = alloc_kslot(stack_size);
    if (slot_va) {
        tcb->kstack_slot_va_ = slot_va;
        tcb->kstack_slot_size_ = ((stack_size + 4095) / 4096) * 4096 + 4096;
        uint64_t kstack_va = slot_va + 4096;
        for (size_t i = 0; i < stack_pages; ++i)
            kslot_backend::map_window_page(
                kstack_va + i * arch::PAGE_SIZE,
                kstack_phys + i * arch::PAGE_SIZE);
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        tcb->kernel_stack = reinterpret_cast<uint8_t *>(kstack_va);
        tcb->kernel_stack_top = kstack_va + stack_size;
        return;
    }
    tcb->kstack_slot_va_ = 0;
    tcb->kstack_slot_size_ = 0;
    uint64_t kstack_virt = arch::HHDM_OFFSET + kstack_phys;
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    tcb->kernel_stack = reinterpret_cast<uint8_t *>(kstack_virt);
    tcb->kernel_stack_top = kstack_virt + stack_size;
}

TaskControlBlock *TaskControlBlock::create(void (*entry)(), uint64_t priority,
                                           uint64_t period_ticks)
// NOLINTEND(bugprone-easily-swappable-parameters)
{
#if defined(CONFIG_DEBUG)
    Logger::raw_write("[TCB] create pool8=");
    Logger::print_dec(MemPool::pool_free_count(8));
    Logger::raw_write(" tcnt=");
    Logger::print_dec(Scheduler::task_count());
    // #678: sizeof evidence against the MemPool class ceiling.
    Logger::raw_write(" tsz=");
    Logger::print_dec(sizeof(TaskControlBlock));
    Logger::raw_write("\n");
#endif
    auto *tcb = static_cast<TaskControlBlock *>(
        MemPool::alloc(sizeof(TaskControlBlock)));
    if (!tcb) {
        Logger::raw_write("TCB::create OOM pool8=");
        Logger::print_dec(MemPool::pool_free_count(8));
        Logger::raw_write("/8 tcnt=");
        Logger::print_dec(Scheduler::task_count());
        Logger::raw_write("\n");
        return nullptr;
    }

#ifdef CONFIG_DEBUG
    // BUGS.md#019/#020 detector: see debug_check_tcb_reuse() above.
    debug_check_tcb_reuse(tcb);
#endif

    memset(tcb, 0, sizeof(TaskControlBlock));
    kernel::task_step(kernel::TaskCreateSteps::Alloc); // issue #347 Slice C

    TCB_WRITE(tcb, magic, TCB_MAGIC);
    TCB_WRITE(tcb, id, Scheduler::alloc_id());
    tcb->iopb_slot_ = TaskControlBlock::IOPB_SLOT_NONE;
    tcb->tls_base_ = 0; // issue #74: no TLS until TLS_SET
    // Issue #41: watchdog disarmed, never-armed generation (all-zero
    // already skips the scan; explicit per the TCB-memset discipline).
    tcb->wdog_armed = false;
    tcb->wdog_period_ticks = 0;
    tcb->wdog_last_kick_tick = 0;
    tcb->wdog_expiry_tick = 0;
    tcb->wdog_gen = 0;
    // F4 admin latch (issue #557, INV-ADM-6): transient, zero at every
    // memset site; explicit per the TCB-memset discipline.
    tcb->admin_parked = false;
    tcb->admin_wake_pending = false;
    tcb->admin_stop_requested = false;
    tcb->admin_prev_state =
        static_cast<uint8_t>(AdminPrevState::BLOCKED);
    tcb->admin_suspend_tick = 0;
    tcb->admin_deadline_ticks = 0;
    tcb->admin_wdog_expiry_tick = 0;
    {
        char buf[CONFIG_TASK_NAME_LEN];
        size_t pos = 0;
        uint64_t n = tcb->id;
        buf[pos++] = 't';
        buf[pos++] = 'a';
        buf[pos++] = 's';
        buf[pos++] = 'k';
        buf[pos++] = '_';
        char rev[8];
        size_t rp = 0;
        do {
            rev[rp++] = static_cast<char>('0' + (n % 10));
            n /= 10;
        } while (n);
        while (rp > 0 && pos < CONFIG_TASK_NAME_LEN - 1)
            buf[pos++] = rev[--rp];
        buf[pos] = '\0';
        __builtin_memcpy(tcb->name, buf, pos + 1);
    }
    TCB_WRITE(tcb, state, TaskState::READY);
    tcb->priority = priority;
    tcb->base_priority = priority;
    tcb->cpu_affinity = 1; // issue #25 C1: default CPU0 (create() memsets;
                           // the ctor default member init never runs)
    tcb->period_ticks = period_ticks;
    tcb->deadline_ticks = arch::Timer::ticks() + period_ticks;
    tcb->deadline_missed = false;
    tcb->deadline_miss_count = 0;
    tcb->executed_ticks = 0;
    tcb->exec_ns_total = 0;
    tcb->exec_period_ns = 0;
    tcb->exec_window_start_tick = arch::Timer::ticks(); // issue #331
    tcb->exec_stamp_ns = 0;
    tcb->sched_policy = SchedPolicy::AUTO; // issue #19: memset already zero
    tcb->edf_exempt = false;               // (AUTO=0); explicit for clarity
    tcb->edf_next_ = nullptr;
    tcb->edf_prev_ = nullptr;
    tcb->in_edf_queue_ = false;
    tcb->ready_deferred_ = false;
    tcb->remaining_ticks = period_ticks;
    tcb->wcet_ticks = 0;
    tcb->wcet_overrun_fired = false;
    tcb->wcet_observed_ns = 0; // issue #283: memset already zero;
                                  // explicit per the TCB-memset discipline
    tcb->memory_budget_pages_ = 0;
    tcb->memory_used_pages_ = 0;
    tcb->mem_alloc_ops_ = 0; // issue #284 (see task.hpp; memset covers)
    tcb->mem_free_ops_ = 0;
    tcb->mem_prev_outstanding_ = 0;
    tcb->mem_prev_used_ = 0;
    tcb->mem_leak_streak_ = 0;
    init_task_common(*tcb);
    kernel::task_step(kernel::TaskCreateSteps::ZeroInit); // issue #347 Slice C

    uint64_t stack_size = stack_size_for_priority(priority);
    // Tier-sized (INV-BUD-9): the teardown credit is derived from
    // kernel_stack_top - kernel_stack, which equals THIS size; do not
    // re-introduce a STACK_SIZE fallback.
    size_t stack_pages = (stack_size + 4095) / arch::PAGE_SIZE;
#if CONFIG_MEMORY_BUDGET
    if (!Scheduler::reserve_memory_pages(stack_pages)) {
        Logger::warn("TCB::create: budget OOM for %zu-page stack", stack_pages);
        // Issue #234: creation-time OOM enters the ring.
        log::dmesg_push_sev(log::ErrorSubsystem::TASK,
                            log::kDmesgBase_TASK + 1, log::LogSeverity::ERROR,
                            "TCB stack budget OOM", stack_pages);
        TaskControlBlock::destroy(tcb);
        return nullptr;
    }
#endif
    uint64_t stack_phys = PMM::alloc_contiguous(stack_pages);
    if (!stack_phys) {
        Logger::warn("TCB::create: PMM OOM for %zu-page stack", stack_pages);
        // Issue #234: creation-time OOM enters the ring.
        log::dmesg_push_sev(log::ErrorSubsystem::TASK,
                            log::kDmesgBase_TASK + 1, log::LogSeverity::ERROR,
                            "TCB stack PMM OOM", stack_pages);
#if CONFIG_MEMORY_BUDGET
        Scheduler::release_memory_pages(stack_pages);
#endif
        TaskControlBlock::destroy(tcb);
        return nullptr;
    }

    tcb->stack_phys_ = stack_phys;
    kernel::task_step(kernel::TaskCreateSteps::StackAlloc); // issue #347 Slice C
    // ------------------------------------------------------------------
    // Kernel-stack guard page discipline (ASIL-D requirement)
    // ------------------------------------------------------------------
    // All kernel stacks MUST have an unmapped guard page below them so
    // stack overflow traps deterministically instead of corrupting adjacent
    // kernel data.  The pre-allocated kslot window provides this via
    // alloc_kslot() — each slot reserves one unmapped page at the base.
    //
    // However, the kslot bookkeeping (free list, bump allocator) is NOT
    // rewound by snapshot_restore() (only MemPool/PMM snapshots are).
    // Test cycles repeatedly create and destroy tasks; without the guard
    // below, each test iteration would leak kslot slots, eventually
    // exhausting the window.
    //
    // RATIONALE for the test-active exemption:
    //   - Kernel tasks created during tests (via create()) are short-lived
    //     and bounded by CONFIG_MAX_TASKS (64).  Their stacks use HHDM
    //     direct mapping — no guard page, but the bounded number and the
    //     test framework's full cleanup (snapshot_restore rewinds all
    //     task memory) guarantee no overflow can persist across tests.
    //   - User tasks (daemons: vfsd, iocd, test ELF loads) ALWAYS route
    //     through kslot via create_user()/clone() — they persist across
    //     snapshot_restore and NEED the guard page for production safety.
    //   - Production (is_test_active() == false): every kernel task uses
    //     kslot, fulfilling the ASIL-D guard-page invariant.
    //
    // This dual-path design is certified-safe because the test environment
    // provides equivalent fault containment (complete memory rewind),
    // while production builds never take the HHDM fallback.
    // #434 P1: arch-neutral — backend wire failure (e.g. rv64 stub) takes
    // the documented exhaustion-0 path; no arch guard in callers (C3).
    // ------------------------------------------------------------------
    if (!Scheduler::in_test_harness()) {
        uint64_t slot_va = alloc_kslot(stack_size);
        if (slot_va) {
            tcb->kstack_slot_va_ = slot_va;
            tcb->kstack_slot_size_ = ((stack_size + 4095) / 4096) * 4096 + 4096;
            uint64_t kstack_va = slot_va + 4096;
            for (size_t i = 0; i < stack_pages; ++i)
                kslot_backend::map_window_page(
                    kstack_va + i * arch::PAGE_SIZE,
                    stack_phys + i * arch::PAGE_SIZE);
            // NOLINTNEXTLINE(performance-no-int-to-ptr)
            TCB_WRITE(tcb, kernel_stack,
                      reinterpret_cast<uint8_t *>(kstack_va));
            tcb->kernel_stack_top = kstack_va + stack_size;
            goto done_stack;
        }
    }
    tcb->kstack_slot_va_ = 0;
    tcb->kstack_slot_size_ = 0;
    {
        uint64_t stack_virt = arch::HHDM_OFFSET + stack_phys;
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        TCB_WRITE(tcb, kernel_stack, reinterpret_cast<uint8_t *>(stack_virt));
        tcb->kernel_stack_top = stack_virt + stack_size;
    }
done_stack:

    // v0.4.0 MP-1.2: every kernel task gets a private kernel-half PML4.
    // clone_kernel_pml4() zeroes the user entries (0..255) and copies the
    // kernel entries (>= PML4_KERNEL_START — kernel text/data/bss, HHDM, and
    // the shared kslot window) by value from the boot kernel PML4.  The kslot
    // window PD/PT pages are boot-shared (see docs/specs/memory.md §7.1) —
    // per-task private kstack tables are NOT allocated.
    tcb->install_page_table(VMM::clone_kernel_pml4());
    if (tcb->get_page_table() == 0) {
        ASSERT(errors::TaskError::TASK_ERR_PML4_CLONE);
        TaskControlBlock::destroy(tcb);
        return nullptr;
    }
    kernel::task_step(kernel::TaskCreateSteps::Pml4Clone); // issue #347 Slice C

    // PMM does not zero freed pages (it poison-fills them, e.g. with 0x0b),
    // so a stack allocated from recycled memory can retain stale poison in
    // the region below the initial frame.  Zero the entire stack up front so
    // every slot the task may reach — including deep call-chain return
    // addresses — starts from a known state instead of tripping a fault on a
    // leftover 0x0b return address.
    __builtin_memset(tcb->kernel_stack, 0, stack_size);

    // v0.4.0 MP-3: arm the kernel-stack canary at the stack base.
    canary_install_kernel_stack(tcb);

#if defined(CONFIG_ARCH_X86_64)
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    uint64_t *stack = reinterpret_cast<uint64_t *>(tcb->kernel_stack_top);

    *--stack = arch::SEG_KERNEL_DATA;
    *--stack = tcb->kernel_stack_top;

    *--stack = arch::RFLAGS_DEFAULT;
    *--stack = arch::SEG_KERNEL_CODE;
    *--stack = reinterpret_cast<uint64_t>(_task_trampoline);

    *--stack = 0;
    *--stack = 0;

    // Register save frame matching isr_common push order
    *--stack = 0;                                 // r15
    *--stack = 0;                                 // r14
    *--stack = 0;                                 // r13
    *--stack = 0;                                 // r12
    *--stack = 0;                                 // r11
    *--stack = 0;                                 // r10
    *--stack = 0;                                 // r9
    *--stack = 0;                                 // r8
    *--stack = 0;                                 // rbp
    *--stack = reinterpret_cast<uint64_t>(entry); // rdi = entry (SysV ABI arg1)
    *--stack = 0;                                 // rsi
    *--stack = 0;                                 // rdx
    *--stack = 0;                                 // rcx
    *--stack = 0;                                 // rbx
    *--stack = 0;                                 // rax

    tcb->context.rsp = reinterpret_cast<uint64_t>(stack);
    kernel::debug::record_task_entry(reinterpret_cast<uint64_t>(entry),
                                     reinterpret_cast<uint64_t>(tcb));
#elif defined(CONFIG_ARCH_AARCH64)
    uint64_t *stack = reinterpret_cast<uint64_t *>(tcb->kernel_stack_top);
    *--stack = 0;     // padding
    *--stack = 0;     // padding
    *--stack = 0x345; // SPSR_EL1: EL1h, DAIF with I=0 (IRQs enabled) so
                      // voluntary reschedule()s are applied by the next
                      // timer tick (x86 kernel tasks run with IF=1).
                      // 0x3C5 (all masked) would leave a blocking kernel
                      // task spinning forever on aarch64.
    *--stack = reinterpret_cast<uint64_t>(_task_trampoline); // ELR_EL1
    *--stack = 0; // SP_EL0 (unused for kernel task)
    for (int i = 0; i < 30; ++i)
        *--stack = 0; // X1-X30 (x30=0: trampoline catches the return)
    *--stack = reinterpret_cast<uint64_t>(entry); // X0 = entry arg
    tcb->context.sp_el0 = reinterpret_cast<uint64_t>(stack);
#elif defined(CONFIG_ARCH_RISCV64)
    // Build trap frame matching syscall_entry.S save area layout.
    // Offsets (in qwords): [0]=RA, [1]=SP, [9]=A0, [13]=A4 (regs ptr),
    //   [31]=SEPC, [32]=SSTATUS. SAVE_SIZE = 37 qwords (296 bytes).
    uint64_t *stack = reinterpret_cast<uint64_t *>(tcb->kernel_stack_top);
    stack -= 37;
    __builtin_memset(stack, 0, 37 * 8);
    stack[31] = reinterpret_cast<uint64_t>(_task_trampoline); // SEPC
    stack[9] = reinterpret_cast<uint64_t>(entry); // A0 = entry arg
    // SSTATUS bits (issue #348-C): SPIE=1 (prior interrupt enable),
    // SPP=1 (trap returns to S-mode).
    constexpr uint64_t SSTATUS_SPIE = 1ULL << 5;
    constexpr uint64_t SSTATUS_SPP = 1ULL << 8;
    stack[32] = SSTATUS_SPIE | SSTATUS_SPP;
    tcb->context.sp = reinterpret_cast<uint64_t>(stack);
#endif

    sched_context_birth_note(
        *tcb, task::TaskBirthKind::KERNEL,
        reinterpret_cast<uint64_t>(entry), 0, 0, 0, false);
    kernel::task_step(kernel::TaskCreateSteps::FrameBuild); // issue #347 Slice C
    return tcb;
}

/// @brief Creates a new user-space TaskControlBlock.
/// Allocates a TCB, kernel stack, user stack, and a cloned PML4 page table.
/// The initial register frame targets user-mode execution.
/// @param entry  User-space entry point address.  A kernel-half value is
///               treated as a dispatch placeholder and replaced with the
///               yield stub (issue #533); a real user VA is executed as-is.
/// @param priority  Initial scheduling priority.
/// @param period_ticks  Period for rate-monotonic scheduling.
/// @param user_stack_size  Size of the user stack in bytes.
/// @return  Pointer to the new TCB, or nullptr on OOM.
// NOLINTBEGIN(bugprone-easily-swappable-parameters)
TaskControlBlock *
TaskControlBlock::create_user(void (*entry)(), uint64_t priority,
                              uint64_t period_ticks, size_t user_stack_size)
// NOLINTEND(bugprone-easily-swappable-parameters)
{
    auto *tcb = static_cast<TaskControlBlock *>(
        MemPool::alloc(sizeof(TaskControlBlock)));
    if (!tcb)
        return nullptr;
#ifdef CONFIG_DEBUG
    // BUGS.md#019/#020 detector: create_user previously lacked this check
    // (create() had it); the buffer_pool_* tests reproduce the UAF via this
    // path.
    debug_check_tcb_reuse(tcb);
#endif
    memset(tcb, 0, sizeof(TaskControlBlock));

    TCB_WRITE(tcb, magic, TCB_MAGIC);
    TCB_WRITE(tcb, id, Scheduler::alloc_id());
    tcb->iopb_slot_ = TaskControlBlock::IOPB_SLOT_NONE;
    tcb->tls_base_ = 0; // issue #74: no TLS until TLS_SET
    // Issue #41: watchdog disarmed, never-armed generation (see create).
    tcb->wdog_armed = false;
    tcb->wdog_period_ticks = 0;
    tcb->wdog_last_kick_tick = 0;
    tcb->wdog_expiry_tick = 0;
    tcb->wdog_gen = 0;
    // F4 admin latch (issue #557, INV-ADM-6): transient, zero at every
    // memset site; explicit per the TCB-memset discipline.
    tcb->admin_parked = false;
    tcb->admin_wake_pending = false;
    tcb->admin_stop_requested = false;
    tcb->admin_prev_state =
        static_cast<uint8_t>(AdminPrevState::BLOCKED);
    tcb->admin_suspend_tick = 0;
    tcb->admin_deadline_ticks = 0;
    tcb->admin_wdog_expiry_tick = 0;
    TCB_WRITE(tcb, state, TaskState::READY);
    tcb->priority = priority;
    tcb->base_priority = priority;
    tcb->cpu_affinity = 1; // issue #25 C1: default CPU0 (create() memsets;
                           // the ctor default member init never runs)
    tcb->period_ticks = period_ticks;
    tcb->deadline_ticks = arch::Timer::ticks() + period_ticks;
    tcb->deadline_missed = false;
    tcb->deadline_miss_count = 0;
    tcb->executed_ticks = 0;
    tcb->exec_ns_total = 0;
    tcb->exec_period_ns = 0;
    tcb->exec_window_start_tick = arch::Timer::ticks(); // issue #331
    tcb->exec_stamp_ns = 0;
    tcb->sched_policy = SchedPolicy::AUTO; // issue #19 (AUTO=0; explicit)
    tcb->edf_exempt = false;
    tcb->edf_next_ = nullptr;
    tcb->edf_prev_ = nullptr;
    tcb->in_edf_queue_ = false;
    tcb->ready_deferred_ = false;
    tcb->remaining_ticks = period_ticks;
    tcb->memory_budget_pages_ = 0;
    tcb->memory_used_pages_ = 0;
    tcb->mem_alloc_ops_ = 0; // issue #284 (see create)
    tcb->mem_free_ops_ = 0;
    tcb->mem_prev_outstanding_ = 0;
    tcb->mem_prev_used_ = 0;
    tcb->mem_leak_streak_ = 0;
    tcb->wcet_ticks = 0;
    tcb->wcet_overrun_fired = false;
    tcb->wcet_observed_ns = 0; // issue #283 (see create)
    init_task_common(*tcb);

    size_t kernel_stack_pages = (STACK_SIZE + 4095) / arch::PAGE_SIZE;
#if CONFIG_MEMORY_BUDGET
    // Issue #659: reserve the kernel-stack budget before the PMM alloc,
    // symmetric to create()/clone(). cleanup() unconditionally releases
    // on stack_phys_, so a missing reserve inflates the budget.
    if (!Scheduler::reserve_memory_pages(kernel_stack_pages)) {
        Logger::warn("TCB::create_user: budget OOM for %zu-page stack",
                     kernel_stack_pages);
        log::dmesg_push_sev(log::ErrorSubsystem::TASK,
                            log::kDmesgBase_TASK + 1, log::LogSeverity::ERROR,
                            "TCB stack budget OOM", kernel_stack_pages);
        TaskControlBlock::destroy(tcb);
        return nullptr;
    }
#endif
    uint64_t kstack_phys = PMM::alloc_contiguous(kernel_stack_pages);
    if (!kstack_phys) {
        ASSERT(errors::TaskError::TASK_ERR_STACK_ALLOC);
#if CONFIG_MEMORY_BUDGET
        Scheduler::release_memory_pages(kernel_stack_pages);
#endif
        TaskControlBlock::destroy(tcb);
        return nullptr;
    }
    // INV-BUD-1 (#659): cleanup() releases exactly these pages.
    tcb->stack_phys_ = kstack_phys;
    uint64_t slot_va = alloc_kslot(STACK_SIZE);
    if (slot_va) {
        tcb->kstack_slot_va_ = slot_va;
        tcb->kstack_slot_size_ = ((STACK_SIZE + 4095) / 4096) * 4096 + 4096;
        uint64_t kstack_va = slot_va + 4096;
        for (size_t i = 0; i < kernel_stack_pages; ++i)
            kslot_backend::map_window_page(kstack_va + i * arch::PAGE_SIZE,
                                           kstack_phys + i * arch::PAGE_SIZE);
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        tcb->kernel_stack = reinterpret_cast<uint8_t *>(kstack_va);
        tcb->kernel_stack_top = kstack_va + STACK_SIZE;
    } else {
        tcb->kstack_slot_va_ = 0;
        tcb->kstack_slot_size_ = 0;
        uint64_t kstack_virt = arch::HHDM_OFFSET + kstack_phys;
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        tcb->kernel_stack = reinterpret_cast<uint8_t *>(kstack_virt);
        tcb->kernel_stack_top = kstack_virt + STACK_SIZE;
    }

    size_t user_stack_pages = (user_stack_size + 4095) / arch::PAGE_SIZE;
    uint64_t ustack_phys = PMM::alloc_user_contiguous(user_stack_pages);
    if (!ustack_phys) {
        ASSERT(errors::TaskError::TASK_ERR_USTACK_ALLOC);
        TaskControlBlock::destroy(tcb);
        return nullptr;
    }

    uint64_t pml4 = VMM::clone_kernel_pml4();
    if (!pml4) {
        ASSERT(errors::TaskError::TASK_ERR_PML4_CLONE);
        size_t pages = (user_stack_size + 4095) / arch::PAGE_SIZE;
        for (size_t i = 0; i < pages; ++i)
            PMM::free_page(ustack_phys + i * arch::PAGE_SIZE);
        TaskControlBlock::destroy(tcb);
        return nullptr;
    }
    tcb->install_page_table(pml4);
    tcb->is_user_ = true;
// Issue #352: eager context-ID assignment at birth (0 when unsupported).
// Publish-time lazy assignment remains as backstop for paths that
// install user PML4s without passing here.  Arch-neutral: x86_64
// delegates to pcid_alloc, aarch64/riscv64 to asid_alloc.
    tcb->pcid_ = arch::context_id_alloc();

    // Guard page: leave first page unmapped, start mapping at +arch::PAGE_SIZE
    uint64_t user_stack_virt = mem::STACK_VADDR + arch::PAGE_SIZE;
    for (size_t i = 0; i < user_stack_pages; ++i) {
        // Issue #325-D: user stacks are data (never executable).
        VMM::map_page_in_pml4(user_stack_virt + i * arch::PAGE_SIZE,
                              ustack_phys + i * arch::PAGE_SIZE, true, false,
                              pml4);
    }

    tcb->user_stack_ = ustack_phys;
    tcb->user_stack_size_ = user_stack_size;
    uint64_t user_rsp = user_stack_virt + user_stack_size;

    // v0.4.0 MP-3: kernel-stack canary + user-stack canaries.
    canary_install_kernel_stack(tcb);
    canary_install_user_segments(tcb);

#if defined(CONFIG_ARCH_X86_64)
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    uint64_t *stack = reinterpret_cast<uint64_t *>(tcb->kernel_stack_top);
    *--stack = arch::SEG_USER_DATA;
    *--stack = user_rsp;
    *--stack = arch::RFLAGS_DEFAULT;
    *--stack = arch::SEG_USER_CODE;
    *--stack = reinterpret_cast<uint64_t>(entry);
    *--stack = 0;
    *--stack = 0;
    // Register save frame matching isr_common push order
    *--stack = 0;                                 // r15
    *--stack = 0;                                 // r14
    *--stack = 0;                                 // r13
    *--stack = 0;                                 // r12
    *--stack = 0;                                 // r11
    *--stack = 0;                                 // r10
    *--stack = 0;                                 // r9
    *--stack = 0;                                 // r8
    *--stack = 0;                                 // rbp
    *--stack = reinterpret_cast<uint64_t>(entry); // rdi = entry
    *--stack = 0;                                 // rsi
    *--stack = 0;                                 // rdx
    *--stack = 0;                                 // rcx
    *--stack = 0;                                 // rbx
    *--stack = 0;                                 // rax
    tcb->context.rsp = reinterpret_cast<uint64_t>(stack);
    kernel::debug::record_task_entry(reinterpret_cast<uint64_t>(entry),
                                     reinterpret_cast<uint64_t>(tcb));
#elif defined(CONFIG_ARCH_AARCH64)
    uint64_t *stack = reinterpret_cast<uint64_t *>(tcb->kernel_stack_top);
    *--stack = 0;    // padding
    *--stack = 0;    // padding
    *--stack = 0x0; // SPSR_EL1: M[4:0]=EL0t (AArch64 EL0), DAIF unmasked.
    // NOTE: bit 4 selects AArch32 on exception return — SPSR 0x10 would
    // eret into AArch32 EL0 (wrong ISA), not EL0t.
    *--stack = reinterpret_cast<uint64_t>(entry); // ELR_EL1
    *--stack = user_rsp;                          // SP_EL0
    for (int i = 0; i < 31; ++i)
        *--stack = 0; // X0-X30
    tcb->context.sp_el0 = reinterpret_cast<uint64_t>(stack);
#elif defined(CONFIG_ARCH_RISCV64)
    // Build trap frame matching syscall_entry.S save area layout
    uint64_t *stack = reinterpret_cast<uint64_t *>(tcb->kernel_stack_top);
    stack -= 37;
    __builtin_memset(stack, 0, 37 * 8);
    stack[1] = user_rsp;                           // X2/SP = user stack
    stack[31] = reinterpret_cast<uint64_t>(entry); // SEPC = entry point
    // SSTATUS: SPIE=1, SPP=0 (U-mode) + FS=11b (issue #353: user FP must
    // be enabled from first dispatch — sret restores FS from this frame,
    // so FS=0 here would switch FP off at the first trap return and fault
    // the next fpu_save).
    stack[32] = (1ULL << 5) | (3ULL << 13);
    tcb->context.sp = reinterpret_cast<uint64_t>(stack);
#endif

    // BUGS.md#020: install a real user-mode entry (yield-forever stub) so this
    // task is SAFE to dispatch.  Without it the saved frame's RIP is the
    // caller's kernel-address lambda -> user-mode fetch of kernel .text -> #PF.
    // Classification (INV-SC-16): a real user entry is USER(original), a
    // placeholder with a successful stub install is USER(stub), and a
    // placeholder whose stub could not be installed is NONE (NO_RESET_CONTEXT).
    const bool placeholder = create_user_entry_is_placeholder(*tcb);
    const bool stub_installed = install_user_yield_stub(*tcb);
    const uint64_t orig_entry = reinterpret_cast<uint64_t>(entry);
    if (!placeholder) {
        sched_context_birth_note(*tcb, task::TaskBirthKind::USER, orig_entry,
                                 0, 0, user_rsp, true);
    } else if (stub_installed) {
        sched_context_birth_note(*tcb, task::TaskBirthKind::USER,
                                 task::kUserYieldStubVa, 0, 0, user_rsp,
                                 true);
    } else {
        sched_context_birth_note(*tcb, task::TaskBirthKind::NONE, 0, 0, 0, 0,
                                 false);
    }

    return tcb;
}

#if defined(CONFIG_ARCH_X86_64)
void TaskControlBlock::save_context(uint64_t &rsp) noexcept {
    context.rsp = rsp;
}

void TaskControlBlock::restore_context(uint64_t &rsp) noexcept {
    rsp = context.rsp;
}
#elif defined(CONFIG_ARCH_AARCH64)
void TaskControlBlock::save_context(uint64_t &rsp) noexcept {
    context.sp_el0 = rsp;
}

void TaskControlBlock::restore_context(uint64_t &rsp) noexcept {
    rsp = context.sp_el0;
}
#endif

/// @brief Thread address-space groups (issue #52).
///
/// A group owns one shared root PML4, a live-member refcount, and the
/// shared context ID.  Metadata lives in this static table — independent
/// of any single TCB — so owner death never frees a live root (audit
/// S1(b)).  All mutations serialize under g_thread_group_lock taken
/// under an arch::IrqGuard (leaf order IrqGuard -> group lock, never
/// nested anywhere else); the guard is held across the spawn map loop,
/// the teardown own-stack unmap, and the atomic leave-to-free on a
/// shared root (audit S2-1; VMM map/unmap take no locks, so this guard
/// IS the serialization against concurrent table alloc).  The lock also
/// guards the global thread-stack window bump/freelist below.
namespace {
struct ThreadAddrGroup {
    bool occupied = false;
    uint64_t root_pml4 = 0;
    uint64_t member_count = 0;
    uint16_t shared_pcid = 0;
};
/// @brief Stride of one thread-stack window slot: private stack (bounded
///        by CONFIG_THREAD_MAX_STACK_SIZE == mem::STACK_SIZE — pinned by
///        static_assert below) plus one guard page.  Fixed stride keeps
///        every slot disjoint by construction (audit S1(c)).
// Audit S3-1: the slot stride and the spawn size bound must agree —
// CONFIG_THREAD_MAX_STACK_SIZE is tunable, mem::STACK_SIZE is fixed.
static_assert(mem::STACK_SIZE == CONFIG_THREAD_MAX_STACK_SIZE,
              "thread stack stride must equal the spawn size bound");
constexpr uint64_t kThreadStackSlotStride =
    mem::STACK_SIZE + arch::PAGE_SIZE;
ThreadAddrGroup g_thread_groups[CONFIG_THREAD_MAX_GROUPS]{};
sync::SpinLock g_thread_group_lock{};
uint64_t g_thread_stack_bump = 0;
uint64_t g_thread_stack_free[CONFIG_THREAD_MAX_STACKS]{};
uint64_t g_thread_stack_free_count = 0;
// Window disjointness (audit S1(c)): above SHM (derived SHM window end),
// below the private STACK_VADDR, no wrap.  Issue #517: the old hardcoded
// 0x63000000 assumed 8 frame-map slots; the ON VFS build raises the map
// budget to 16 (default 8), so the SHM window end is derived from the
// configured constants (SHM base + maps * region) — 0x64000000 with 16,
// matching CONFIG_USER_THREAD_STACK_BASE exactly.
static_assert(CONFIG_USER_SHM_VA_BASE +
                      static_cast<uint64_t>(CONFIG_CAP_MAX_FRAME_MAPS) *
                          CONFIG_USER_SHM_REGION_SIZE <=
                  CONFIG_USER_THREAD_STACK_BASE,
              "thread window must clear the SHM window end");
static_assert(CONFIG_USER_THREAD_STACK_BASE >=
                  CONFIG_USER_SHM_VA_BASE +
                      static_cast<uint64_t>(CONFIG_CAP_MAX_FRAME_MAPS) *
                          CONFIG_USER_SHM_REGION_SIZE,
              "thread window base must sit at/above the SHM window end");
static_assert(CONFIG_USER_THREAD_STACK_BASE >= 0x63000000ULL,
              "thread window must clear the default SHM window end");
static_assert(CONFIG_USER_SHM_VA_BASE +
                      static_cast<uint64_t>(CONFIG_CAP_MAX_FRAME_MAPS) *
                          CONFIG_USER_SHM_REGION_SIZE <=
                  mem::STACK_VADDR,
              "SHM window must end below STACK_VADDR");
static_assert(CONFIG_USER_THREAD_STACK_BASE +
                      CONFIG_THREAD_MAX_STACKS * kThreadStackSlotStride <=
                  mem::STACK_VADDR,
              "thread window must end below STACK_VADDR");

/// @brief Joins @p owner to a group, creating one for a private owner.
///        Lock: caller holds g_thread_group_lock.
/// @return Group index, or -1 when the table is full / root missing.
///         On create the owner is marked (thread_group_) and counted, so
///         the group survives owner death; the incoming thread is counted
///         by the caller via thread_group_note_thread_locked.
///         @p pcid_minted_out reports whether this call minted a fresh
///         shared ID (audit S2-3): the owner adopts it only on the spawn
///         success path, so a failure unwind can free an ID nobody
///         retains.  Always false when no group is created.
int thread_group_join_locked(TaskControlBlock &owner, bool &pcid_minted_out) {
    pcid_minted_out = false;
    if (owner.thread_group_ != 0) {
        uint64_t group_idx = owner.thread_group_ - 1;
        if (group_idx >= CONFIG_THREAD_MAX_GROUPS ||
            !g_thread_groups[group_idx].occupied) {
            return -1;
        }
        ++g_thread_groups[group_idx].member_count;
        return static_cast<int>(group_idx);
    }
    uint64_t root = owner.get_page_table();
    if (root == 0) {
        return -1;
    }
    for (uint64_t group_idx = 0; group_idx < CONFIG_THREAD_MAX_GROUPS;
         ++group_idx) {
        if (g_thread_groups[group_idx].occupied) {
            continue;
        }
        uint16_t shared_id = owner.pcid_;
        if (shared_id == 0) {
            // Eager stable ID (audit S2-4): the group owns one ID for the
            // root's whole life.  0 when unsupported (untagged convention).
            // Audit S2-3: the owner adopts the minted ID only on the spawn
            // success path (see spawn_thread) — assigning it here would
            // leave a retained-by-nobody ID behind when a later failure
            // unwinds this fresh group.
            shared_id = arch::context_id_alloc();
            pcid_minted_out = (shared_id != 0);
        }
        g_thread_groups[group_idx].occupied = true;
        g_thread_groups[group_idx].root_pml4 = root;
        // Owner + incoming thread.
        g_thread_groups[group_idx].member_count = 2;
        g_thread_groups[group_idx].shared_pcid = shared_id;
        owner.thread_group_ = group_idx + 1;
        return static_cast<int>(group_idx);
    }
    return -1;
}

/// @brief Carves one window slot VA.  Lock: caller holds
///        g_thread_group_lock.
/// @return True with @p slot_va_out set; false when exhausted.
bool thread_stack_slot_alloc_locked(uint64_t &slot_va_out) {
    if (g_thread_stack_free_count > 0) {
        slot_va_out =
            g_thread_stack_free[--g_thread_stack_free_count];
        return true;
    }
    if (g_thread_stack_bump >= CONFIG_THREAD_MAX_STACKS) {
        return false;
    }
    uint64_t slot_offset = g_thread_stack_bump * kThreadStackSlotStride;
    slot_va_out = CONFIG_USER_THREAD_STACK_BASE + slot_offset;
    ++g_thread_stack_bump;
    return true;
}

/// @brief Recycles a window slot VA.  Lock: caller holds
///        g_thread_group_lock.  Live + recycled always equals bumped
///        (both bounded by CONFIG_THREAD_MAX_STACKS), so the freelist
///        always has room; the guard is defense-in-depth.
void thread_stack_slot_free_locked(uint64_t slot_va) {
    if (g_thread_stack_free_count < CONFIG_THREAD_MAX_STACKS) {
        g_thread_stack_free[g_thread_stack_free_count++] = slot_va;
    }
}

/// @brief Leaves @p task's group, clearing its membership.
///        Lock: caller holds g_thread_group_lock.
/// @return True when this was the last member (caller frees the root +
///         shared ID); root_pml4_out/shared_pcid_out carry the values.
bool thread_group_leave_locked(TaskControlBlock &task,
                               uint64_t &root_pml4_out,
                               uint16_t &shared_pcid_out) {
    uint64_t group_idx = task.thread_group_ - 1;
    task.thread_group_ = 0;
    ThreadAddrGroup &group = g_thread_groups[group_idx];
    --group.member_count;
    root_pml4_out = group.root_pml4;
    shared_pcid_out = group.shared_pcid;
    if (group.member_count != 0) {
        return false;
    }
    group.occupied = false;
    group.root_pml4 = 0;
    group.shared_pcid = 0;
    return true;
}

} // namespace

/// @brief Fail-closed admission check for clone() user parents (issue #400).
/// A user-marked parent must own a live, page-aligned PMM USER block of
/// user_stack_size_ bytes: exactly the pages the stack-copy loop reads via
/// HHDM. Synthetic shapes (flag-flipped kernel TCBs with a fake
/// user_stack_, issue #399 verdict) fault on the first copy iteration into
/// a silent halt, so they are rejected here with no allocation and no
/// teardown. PMM::free_page clears only the allocation bit, never the
/// owner bit, hence is_allocated() && is_user_page() (either alone admits
/// a freed page). Bounded: at most total_memory()/PAGE_SIZE iterations.
/// @param parent  Candidate user-marked parent.
/// @return true iff every stack page is a live PMM USER page.
static bool user_parent_stack_is_live(const TaskControlBlock &parent) noexcept {
    const uint64_t phys = parent.user_stack_;
    const uint64_t size = parent.user_stack_size_;
    if (phys == 0 || size == 0)
        return false;
    if ((phys % arch::PAGE_SIZE) != 0)
        return false;
    // Geometric bound: keeps the size math overflow-free and the stack
    // within the user address range.
    if (size > USER_SPACE_LIMIT - (mem::STACK_VADDR + arch::PAGE_SIZE))
        return false;
    const uint64_t pages = (size + arch::PAGE_SIZE - 1) / arch::PAGE_SIZE;
    if (phys > PMM::total_memory())
        return false;
    if (pages > (PMM::total_memory() - phys) / arch::PAGE_SIZE)
        return false;
    for (uint64_t idx = 0; idx < pages; ++idx) {
        const uint64_t page = phys + idx * arch::PAGE_SIZE;
        if (!PMM::is_allocated(page) || !PMM::is_user_page(page))
            return false;
    }
    return true;
}

/// @brief Clones the current task (fork).
/// Allocates a new TCB and kernel stack, copies parent's fd table, FPU state,
/// signal handlers, and process hierarchy. For user tasks, clones the page
/// table and copies user stack contents with COW semantics for code/data pages.
/// On non-x86_64 the parent's live FP/SIMD registers are flushed into
/// parent->fpu_state before the child copy (issue #403: eager-switch arches
/// have no trap-time save); on x86_64 the lazy owner check is unchanged.
/// @param regs  Pointer to the saved register frame from the fork syscall.
/// @return  Pointer to the new child TCB, or nullptr on failure.
TaskControlBlock *TaskControlBlock::clone(uint64_t *regs) {
    auto *parent = Scheduler::current_task();
    if (!parent)
        return nullptr;

    const bool is_user_parent = parent->is_user_;
    if (is_user_parent && !user_parent_stack_is_live(*parent)) {
        // Issue #400: synthetic user parent (no live PMM user stack).
        // Nothing allocated yet, so no teardown — return nullptr with
        // zero side effects and zero PMM mutation.
        Logger::warn("TCB::clone: bad user parent stack %llu size %llu",
                     parent->user_stack_, parent->user_stack_size_);
        log::dmesg_push_sev(log::ErrorSubsystem::TASK,
                            log::kDmesgBase_TASK + 7, log::LogSeverity::ERROR,
                            "TCB::clone: bad user parent stack",
                            parent->user_stack_size_);
        return nullptr;
    }

    auto *tcb = static_cast<TaskControlBlock *>(
        MemPool::alloc(sizeof(TaskControlBlock)));
    if (!tcb)
        return nullptr;
    memset(tcb, 0, sizeof(TaskControlBlock));

    TCB_WRITE(tcb, magic, TCB_MAGIC);
    TCB_WRITE(tcb, id, Scheduler::alloc_id());
    // Issue #564 F11 Stage B (INV-PROC-13): clone never routed through
    // init_task_common, so every fork child was generation 0 — degenerate
    // for exactly the population proc-mgr holds. Assign a fresh
    // generation next to the id, before publication.
    tcb->generation = next_task_generation();
    tcb->iopb_slot_ = TaskControlBlock::IOPB_SLOT_NONE;
    // Issue #41: watchdog disarmed, never-armed generation (see create).
    tcb->wdog_armed = false;
    tcb->wdog_period_ticks = 0;
    tcb->wdog_last_kick_tick = 0;
    tcb->wdog_expiry_tick = 0;
    tcb->wdog_gen = 0;
    // F4 admin latch (issue #557, INV-ADM-6): clone never inherits a
    // park — transient, zero at every memset site.
    tcb->admin_parked = false;
    tcb->admin_wake_pending = false;
    tcb->admin_stop_requested = false;
    tcb->admin_prev_state =
        static_cast<uint8_t>(AdminPrevState::BLOCKED);
    tcb->admin_suspend_tick = 0;
    tcb->admin_deadline_ticks = 0;
    tcb->admin_wdog_expiry_tick = 0;
    __builtin_memcpy(tcb->name, parent->name, CONFIG_TASK_NAME_LEN);
    tcb->parent_id = parent->id;
    TCB_WRITE(tcb, state, TaskState::READY);
    tcb->priority = parent->priority;
    tcb->base_priority = parent->base_priority;
    tcb->cpu_affinity = parent->cpu_affinity; // issue #25 C1: inherit mask
    tcb->tls_base_ = parent->tls_base_; // issue #74: clone inherits TLS base
    // Issue #312: a child forked from a USER parent is best-effort/aperiodic
    // — it must not inherit the parent's periodic window.  runelf stamps the
    // parent period_ticks 100 with no WCET, so an implicit-100% periodic
    // child would be rejected by the Liu-Leyland admission gate
    // (1.0 + 1.0 = 2.0 > bound(2) = 0.828).  A child forked from a KERNEL
    // parent inherits as today, preserving the admission_fork_denied_no_leak
    // contract (kernel forker).  deadline_ticks == 0 makes the child
    // admission-exempt (admission_exempted, I-4).
    tcb->period_ticks = is_user_parent ? 0 : parent->period_ticks;
    tcb->deadline_ticks = is_user_parent ? 0 : parent->deadline_ticks;
    tcb->executed_ticks = 0;
    tcb->exec_ns_total = 0;
    tcb->exec_period_ns = 0;
    tcb->exec_window_start_tick = arch::Timer::ticks(); // issue #331 fresh
    tcb->exec_stamp_ns = 0;
    tcb->sched_policy = SchedPolicy::AUTO; // issue #19 (clone starts AUTO;
    tcb->edf_exempt = false;               // no policy inheritance)
    tcb->wcet_observed_ns = 0;          // issue #283: fresh observed max
    tcb->mem_alloc_ops_ = 0;               // issue #284: fresh counters
    tcb->mem_free_ops_ = 0;
    tcb->mem_prev_outstanding_ = 0;
    tcb->mem_prev_used_ = 0;
    tcb->mem_leak_streak_ = 0;
    tcb->edf_next_ = nullptr;
    tcb->edf_prev_ = nullptr;
    tcb->in_edf_queue_ = false;
    tcb->ready_deferred_ = false;
    tcb->remaining_ticks = is_user_parent ? 0 : parent->remaining_ticks;
    tcb->exit_code = 0;
    tcb->waiting_child_pid = 0;
    tcb->waiting_child_status = nullptr;
    tcb->user_data = parent->user_data;
    tcb->program_break = parent->program_break;
    tcb->program_break_start = parent->program_break_start;

    tcb->blocked_next = nullptr;
    tcb->blocked_prev = nullptr;

    // Process hierarchy: add child to parent
    tcb->first_child = nullptr;
    tcb->next_sibling = nullptr;
    tcb->prev_sibling = nullptr;
    tcb->num_children = 0;
    if (parent) {
        parent->add_child(tcb);
    }

    // Per-task IPC objects (child gets fresh empty queues — embedded in TCB)
    tcb->msg_queue.init();
    tcb->msg_queue.owner = tcb;
    kernel::test::ResourceTracker::instance().track_msg_queue_add();

    tcb->notify.init();
    kernel::test::ResourceTracker::instance().track_notify_add();

    tcb->event_group.init();
    kernel::test::ResourceTracker::instance().track_event_group_add();
    // Issue #542: clone does not route through init_task_common, so the
    // birth add lives here. Pairs with the remove in complete_teardown.
    kernel::test::ResourceTracker::instance().track_task_add();

    // Copy fd_table.  Each copied used vnode gets a vnode_ref_inc (mirrors the
    // dup2/open/dup discipline): the child owns an independent reference and
    // must decrement it at cleanup.  Without the bump a forked child
    // over-decrements vnodes at teardown -> premature vnode close -> double
    // release of a shared object (e.g. a pipe's PipeBuffer) once it is
    // reference-counted.
    for (size_t i = 0; i < vfs::MAX_FDS; ++i) {
#if CONFIG_VFS_SRV
        vfs::fd_share(parent->fd_table.fds[i], tcb->fd_table.fds[i]);
#else
        tcb->fd_table.fds[i] = parent->fd_table.fds[i];
        if (tcb->fd_table.fds[i].used && tcb->fd_table.fds[i].vnode)
            vfs::vnode_ref_inc(tcb->fd_table.fds[i].vnode);
#endif
    }

    // Copy cwd
    size_t cwd_len = 0;
    while (parent->cwd[cwd_len] && cwd_len < 255)
        ++cwd_len;
    for (size_t i = 0; i <= cwd_len; ++i)
        tcb->cwd[i] = parent->cwd[i];
    tcb->cwd_vnode = parent->cwd_vnode;
    vfs::vnode_ref_inc(tcb->cwd_vnode);

    // Buffer pool starts empty — buffers are NOT inherited on fork
    tcb->buf_list_head = -1;

    // Issue #578/#556: same membership rule as init_task_common (clone does not
    // route through it).  Never inherit the parent's marker: membership is
    // creation-time state, and the parent may outlive the armed window.
    tcb->park_test_member = kernel::test::seam_mark_on_create() &&
                            Scheduler::is_test_active();

#if defined(CONFIG_ARCH_X86_64)
    // Save parent's FPU state if it's currently in this CPU's registers
    // (issue #151: ownership is per-CPU; the cloning CPU's slot decides).
    if (__atomic_load_n(&fpu_owner_own(), __ATOMIC_ACQUIRE) == parent) {
        arch::fxsave(parent->fpu_state);
        ++parent->fpu_state_gen;
    }
#else
    // Issue #403: aarch64/riscv64 switch FP eagerly, and only inside
    // scheduler_on_context_switch. A synchronous fork trap performs no
    // switch, so the parent's live FP regs are still unflushed here;
    // materialize them before the child copy (mirrors the x86 fxsave).
    // The gate mirrors the eager switch (docs/specs/fpu-context.md §7):
    // only user-side FP state is tracked (kernel code carries no FP
    // instructions) and fpu_available() keeps the degraded, FP-absent
    // path from executing save instructions.
    if (parent->is_user_ && arch::fpu_available()) {
        arch::fpu_ensure_enabled();
        arch::fpu_save(parent->fpu_state);
        parent->fpu_used = true;
        ++parent->fpu_state_gen;
    }
#endif
    // Copy FPU state to child (full arch area, not hardcoded 512 —
    // issue #353: NEON needs 528, riscv F/D 272).
    tcb->fpu_used = parent->fpu_used;
    tcb->fpu_state_gen = parent->fpu_state_gen;
    if (parent->fpu_used) {
        __builtin_memcpy(tcb->fpu_state, parent->fpu_state,
                         sizeof(tcb->fpu_state));
    }

    // Allocate and set up kernel stack
    size_t stack_pages = (STACK_SIZE + 4095) / arch::PAGE_SIZE;
#if CONFIG_MEMORY_BUDGET
    // Issue #328: charge the child's kernel stack against the global
    // budget, symmetric to create(). Fail-closed before any allocation;
    // later failure paths destroy() the TCB, which releases exactly
    // these pages (stack_phys_ set below), so no rollback is needed
    // here. Only the kernel stack is charged: create_user(),
    // spawn_thread(), and the ELF birth sites reserve identically
    // (#659); user-stack/PML4/table pages stay uncharged because
    // destroy()/cleanup() has no matching release for them (charging
    // without release would drain the budget).
    if (!Scheduler::reserve_memory_pages(stack_pages)) {
        Logger::warn("TCB::clone: budget OOM for %zu-page stack",
                     stack_pages);
        log::dmesg_push_sev(log::ErrorSubsystem::TASK,
                            log::kDmesgBase_TASK + 1, log::LogSeverity::ERROR,
                            "TCB stack budget OOM", stack_pages);
        TaskControlBlock::destroy(tcb);
        return nullptr;
    }
#endif
    uint64_t kstack_phys = PMM::alloc_contiguous(stack_pages);
    if (!kstack_phys) {
        ASSERT(errors::TaskError::TASK_ERR_STACK_ALLOC);
#if CONFIG_MEMORY_BUDGET
        Scheduler::release_memory_pages(stack_pages);
#endif
        TaskControlBlock::destroy(tcb);
        return nullptr;
    }
    tcb->stack_phys_ = kstack_phys;

    // Route through kslot for guard page below kernel stack.
    // v0.4.0 MP-1 prerequisite: use the is_user_ flag, not `page_table_ != 0`
    // (every task now owns a private kernel-half PML4).
    bool is_user_task = is_user_parent;
    tcb->is_user_ = is_user_task;
// Issue #352: fork gets a FRESH context ID (never the parent's — the child
// owns a private address space).  Arch-neutral (x86_64 pcid, aarch64/riscv64
// asid); 0 when unsupported.
    if (is_user_task)
        tcb->pcid_ = arch::context_id_alloc();
    uint64_t slot_va = alloc_kslot(STACK_SIZE);
    if (slot_va) {
        tcb->kstack_slot_va_ = slot_va;
        tcb->kstack_slot_size_ = ((STACK_SIZE + 4095) / 4096) * 4096 + 4096;
        uint64_t kstack_va = slot_va + 4096;
        for (size_t i = 0; i < stack_pages; ++i)
            kslot_backend::map_window_page(kstack_va + i * arch::PAGE_SIZE,
                                           kstack_phys + i * arch::PAGE_SIZE);
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        tcb->kernel_stack = reinterpret_cast<uint8_t *>(kstack_va);
        tcb->kernel_stack_top = kstack_va + STACK_SIZE;
    } else {
        tcb->kstack_slot_va_ = 0;
        tcb->kstack_slot_size_ = 0;
        if (is_user_task) {
            uint64_t kstack_virt = arch::HHDM_OFFSET + kstack_phys;
            // NOLINTNEXTLINE(performance-no-int-to-ptr)
            tcb->kernel_stack = reinterpret_cast<uint8_t *>(kstack_virt);
            tcb->kernel_stack_top = kstack_virt + STACK_SIZE;
        } else {
            // Issue #209: a raw physical address is NOT a valid VA on
            // non-x86 (no identity map). Route kernel-task stacks through
            // HHDM on all archs (x86 HHDM alias is equally valid; the old
            // raw-phys convention is retired — #434 P1, C3, no arch guard).
            uint64_t kstack_virt = arch::HHDM_OFFSET + kstack_phys;
            // NOLINTNEXTLINE(performance-no-int-to-ptr)
            TCB_WRITE(tcb, kernel_stack,
                      reinterpret_cast<uint8_t *>(kstack_virt));
            tcb->kernel_stack_top = kstack_virt + STACK_SIZE;
        }
    }

#if defined(CONFIG_ARCH_X86_64)
    // Build register frame on child's kernel stack
    // Layout matches isr_common push order (high to low):
    // SS, RSP, RFLAGS, CS, RIP, error, vector, r15..r8, rbp, rdi, rsi, rdx,
    // rcx, rbx, rax
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    uint64_t *stack = reinterpret_cast<uint64_t *>(tcb->kernel_stack_top);
    *--stack = regs[21]; // SS
    *--stack = regs[20]; // RSP
    *--stack = regs[19]; // RFLAGS
    *--stack = regs[18]; // CS
    *--stack = regs[17]; // RIP
    *--stack = regs[16]; // error_code
    *--stack = regs[15]; // vector
    *--stack = regs[14]; // r15
    *--stack = regs[13]; // r14
    *--stack = regs[12]; // r13
    *--stack = regs[11]; // r12
    *--stack = regs[10]; // r11
    *--stack = regs[9];  // r10
    *--stack = regs[8];  // r9
    *--stack = regs[7];  // r8
    *--stack = regs[6];  // rbp
    *--stack = regs[5];  // rdi
    *--stack = regs[4];  // rsi
    *--stack = regs[3];  // rdx
    *--stack = regs[2];  // rcx
    *--stack = regs[1];  // rbx
    *--stack = 0;        // rax = 0 (child return value)
    tcb->context.rsp = reinterpret_cast<uint64_t>(stack);
#elif defined(CONFIG_ARCH_AARCH64)
    // Issue #104: indices follow the vectors.S save-area layout (x0-x30 @
    // regs[0..30], SP_EL0 @ regs[31], ELR @ regs[32], SPSR @ regs[33]) —
    // NOT the x86 map (regs[17/19/20] are user x17/x19/x20 here).  Push
    // DESCENDING (like x86) so memory order matches the layout (lowest =
    // X0); ascending would mirror x1-x30.  X0 reads back zero so the child
    // observes fork-return-0 (x86 zeroes rax and riscv zeroes A0 the same
    // way).
    uint64_t *stack = reinterpret_cast<uint64_t *>(tcb->kernel_stack_top);
    // aarch64 exception frame: padding, SPSR, ELR, SP_EL0, X0-X30
    *--stack = 0;        // padding
    *--stack = 0;        // padding
    *--stack = regs[33]; // SPSR_EL1
    *--stack = regs[32]; // ELR_EL1
    *--stack = regs[31]; // SP_EL0
    for (int i = 30; i >= 0; --i)
        *--stack = regs[i];
    stack[0] = 0; // X0 = 0 (fork returns 0 in child)
    tcb->context.sp_el0 = reinterpret_cast<uint64_t>(stack);
#elif defined(CONFIG_ARCH_RISCV64)
    // Copy trap frame from parent (regs matches syscall_entry.S save area
    // layout: [0..30]=X1-X31, [31]=SEPC, [32]=SSTATUS, [33]=SCAUSE, [34]=STVAL)
    uint64_t *stack = reinterpret_cast<uint64_t *>(tcb->kernel_stack_top);
    stack -= 37;
    for (int i = 0; i < 37; ++i)
        stack[i] = regs[i];
    stack[9] = 0; // X10/A0 = 0 (fork returns 0 in child)
    tcb->context.sp = reinterpret_cast<uint64_t>(stack);
#endif

    // For user tasks: clone page table and user stack
    if (is_user_task) {
        uint64_t new_pml4 = PMM::alloc_page();
        if (!new_pml4) {
            ASSERT(errors::TaskError::TASK_ERR_PML4_CLONE);
            TaskControlBlock::destroy(tcb);
            return nullptr;
        }
        tcb->install_page_table(new_pml4);

        // Issue #96: converge the kernel half via recursive merge from
        // the live kernel PML4 (link semantics — lower tables stay
        // shared, zero allocations).  The live root, not the parent, is
        // the source: a parent forked before a late mapping must not
        // propagate stale entries (convergence goal, paper §2).
        auto *new_virt = reinterpret_cast<uint64_t *>(arch::HHDM_OFFSET +
                                                      (new_pml4 & ~0xFFFULL));
        __builtin_memset(new_virt, 0, arch::PAGE_SIZE);
        if (!VMM::merge_kernel_half(VMM::get_kernel_pml4(), new_pml4)) {
            ASSERT(errors::TaskError::TASK_ERR_PML4_CLONE);
            TaskControlBlock::destroy(tcb);
            return nullptr;
        }
        VMM::assert_kernel_half_converged(new_pml4);

        // Deep-copy user entries from parent (walk, allocate, copy).
        if (!VMM::deep_copy_user_pages(parent->get_page_table(), new_pml4)) {
            ASSERT(errors::TaskError::TASK_ERR_PML4_CLONE);
            TaskControlBlock::destroy(tcb);
            return nullptr;
        }

        tcb->stack_pdpt_phys_ = 0;

        // Free deep-copied stack data pages before mapping new ones.
        // deep_copy_user_pages copied the parent's stack data pages into
        // the child's PML4, but clone allocates fresh stack pages below.
        {
            uint64_t stack_va = mem::STACK_VADDR + arch::PAGE_SIZE;
            size_t stack_pages = (parent->user_stack_size_ + 4095) / 4096;
            for (size_t si = 0; si < stack_pages; ++si) {
                uint64_t pa = VMM::virt_to_phys_in_pml4(
                    stack_va + si * arch::PAGE_SIZE, new_pml4);
                if (pa)
                    PMM::free_page(pa);
            }
        }

        size_t ustack_pages =
            (parent->user_stack_size_ + 4095) / arch::PAGE_SIZE;
        uint64_t ustack_phys = PMM::alloc_user_contiguous(ustack_pages);
        if (!ustack_phys) {
            ASSERT(errors::TaskError::TASK_ERR_USTACK_ALLOC);
            TaskControlBlock::destroy(tcb);
            return nullptr;
        }
        tcb->user_stack_ = ustack_phys;
        tcb->user_stack_size_ = parent->user_stack_size_;

        // Guard page: leave first page unmapped, start mapping at
        // +arch::PAGE_SIZE
        uint64_t user_stack_virt = mem::STACK_VADDR + arch::PAGE_SIZE;
        for (size_t i = 0; i < ustack_pages; ++i) {
            // Issue #325-D: user stacks are data (never executable).
            VMM::map_page_in_pml4(user_stack_virt + i * arch::PAGE_SIZE,
                                  ustack_phys + i * arch::PAGE_SIZE, true,
                                  false, new_pml4);
            // Copy physical page content via kernel mapping
            uint64_t src_virt =
                arch::HHDM_OFFSET + parent->user_stack_ + i * arch::PAGE_SIZE;
            uint64_t dst_virt =
                arch::HHDM_OFFSET + ustack_phys + i * arch::PAGE_SIZE;
            for (uint64_t j = 0; j < arch::PAGE_SIZE; ++j) {
                // NOLINTNEXTLINE(performance-no-int-to-ptr)
                reinterpret_cast<uint8_t *>(
                    dst_virt)[j
                              // NOLINTNEXTLINE(performance-no-int-to-ptr)
                ] = reinterpret_cast<const uint8_t *>(src_virt)[j];
            }
        }

        // v0.4.0 MP-3: clone copies canary fields (deep copy carried the
        // TEXT/DATA/HEAP sentinel bytes; the fresh user-stack copy carries the
        // STACK sentinels) and arms the child's kernel-stack canary.
        for (size_t ci = 0; ci < TaskControlBlock::CANARY_SEGMENTS; ++ci) {
            tcb->canary_before[ci] = parent->canary_before[ci];
            tcb->canary_after[ci] = parent->canary_after[ci];
        }
        tcb->canary_installed = parent->canary_installed;
        canary_install_kernel_stack(tcb);
        canary_install_user_segments(tcb);
    }

    sched_context_birth_copy(*parent, *tcb);
    return tcb;
}

TaskControlBlock *TaskControlBlock::spawn_thread(TaskControlBlock &owner,
                                                 uint64_t entry,
                                                 uint64_t stack_bytes,
                                                 uint64_t entry_arg) {
    // Validate-before-allocate (issue #400 discipline): every check below
    // runs before the first allocation, so nullptr returns leave zero
    // side effects and zero PMM mutation.
    if (!owner.is_user_ || owner.get_page_table() == 0) {
        return nullptr;
    }
    if (stack_bytes == 0 ||
        stack_bytes > CONFIG_THREAD_MAX_STACK_SIZE) {
        return nullptr;
    }
    if (entry == 0 || entry >= CONFIG_USER_SPACE_LIMIT) {
        return nullptr;
    }
#if defined(CONFIG_ARCH_X86_64)
    if (!VirtualAddress(entry).is_canonical()) {
        return nullptr;
    }
#elif defined(CONFIG_ARCH_RISCV64)
    // Sv39 user half: bits[63:39] must be zero (mirrors sys_tls_set).
    if ((entry >> 39) != 0) {
        return nullptr;
    }
#endif
    // No explicit canonical check on AArch64 (audit S3-2): the user half
    // is enforced by the CONFIG_USER_SPACE_LIMIT bound above plus the
    // mapped+X probe below (TTBR0 range select + XN in the PTE).
    // The entry must be mapped + executable in the shared root (audit
    // S1(a)): a thread born at an unmapped/data PC faults on first
    // dispatch.  Walk-only probe, never allocates.
    if (!VMM::pte_is_executable_in_pml4(entry, owner.get_page_table())) {
        return nullptr;
    }
    // Page-round the request (overflow-free: input bounded above).
    size_t stack_pages =
        (static_cast<size_t>(stack_bytes) + arch::PAGE_SIZE - 1) /
        arch::PAGE_SIZE;

    auto *tcb = static_cast<TaskControlBlock *>(
        MemPool::alloc(sizeof(TaskControlBlock)));
    if (!tcb) {
        return nullptr;
    }
    memset(tcb, 0, sizeof(TaskControlBlock));

    TCB_WRITE(tcb, magic, TCB_MAGIC);
    TCB_WRITE(tcb, id, Scheduler::alloc_id());
    tcb->iopb_slot_ = TaskControlBlock::IOPB_SLOT_NONE;
    tcb->tls_base_ = 0; // issue #74: child calls TLS_SET first (#53 glue)
    // Issue #41: watchdog disarmed, never-armed generation (see create).
    tcb->wdog_armed = false;
    tcb->wdog_period_ticks = 0;
    tcb->wdog_last_kick_tick = 0;
    tcb->wdog_expiry_tick = 0;
    tcb->wdog_gen = 0;
    __builtin_memcpy(tcb->name, owner.name, CONFIG_TASK_NAME_LEN);
    tcb->parent_id = owner.id;
    TCB_WRITE(tcb, state, TaskState::READY);
    tcb->priority = owner.priority;
    tcb->base_priority = owner.base_priority;
    // Issue #25 C1: inherit the owner's CPU mask (same admissibility).
    tcb->cpu_affinity = owner.cpu_affinity;
    // Issue #312 precedent: user-child equivalents are best-effort and
    // admission-exempt — a thread must not perturb the Liu-Leyland bound.
    tcb->period_ticks = 0;
    tcb->deadline_ticks = 0;
    tcb->executed_ticks = 0;
    tcb->exec_ns_total = 0;
    tcb->exec_period_ns = 0;
    tcb->exec_window_start_tick = arch::Timer::ticks();
    tcb->exec_stamp_ns = 0;
    tcb->sched_policy = SchedPolicy::AUTO;
    tcb->edf_exempt = false;
    tcb->ready_deferred_ = false;
    tcb->remaining_ticks = 0;
    tcb->exit_code = 0;
    tcb->waiting_child_pid = 0;
    tcb->waiting_child_status = nullptr;
    tcb->user_data = owner.user_data;
    // Shared address space: the break is address-space state — inherit the
    // current values so brk/sbrk continue from the same point.
    tcb->program_break = owner.program_break;
    tcb->program_break_start = owner.program_break_start;

    tcb->blocked_next = nullptr;
    tcb->blocked_prev = nullptr;

    // Process hierarchy: linked as a child so the proven zombie/waitpid
    // reap path collects threads (audit S2-3: waitpid MAY reap threads;
    // kill addresses each thread per-TCB).  Linked late (after the last
    // failure point) so failures never leave a dangling sibling link.
    tcb->first_child = nullptr;
    tcb->next_sibling = nullptr;
    tcb->prev_sibling = nullptr;
    tcb->num_children = 0;

    // Per-task IPC objects: fresh queues, never inherited (mirrors clone).
    tcb->msg_queue.init();
    tcb->msg_queue.owner = tcb;
    kernel::test::ResourceTracker::instance().track_msg_queue_add();

    tcb->notify.init();
    kernel::test::ResourceTracker::instance().track_notify_add();

    tcb->event_group.init();
    kernel::test::ResourceTracker::instance().track_event_group_add();
    // Issue #542: spawn_thread does not route through init_task_common,
    // so the birth add lives here. Pairs with complete_teardown.
    kernel::test::ResourceTracker::instance().track_task_add();

    // Copy fd_table with vnode ref bumps (mirrors clone): the thread owns
    // independent references torn down at its own cleanup.
    for (size_t fd_idx = 0; fd_idx < vfs::MAX_FDS; ++fd_idx) {
#if CONFIG_VFS_SRV
        vfs::fd_share(owner.fd_table.fds[fd_idx],
                      tcb->fd_table.fds[fd_idx]);
#else
        tcb->fd_table.fds[fd_idx] = owner.fd_table.fds[fd_idx];
        if (tcb->fd_table.fds[fd_idx].used &&
            tcb->fd_table.fds[fd_idx].vnode) {
            vfs::vnode_ref_inc(tcb->fd_table.fds[fd_idx].vnode);
        }
#endif
    }

    size_t cwd_len = 0;
    while (owner.cwd[cwd_len] && cwd_len < 255)
        ++cwd_len;
    for (size_t cwd_idx = 0; cwd_idx <= cwd_len; ++cwd_idx)
        tcb->cwd[cwd_idx] = owner.cwd[cwd_idx];
    tcb->cwd_vnode = owner.cwd_vnode;
    vfs::vnode_ref_inc(tcb->cwd_vnode);

    tcb->buf_list_head = -1;

    // Issue #578/#556: same membership rule as init_task_common (spawn_thread
    // does not route through it).
    tcb->park_test_member = kernel::test::seam_mark_on_create() &&
                            Scheduler::is_test_active();

    // Fresh thread: no inherited FP state (unlike clone's copy) and no
    // trap-time flush needed — the thread never ran.  memset already
    // zeroed fpu_state.
    tcb->fpu_used = false;
    tcb->fpu_state_gen = 0;

    // Allocate and set up the kernel stack (mirrors clone's kslot path).
    size_t kernel_pages = (STACK_SIZE + 4095) / arch::PAGE_SIZE;
#if CONFIG_MEMORY_BUDGET
    // Issue #659: reserve the kernel-stack budget before the PMM alloc,
    // symmetric to create()/clone()/create_user(). cleanup() releases on
    // stack_phys_, so a missing reserve inflates the budget.
    if (!Scheduler::reserve_memory_pages(kernel_pages)) {
        Logger::warn("TCB::spawn_thread: budget OOM for %zu-page stack",
                     kernel_pages);
        log::dmesg_push_sev(log::ErrorSubsystem::TASK,
                            log::kDmesgBase_TASK + 1, log::LogSeverity::ERROR,
                            "TCB stack budget OOM", kernel_pages);
        TaskControlBlock::destroy(tcb);
        return nullptr;
    }
#endif
    uint64_t kstack_phys = PMM::alloc_contiguous(kernel_pages);
    if (!kstack_phys) {
        ASSERT(errors::TaskError::TASK_ERR_STACK_ALLOC);
#if CONFIG_MEMORY_BUDGET
        Scheduler::release_memory_pages(kernel_pages);
#endif
        TaskControlBlock::destroy(tcb);
        return nullptr;
    }
    // INV-BUD-1 (#659): cleanup() releases exactly these pages.
    tcb->stack_phys_ = kstack_phys;

    uint64_t slot_va = alloc_kslot(STACK_SIZE);
    if (slot_va) {
        tcb->kstack_slot_va_ = slot_va;
        tcb->kstack_slot_size_ = ((STACK_SIZE + 4095) / 4096) * 4096 + 4096;
        uint64_t kstack_va = slot_va + 4096;
        for (size_t kstack_idx = 0; kstack_idx < kernel_pages;
             ++kstack_idx)
            kslot_backend::map_window_page(
                kstack_va + kstack_idx * arch::PAGE_SIZE,
                kstack_phys + kstack_idx * arch::PAGE_SIZE);
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        tcb->kernel_stack = reinterpret_cast<uint8_t *>(kstack_va);
        tcb->kernel_stack_top = kstack_va + STACK_SIZE;
    } else {
        tcb->kstack_slot_va_ = 0;
        tcb->kstack_slot_size_ = 0;
        uint64_t kstack_virt = arch::HHDM_OFFSET + kstack_phys;
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        TCB_WRITE(tcb, kernel_stack,
                  reinterpret_cast<uint8_t *>(kstack_virt));
        tcb->kernel_stack_top = kstack_virt + STACK_SIZE;
    }

    // Private user stack for the shared root.  Allocated before joining
    // the group so group-mutation failure unwinds with plain frees.
    uint64_t ustack_phys = PMM::alloc_user_contiguous(stack_pages);
    if (!ustack_phys) {
        ASSERT(errors::TaskError::TASK_ERR_USTACK_ALLOC);
        TaskControlBlock::destroy(tcb);
        return nullptr;
    }

    // Join the group + carve the window slot + map the stack atomically
    // under IrqGuard -> group lock (audit S2-1: one serial section for
    // shared-root mutation; IRQ-safe so a fault-time map can never
    // interleave; VMM map/unmap take no locks, so this guard IS the
    // serialization against concurrent create/exit table alloc).
    uint64_t thread_slot_va = 0;
    uint64_t shared_root = 0;
    bool owner_was_member = (owner.thread_group_ != 0);
    bool pcid_minted = false;
    bool map_failed = false;
    {
        arch::IrqGuard irq_guard{};
        SpinLockGuard<sync::SpinLock> group_guard(g_thread_group_lock);
        int group_idx = thread_group_join_locked(owner, pcid_minted);
        if (group_idx < 0) {
            for (size_t free_idx = 0; free_idx < stack_pages;
                 ++free_idx) {
                PMM::free_page(ustack_phys +
                               free_idx * arch::PAGE_SIZE);
            }
            TaskControlBlock::destroy(tcb);
            return nullptr;
        }
        if (!thread_stack_slot_alloc_locked(thread_slot_va)) {
            // Unwind the join (the group itself stays valid: every live
            // member holds a ref, so member_count cannot hit 0 here
            // unless this join created the group — handled below).
            ThreadAddrGroup &group = g_thread_groups[group_idx];
            if (owner_was_member) {
                --group.member_count;
            } else {
                owner.thread_group_ = 0;
                group.member_count -= 2;
                if (group.member_count == 0) {
                    // Audit S2-3: this fresh group retains nobody — free
                    // a minted shared ID (pcid_minted implies nonzero;
                    // the owner's pre-existing ID is never freed: the
                    // owner keeps running on it).
                    if (pcid_minted) {
                        arch::context_id_free(group.shared_pcid);
                    }
                    group.occupied = false;
                    group.root_pml4 = 0;
                    group.shared_pcid = 0;
                }
            }
            for (size_t free_idx = 0; free_idx < stack_pages;
                 ++free_idx) {
                PMM::free_page(ustack_phys +
                               free_idx * arch::PAGE_SIZE);
            }
            TaskControlBlock::destroy(tcb);
            return nullptr;
        }
        tcb->thread_group_ = static_cast<uint64_t>(group_idx) + 1;
        tcb->pcid_ = g_thread_groups[group_idx].shared_pcid;
        if (owner.pcid_ == 0 &&
            g_thread_groups[group_idx].shared_pcid != 0) {
            // Audit S2-3/S2-4: the owner adopts the shared ID once the
            // group + slot are established — every member dispatches on
            // one tag, so the shared root is never aliased untagged.
            owner.pcid_ = g_thread_groups[group_idx].shared_pcid;
        }
        shared_root = g_thread_groups[group_idx].root_pml4;

        // Map the private stack into the shared root under the same
        // guard: guard page first, then data pages (issue #325-D:
        // stacks are data, never executable).
        uint64_t stack_map_base = thread_slot_va + arch::PAGE_SIZE;
        for (size_t map_idx = 0; map_idx < stack_pages; ++map_idx) {
            if (VMM::map_page_in_pml4_err(
                    stack_map_base + map_idx * arch::PAGE_SIZE,
                    ustack_phys + map_idx * arch::PAGE_SIZE, true,
                    shared_root, false) != errors::VMM_ERR_OK) {
                // Unwind the mapped prefix, then leave the group — all
                // under the same guard via the _locked helpers.
                for (size_t unmap_idx = 0; unmap_idx < map_idx;
                     ++unmap_idx) {
                    VMM::unmap_page_in_pml4(
                        stack_map_base + unmap_idx * arch::PAGE_SIZE,
                        shared_root);
                }
                for (size_t free_idx = 0; free_idx < stack_pages;
                     ++free_idx) {
                    PMM::free_page(ustack_phys +
                                   free_idx * arch::PAGE_SIZE);
                }
                thread_stack_slot_free_locked(thread_slot_va);
                uint64_t last_root = 0;
                uint16_t last_pcid = 0;
                // The TCB was already marked; leave() clears it.  Last-
                // member here would require the owner to have died
                // mid-spawn (cross-task TOCTOU); handle it generally so
                // the root + ID never leak.
                bool last_member = thread_group_leave_locked(
                    *tcb, last_root, last_pcid);
                if (last_member) {
                    VMM::free_user_pages(last_root);
                    arch::context_id_free(last_pcid);
                    PMM::free_page(last_root);
                }
                map_failed = true;
                break;
            }
        }
    }
    if (map_failed) {
        // leave() above cleared thread_group_, so destroy() takes the
        // non-thread teardown path (no group re-lock).
        TaskControlBlock::destroy(tcb);
        return nullptr;
    }

    tcb->install_page_table(shared_root);
    tcb->is_user_ = true;
    tcb->user_stack_ = ustack_phys;
    tcb->user_stack_size_ = stack_pages * arch::PAGE_SIZE;
    tcb->user_stack_va_ = thread_slot_va;
    uint64_t user_rsp =
        thread_slot_va + arch::PAGE_SIZE + stack_pages * arch::PAGE_SIZE;

    // User segments are already armed in the shared root — copy the
    // owner's canary addresses and arm only the fresh kernel stack.
    for (size_t canary_idx = 0;
         canary_idx < TaskControlBlock::CANARY_SEGMENTS; ++canary_idx) {
        tcb->canary_before[canary_idx] = owner.canary_before[canary_idx];
        tcb->canary_after[canary_idx] = owner.canary_after[canary_idx];
    }
    tcb->canary_installed = owner.canary_installed;
    canary_install_kernel_stack(tcb);
    owner.add_child(tcb);

#if defined(CONFIG_ARCH_X86_64)
    // Fresh register frame (create_user form): entry PC, fresh user RSP,
    // zeroed general regs, child return value 0.
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    uint64_t *frame = reinterpret_cast<uint64_t *>(tcb->kernel_stack_top);
    *--frame = arch::SEG_USER_DATA; // SS
    *--frame = user_rsp;             // RSP
    *--frame = arch::RFLAGS_DEFAULT; // RFLAGS
    *--frame = arch::SEG_USER_CODE; // CS
    *--frame = entry;               // RIP
    *--frame = 0;                   // error_code
    *--frame = 0;                   // vector
    *--frame = 0;                   // r15
    *--frame = 0;                   // r14
    *--frame = 0;                   // r13
    *--frame = 0;                   // r12
    *--frame = 0;                   // r11
    *--frame = 0;                   // r10
    *--frame = 0;                   // r9
    *--frame = 0;                   // r8
    *--frame = 0;                   // rbp
    *--frame = 0;                   // rdi
    *--frame = 0;                   // rsi
    *--frame = 0;                   // rdx
    *--frame = 0;                   // rcx
    *--frame = 0;                   // rbx
    *--frame = 0;                   // rax = 0 (thread return value)
    // Issue #53 (option Y): the birth-context pointer rides in the first
    // C argument register (rdi), the thread's own tid in the second
    // (rsi), so a plain C trampoline(ctx, tid) receives both.
    frame[5] = entry_arg;           // rdi = birth context (0 = none)
    frame[4] = tcb->id;             // rsi = own tid (pthread_self)
    tcb->context.rsp = reinterpret_cast<uint64_t>(frame);
#elif defined(CONFIG_ARCH_AARCH64)
    uint64_t *frame = reinterpret_cast<uint64_t *>(tcb->kernel_stack_top);
    *--frame = 0;    // padding
    *--frame = 0;    // padding
    *--frame = 0x0;  // SPSR_EL1: EL0t, DAIF unmasked (see create_user)
    *--frame = entry;    // ELR_EL1
    *--frame = user_rsp; // SP_EL0
    for (int reg_idx = 0; reg_idx < 31; ++reg_idx)
        *--frame = 0; // X0-X30 (X0 = 0: thread return value)
    // Issue #53 (option Y): the birth-context pointer rides in x0
    // (frame[0] per the vectors.S save-area layout), the thread's own
    // tid in x1, so a plain C trampoline(ctx, tid) receives both.
    frame[0] = entry_arg; // X0 = birth context (0 = none)
    frame[1] = tcb->id;   // X1 = own tid (pthread_self)
    tcb->context.sp_el0 = reinterpret_cast<uint64_t>(frame);
#elif defined(CONFIG_ARCH_RISCV64)
    // Trap frame matching syscall_entry.S save-area layout (see
    // create_user): zeroed, SP + SEPC + SSTATUS set.
    uint64_t *frame = reinterpret_cast<uint64_t *>(tcb->kernel_stack_top);
    frame -= 37;
    __builtin_memset(frame, 0, 37 * 8);
    frame[1] = user_rsp;  // X2/SP = thread user stack
    frame[31] = entry;    // SEPC = entry point
    frame[32] = (1ULL << 5) | (3ULL << 13); // SSTATUS: SPIE + FS=11
    // Issue #53 (option Y): the birth-context pointer rides in a0
    // (frame[9] = OFF_A0 per syscall_entry.S), the thread's own tid in
    // a1 (frame[10] = OFF_A1), so a plain C trampoline(ctx, tid)
    // receives both.
    frame[9] = entry_arg; // A0 = birth context (0 = none)
    frame[10] = tcb->id;  // A1 = own tid (pthread_self)
    tcb->context.sp = reinterpret_cast<uint64_t>(frame);
#endif

    sched_context_birth_note(*tcb, task::TaskBirthKind::THREAD, entry,
                             entry_arg, tcb->id, user_rsp, true);
    return tcb;
}

void TaskControlBlock::clear_wait_state_for_reset() noexcept {
    // Reset-safe: the task is BLOCKED in a receive wait and off-CPU; all
    // other wait channels must be empty (INV-SC-16).
    ENSURE(waiting_on_mutex == nullptr);
    ENSURE(waiting_on_semaphore == nullptr);
    ENSURE(waiting_on_eventgroup == nullptr);
    ENSURE(waiting_on_queue == nullptr);
    ENSURE(blocked_on_pager_fault == nullptr);
    ENSURE(blocked_on_queue == nullptr);
    __atomic_store_n(&reply_wait, false, __ATOMIC_RELEASE);
    reply_wait_dest_id = 0;
    reply_wait_dest_gen = 0;
    reply_ticket = 0;
    if (__atomic_load_n(&recv_timeout_armed, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&recv_timeout_armed, false, __ATOMIC_RELEASE);
        time::TimerWheel::cancel(recv_timeout_handle);
    }
    __atomic_store_n(&recv_timed_out, false, __ATOMIC_RELEASE);
    recv_timeout_gen = 0;
    if (__atomic_load_n(&irq_wait_armed, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&irq_wait_armed, false, __ATOMIC_RELEASE);
        time::TimerWheel::cancel(irq_wait_handle);
    }
    __atomic_store_n(&irq_wait_timed_out, false, __ATOMIC_RELEASE);
    irq_wait_gen = 0;
    if (__atomic_load_n(&sleep_armed, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&sleep_armed, false, __ATOMIC_RELEASE);
        time::TimerWheel::cancel(sleep_handle);
    }
    __atomic_store_n(&sleep_expired, false, __ATOMIC_RELEASE);
    sleep_gen = 0;
    sleep_expiry_ns = 0;
    sync_srv_wait_token = 0;
}

void TaskControlBlock::build_birth_frame(task::TaskBirthKind kind,
                                         uint64_t entry, uint64_t entry_arg,
                                         uint64_t thread_tid,
                                         uint64_t initial_user_rsp) noexcept {
    if (kernel_stack_top == 0) {
        return;
    }
#if defined(CONFIG_ARCH_X86_64)
    // 22 qwords: rax..r15, vector, error, RIP, CS, RFLAGS, RSP, SS.
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    uint64_t *frame = reinterpret_cast<uint64_t *>(kernel_stack_top);
    frame -= 22;
    __builtin_memset(frame, 0, 22 * sizeof(uint64_t));
    const bool is_kernel = kind == task::TaskBirthKind::KERNEL;
    const bool is_thread = kind == task::TaskBirthKind::THREAD;
    const bool is_user_entry = kind == task::TaskBirthKind::USER;
    frame[21] = is_kernel ? arch::SEG_KERNEL_DATA : arch::SEG_USER_DATA;
    frame[20] = is_kernel ? kernel_stack_top : initial_user_rsp;
    frame[19] = arch::RFLAGS_DEFAULT;
    frame[18] = is_kernel ? arch::SEG_KERNEL_CODE : arch::SEG_USER_CODE;
    frame[17] = is_kernel ? reinterpret_cast<uint64_t>(_task_trampoline)
                          : entry;
    frame[5] = is_kernel ? entry
                         : (is_thread ? entry_arg
                                      : (is_user_entry ? entry : 0));
    if (is_thread) {
        frame[4] = thread_tid;
    }
    context.rsp = reinterpret_cast<uint64_t>(frame);
#elif defined(CONFIG_ARCH_AARCH64)
    // 36 qwords: X0-X30, SP_EL0, ELR_EL1, SPSR_EL1, two padding qwords.
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    uint64_t *frame = reinterpret_cast<uint64_t *>(kernel_stack_top);
    frame -= 36;
    __builtin_memset(frame, 0, 36 * sizeof(uint64_t));
    const bool is_kernel = kind == task::TaskBirthKind::KERNEL;
    const bool is_thread = kind == task::TaskBirthKind::THREAD;
    uint64_t elr = entry;
    uint64_t spsr = 0;
    uint64_t sp_el0 = initial_user_rsp;
    if (is_kernel) {
        elr = reinterpret_cast<uint64_t>(_task_trampoline);
        spsr = 0x345;
        sp_el0 = 0;
        frame[0] = entry;
    } else {
        spsr = 0x0;
        frame[31] = sp_el0;
        frame[0] = is_thread ? entry_arg : 0;
        if (is_thread) {
            frame[1] = thread_tid;
        }
    }
    frame[31] = sp_el0;
    frame[32] = elr;
    frame[33] = spsr;
    context.sp_el0 = reinterpret_cast<uint64_t>(frame);
    context.elr_el1 = elr;
    context.spsr_el1 = spsr;
    context.vector = 0;
    context.error_code = 0;
#elif defined(CONFIG_ARCH_RISCV64)
    // 37 qwords: [1]=SP, [9]=A0, [10]=A1, [31]=SEPC, [32]=SSTATUS.
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    uint64_t *frame = reinterpret_cast<uint64_t *>(kernel_stack_top);
    frame -= 37;
    __builtin_memset(frame, 0, 37 * sizeof(uint64_t));
    const bool is_kernel = kind == task::TaskBirthKind::KERNEL;
    const bool is_thread = kind == task::TaskBirthKind::THREAD;
    constexpr uint64_t kSstatusSpie = 1ULL << 5;
    constexpr uint64_t kSstatusSpp = 1ULL << 8;
    if (is_kernel) {
        frame[31] = reinterpret_cast<uint64_t>(_task_trampoline);
        frame[9] = entry;
        frame[32] = kSstatusSpie | kSstatusSpp;
    } else {
        frame[1] = initial_user_rsp;
        frame[31] = entry;
        frame[32] = kSstatusSpie | (3ULL << 13);
        frame[9] = is_thread ? entry_arg : 0;
        if (is_thread) {
            frame[10] = thread_tid;
        }
    }
    context.sp = reinterpret_cast<uint64_t>(frame);
    context.sepc = frame[31];
#else
    (void)kind;
    (void)entry;
    (void)entry_arg;
    (void)thread_tid;
    (void)initial_user_rsp;
#endif
}

bool TaskControlBlock::reset_to_entry() noexcept {
    task::TaskBirthInfo birth{};
    if (!sched_context_birth_get(*this, birth) || !birth.valid) {
        return false;
    }
    if (state != TaskState::BLOCKED || in_ready_queue_) {
        return false;
    }
    if (Scheduler::is_current_on_any_cpu(this)) {
        return false;
    }
    clear_wait_state_for_reset();
    sched_context_release_scopes_for_reset(*this);
    build_birth_frame(birth.kind, birth.entry_addr, birth.entry_arg,
                      birth.thread_tid, birth.initial_user_rsp);
    sched_context_reset_built(*this);
    return true;
}

void TaskControlBlock::park_reset_receive_locked(uint8_t abort_code) noexcept {
    sched_context_park_reset_sidecar_locked(*this, abort_code);
}

void TaskControlBlock::add_child(TaskControlBlock *child) noexcept {    if (!child)
        return;
    child->next_sibling = first_child;
    child->prev_sibling = nullptr;
    if (first_child)
        first_child->prev_sibling = child;
    first_child = child;
    child->parent_id = id;
    ++num_children;
}

void TaskControlBlock::remove_child(TaskControlBlock *child) noexcept {
    if (!child)
        return;
    bool found = false;
    for (auto *current = first_child; current;
         current = current->next_sibling) {
        if (current == child) {
            found = true;
            break;
        }
    }
    if (!found)
        return;
    if (child->prev_sibling) {
        child->prev_sibling->next_sibling = child->next_sibling;
    } else {
        first_child = child->next_sibling;
    }
    if (child->next_sibling) {
        child->next_sibling->prev_sibling = child->prev_sibling;
    }
    child->parent_id = 0;
    child->prev_sibling = nullptr;
    child->next_sibling = nullptr;
    --num_children;
}

TaskControlBlock *TaskControlBlock::find_child(uint64_t pid) noexcept {
    for (auto *child = first_child; child; child = child->next_sibling) {
        if (child->id == pid)
            return child;
    }
    return nullptr;
}

/// @brief Frees the private stack PDPT and its PD/PT pages allocated during
/// clone().
///        Only frees intermediate page-table pages (PD, PT), not leaf pages
///        (those are freed separately by the user_stack_ loop in cleanup()).
///        The private stack PDPT is an x86_64 (4-level PML4/PDPT/PD/PT)
///        concept; AArch64/RISC-V use different page-table shapes.
#if defined(CONFIG_ARCH_X86_64)
static void free_stack_pdpt(uint64_t pdpt_phys) noexcept {
    constexpr uint64_t PAGE_PRESENT = 1ULL << 0;
    constexpr uint64_t PAGE_HUGE = 1ULL << 7;
    size_t st_pdpt_idx = arch::ArchPageTable::pdpt_index(mem::STACK_VADDR);

    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *pdpt = reinterpret_cast<uint64_t *>(arch::HHDM_OFFSET + pdpt_phys);
    if (!(pdpt[st_pdpt_idx] & PAGE_PRESENT))
        return;

    uint64_t pd_phys = pdpt[st_pdpt_idx] & ~0xFFFULL;
    if (!PMM::is_user_page(pd_phys))
        return;

    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *pd = reinterpret_cast<uint64_t *>(arch::HHDM_OFFSET + pd_phys);
    for (int i = 0; i < 512; ++i) {
        if (!(pd[i] & PAGE_PRESENT))
            continue;
        if (pd[i] & PAGE_HUGE)
            continue; // leaf — already freed by user_stack_ loop
        uint64_t pt_phys = pd[i] & ~0xFFFULL;
        if (!PMM::is_user_page(pt_phys))
            continue;
        PMM::free_page(pt_phys);
    }
    PMM::free_page(pd_phys);
    PMM::free_page(pdpt_phys);
}
#endif // CONFIG_ARCH_X86_64

/// @brief Releases all resources owned by the task.
/// Unlinks from parent's child list, detaches from message-queue blocked lists,
/// closes file descriptors, frees user/kernel stacks, tears down page tables,
/// destroys IPC objects, and notifies the daemon manager. After this call the
/// TCB must not be used except for MemPool::free().
void TaskControlBlock::cleanup() noexcept {
    // Issue #324 Tick 1: NO validate_task_ptr ENSURE here by design —
    // post-snapshot-restore poisoned (0xDD) TCBs legitimately reach this
    // entry and the is_valid skip below is their terminal handler (an
    // ENSURE would fire on the path this guard exists to tolerate).
    if (!TaskControlBlock::is_valid(this)) {
        Logger::raw_write("[CLEANUP] skip poisoned TCB\n");
        kernel::diag::dump_tcb_write_log("[CLEANUP] poisoned TCB");
        return;
    }
    // Issue #373: a fully torn-down TCB must never re-run teardown.
    // Direct re-cleanup (e.g. a double-drain) is a safe no-op; the
    // pinned-deferred case never sets the flag (see complete_teardown).
    if (teardown_completed_) {
        return;
    }
    state = TaskState::REAPED;
    kernel::task_step(kernel::TaskCleanupSteps::Validate); // issue #347 Slice C

    // Issue #41: disarm the watchdog at teardown (bump the generation so
    // a recycled TCB slot can never match a stale expiry).
    wdog_armed = false;
    wdog_expiry_tick = 0;
    ++wdog_gen;
    // F4 INV-ADM-5 (issue #557): death is terminal for the admin latch
    // (see the terminate funnels) — clear every field before
    // complete_teardown so a recycled slot never inherits a stale park.
    // The deadline node was already dropped at suspend/terminate (both
    // membership-guarded); no list work remains here.
    admin_parked = false;
    admin_wake_pending = false;
    admin_stop_requested = false;
    admin_prev_state = static_cast<uint8_t>(AdminPrevState::BLOCKED);
    admin_suspend_tick = 0;
    admin_deadline_ticks = 0;
    admin_wdog_expiry_tick = 0;
    kernel::task_step(kernel::TaskCleanupSteps::WatchdogDisarm); // issue #347 Slice C
    if (wdog_gen == 0)
        wdog_gen = 1;

    // Pinned TCBs are part of the test-isolation baseline (snapshot).
    // Their resources (sporadic_server, kernel stack, page tables) must
    // survive intact — the snapshot restore puts back the original field
    // values, so freeing a pinned task's resources creates dangling
    // pointers.  Skip all teardown; the block itself is also never freed
    // (MemPool::free on a pinned block is a no-op).
    if (kernel::MemPool::is_block_pinned(this))
        return;
    complete_teardown();
}

void TaskControlBlock::complete_teardown() noexcept {
    // Issue #373: deferred tail of cleanup() — runs ExitStats..Finalize
    // exactly as cleanup() would after the pinned check. Only destroy()
    // calls this, only on REAPED-with-resources-pending TCBs (pinned at
    // first destroy, unpinned since). Table removal already happened on
    // the first destroy; the Unregister block below re-runs the idempotent
    // remove path (same as the normal unregister-then-remove_task order).

    // Issue #294: snapshot user-task exit stats before teardown frees
    // anything (post-mortem ring for `monstat user`). Scalar copy only,
    // no allocation, no locks; daemons + kernel tasks excluded inside.
    // Placed after the pinned early-return (baseline never recorded)
    // and before unregister (PIDs still valid for daemon exclusion).
    kernel::idle_record_task_exit(*this, arch::Timer::ticks());
    kernel::task_step(kernel::TaskCleanupSteps::ExitStats); // issue #347 Slice C

    // Unregister from the scheduler's live tables so we never leave a dangling
    // tasks_[]/id_table_ entry that aliases a later allocation (which
    // previously caused add_task to ENSURE on a non-READY state, and a spurious
    // LEAK count). IRQs are disabled around the unregister: with interrupts
    // off, the only possible holder of scheduler_lock_ is the reaper
    // (reap_orphans) running in the current context — which unregisters
    // manually after cleanup() — so unregister_task's try_lock cleanly
    // distinguishes "skip" from "do it", and the timer ISR (on_tick) cannot
    // transiently hold the lock and cause a skip.
    // Issue #665 (INV-665-1): latch the death record BEFORE the unregister
    // below — this is the step that makes a watched TCB unresolvable, so
    // the latch must already be visible.  Delivery runs at the old publish
    // site further below (after removal — never fused-before-removal).
    ipc::DeathNotify::DeathPokes teardown_pokes{};
    Scheduler::latch_task_death(*this, kernel::ipc::DeathCause::Teardown,
                                teardown_pokes);
    {
        arch::IrqGuard irq_guard{};
        Scheduler::unregister_task(*this);
    }
    kernel::task_step(kernel::TaskCleanupSteps::Unregister); // issue #347 Slice C

    // Remove self from parent's child list if we have a parent
    if (parent_id != 0) {
        auto *parent = Scheduler::find_task(parent_id);
        if (parent) {
            parent->remove_child(this);
        }
        parent_id = 0;
    }
    kernel::task_step(kernel::TaskCleanupSteps::ParentUnbind); // issue #347 Slice C

    // Cancel a wheel-armed bounded receive (issue #18) before detaching
    // from queues: an armed timer firing after this TCB is freed would run
    // the callback against poisoned memory (stale fire). The wheel owns
    // its own lock; cleanup() holds no scheduler lock, so cancel() here
    // preserves wake-path lock ordering. Stale handles fail closed.
    if (__atomic_load_n(&recv_timeout_armed, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&recv_timeout_armed, false, __ATOMIC_RELEASE);
        time::TimerWheel::cancel(recv_timeout_handle);
    }

    // Cancel a wheel-armed bounded IRQ wait (issue #47 step-b2): same
    // stale-fire reasoning as the receive cancel above.  The delivery
    // table drain (drain_task, called after cleanup) clears the waiter
    // registration; the arm must die here with the TCB.
    if (__atomic_load_n(&irq_wait_armed, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&irq_wait_armed, false, __ATOMIC_RELEASE);
        time::TimerWheel::cancel(irq_wait_handle);
    }

    // Drain POSIX sleep/timer/timerfd ownership (issue #76): disarm a live
    // nanosleep, free owned timer/timerfd slots, and clear waiter
    // registrations held by this task. Same lock position as the recv
    // cancel above (no scheduler lock held — death-drain §12.3).
    time::PosixTime::drain_owner(*this);
#if CONFIG_TIMER_SRV
    // Issue #241: latch the dead owner for the timer-srv tombstone ring
    // (lock-free write, no IPC — cleanup holds no scheduler lock).
    time::timer_srv::note_dead_owner(static_cast<uint32_t>(id), generation);
#endif
#if CONFIG_SYNC_SRV
    // Issue #565 F12: latch the dead owner for the sync-srv tombstone
    // ring (lock-free write, no IPC — same discipline as the timer-srv
    // latch directly above).
    sync::sync_srv::note_dead_owner(static_cast<uint32_t>(id), generation);
#endif
#if CONFIG_SHM_MGR
    // Issue #567 F14: latch the dead owner for the shm-mgr grant cache
    // and advance the ring epoch (D5: live peers rebind, never read a
    // dead owner's ring). Lock-free, no IPC — cleanup holds no
    // scheduler lock (same discipline as the latches above).
    shm::shm_mgr::note_dead_owner(static_cast<uint32_t>(id), generation);
#endif
#if CONFIG_ENTROPY_SRV
    // Issue #566 F13: latch the dead owner for the entropy-srv budget
    // tombstone ring.  A dead owner's budget row returns to the pool, so
    // the next draw for a recycled id starts from a clean budget.
    // Lock-free, no IPC, no dmesg — cleanup holds no scheduler lock
    // (same discipline as the latches above).
    entropy::entropy_srv::note_dead_owner(static_cast<uint32_t>(id),
                                         generation);
#endif
#if CONFIG_SCHED_POLICY_SRV
    // Issue #568 F15: latch the dead owner for the sched-policy churn-budget
    // tombstone ring. A dead owner's churn-budget row returns to the pool,
    // so the next place for a recycled id starts from a clean budget.
    // Lock-free, no IPC, no dmesg - cleanup holds no scheduler lock (same
    // discipline as the latches above).
    //
    // The uint32_t cast is the wire field width (SchedPolicyRpc carries u32
    // ids, the proc_wire precedent), NOT a task-table index: task ids are
    // monotonic u64 with no reuse (scheduler_id_table.cpp:73-95). A wide id
    // fails closed at the S11 guard in place() before it can reach the
    // proxy, and because ids are never reused a truncated record can never
    // name a recycled live owner.
    sched::sched_policy_srv::note_dead_owner(static_cast<uint32_t>(id),
                                            generation);
#endif
#if CONFIG_LOG_SRV
    // Issue #569 F16: latch the dead owner for the log-srv read-window
    // tombstone ring. The dead owner's read window returns to the pool on
    // the next drain; the drain itself runs in task context.
    // Lock-free, no IPC, no dmesg - cleanup holds no scheduler lock
    // (same discipline as the latches above).
    //
    // The uint32_t cast is the wire field width (LogRpc carries u32 ids,
    // the proc_wire precedent), NOT a task-table index: task ids are
    // monotonic u64 with no reuse (scheduler_id_table.cpp:73-95). A wide id
    // fails closed at the S11 guard in admit_read()/push_record() before it
    // can reach the proxy, and because ids are never reused a truncated
    // record can never name a recycled live owner.
    log_srv::log_srv_note_dead_owner(static_cast<uint32_t>(id), generation);
#endif
    kernel::task_step(kernel::TaskCleanupSteps::TimerDrain); // issue #347 Slice C

    // Remove self from any message queue's blocked-senders list *before*
    // freeing any resources.  If we are blocked on another task's queue
    // (blocked_on_queue != nullptr) we must detach now — otherwise the
    // queue owner's cleanup() will walk a dangling pointer after we are
    // freed and poisoned.
    if (blocked_on_queue &&
        TaskControlBlock::is_kernel_pointer(blocked_on_queue)) {
        auto &q = *blocked_on_queue;
        if (TaskControlBlock::is_valid(q.blocked_senders_head) &&
            q.blocked_senders_head == this) {
            q.blocked_senders_head = blocked_next;
            if (TaskControlBlock::is_valid(q.blocked_senders_tail) &&
                q.blocked_senders_tail == this)
                q.blocked_senders_tail = nullptr;
        } else {
            auto *prev = q.blocked_senders_head;
            while (prev && TaskControlBlock::is_valid(prev) &&
                   prev->blocked_next != this)
                prev = prev->blocked_next;
            if (prev && TaskControlBlock::is_valid(prev)) {
                prev->blocked_next = blocked_next;
                if (q.blocked_senders_tail == this)
                    q.blocked_senders_tail = prev;
            }
        }
        blocked_next = nullptr;
        blocked_on_queue = nullptr;
    }

    // Detach from any sync-object waiter list before freeing the TCB.
    // Semaphore/Mutex/EventGroup/Queue wait paths store a raw TCB in their
    // waiter arrays with no cleanup unlink (v0.3.9 teardown gap); a later
    // post()/unlock()/set_bits()/send()/receive() on a reaped task would feed
    // the freed block to Scheduler::set_task_ready (ready-queue corruption /
    // use-after-free).  Each remove_waiter acquires the object's own lock_ —
    // safe here: cleanup() holds no scheduler lock (see
    // drain_zombie_list/cleanup_step), preserving the lock ordering of the
    // wake paths.  The higher-half range check mirrors the blocked_on_queue
    // validation above (objects live in kernel/HHDM space, never low VA).
    if (waiting_on_mutex &&
        TaskControlBlock::is_kernel_pointer(waiting_on_mutex)) {
        waiting_on_mutex->remove_waiter(*this);
        waiting_on_mutex = nullptr;
    }
    if (waiting_on_semaphore &&
        TaskControlBlock::is_kernel_pointer(waiting_on_semaphore)) {
        waiting_on_semaphore->remove_waiter(*this);
        waiting_on_semaphore = nullptr;
    }
    if (waiting_on_eventgroup &&
        TaskControlBlock::is_kernel_pointer(waiting_on_eventgroup)) {
        waiting_on_eventgroup->remove_waiter(*this);
        waiting_on_eventgroup = nullptr;
    }
    if (waiting_on_queue &&
        TaskControlBlock::is_kernel_pointer(waiting_on_queue)) {
        waiting_on_queue->remove_waiter(*this);
        waiting_on_queue = nullptr;
    }
    kernel::task_step(kernel::TaskCleanupSteps::SyncDetach); // issue #347 Slice C

    // Issue #53: drop a pending JOIN registration held by this task.  A
    // dying joiner must not leave its TCB pointer in the target's join
    // slot: the target's termination handoff would otherwise touch freed
    // memory.  Resolved by id (never a stored pointer); only clears when
    // the slot still names this task (a re-registered joiner wins).
    thread_join_unregister();

    // Notify the daemon manager so registered daemon PIDs are reset to 0.
    // Must run before msg_queue is destroyed so blocked senders get fast-fail
    // instead of blocking on a zombie destination.
    kernel::daemon::notify_death(this->id);

    // Issue #105 Part B + M1/F6 (issue #559): death delivery for the
    // backstop path.  The latch ran before the Unregister block above
    // (INV-665-1 — never fused-before-removal, #593 class); this delivers
    // the collected pokes after the removal.  Exactly-once is guaranteed
    // by the ACTIVE→PENDING slot transition in DeathNotify::latch_death
    // (a repeat delivery finds an empty poke list and emits nothing).
    Scheduler::deliver_task_death(*this, kernel::ipc::DeathCause::Teardown,
                                  teardown_pokes);

    // M13 (#190): release SchedContext sidecar references/pins and birth
    // metadata before the TCB is freed (no scheduler lock held here).
    sched_context_on_tcb_teardown(*this);

    // Issue #226: debugger stop routing — publish the task-death stop
    // event (reserved slot, never dropped) while bindings, Notify, and
    // page tables are still intact, then run the debugger-death fail-safe
    // when the dying task owns debug bindings (fault-stopped targets
    // terminate, cleanly-stopped resume — no orphaned parked tasks).
    // Debugger-death supervision note (#191): a restarted debugd
    // re-attaches explicitly; kernel breakpoint shadows are restored
    // from the authoritative table, never assumed.
    kernel::debug::debug_publish_death(*this);
    kernel::debug::debug_drain_debugger(*this);
    kernel::task_step(kernel::TaskCleanupSteps::Notify); // issue #347 Slice C

    for (size_t i = 0; i < vfs::MAX_FDS; ++i) {
#if CONFIG_VFS_SRV
        if (fd_table.fds[i].used) {
            vfs::fd_release(fd_table, static_cast<int>(i), false);
        }
#else
        if (fd_table.fds[i].used) {
            auto *vn = fd_table.fds[i].vnode;
            if (vn && vfs::vnode_ref_dec(vn)) {
                if (vn->ops->close)
                    vn->ops->close(*vn);
            } else if (vn && !vn->refcount) {
                if (vn->ops->close)
                    vn->ops->close(*vn);
            }
            kernel::test::ResourceTracker::instance().track_fd_remove();
            fd_table.fds[i].used = false;
            fd_table.fds[i].vnode = nullptr;
        }
#endif
    }
    kernel::task_step(kernel::TaskCleanupSteps::VfsDrain); // issue #347 Slice C
#if CONFIG_VFS_SRV
    vfs_srv::vfs_srv_note_dead_owner(static_cast<uint32_t>(id), generation);
    vfs_srv::vfs_srv_on_pd_death(id, generation);
    vfs_chan::vfs_chan_task_died(*this, id, generation);
    vfs_route::vfs_route_task_died(*this, id, generation);
#endif

    // v0.4.0 MP-1: keyed on the authoritative is_user_ flag — a kernel task
    // owns a private kernel-half PML4 but never a user stack.
    // Issue #564, F11 Stage C: a carved child's user stack pages are
    // FrameCap-owned (pinned in the CarveBinding until teardown drain) —
    // PMM::free_page here would double-free them at dispose.  The whole
    // block is skipped for CARVED storage (carved tasks are never thread
    // group members either, so the grouped arm is unreachable too).
    if (is_user_ && user_stack_ &&
        tcb_storage_ != TcbStorage::CARVED) {
        // Issue #53 S1-2: only a window-slot member owns a private stack
        // range in a shared root.  The owner member (user_stack_va_ == 0,
        // joined at spawn) shares its STACK_VADDR range with the group —
        // survivors' copied stack canaries read it — so it neither unmaps
        // nor frees here; the last member's blind free_user_pages walk
        // reclaims the whole root exactly once.
        if (thread_group_ != 0 && user_stack_va_ != 0) {
            // Issue #52: grouped teardown unmaps exactly its own stack
            // pages from the shared root (the thread's window slot), then
            // frees the frames below.
            // Unmapping first keeps the last member's free_user_pages
            // walk from revisiting freed frames.
            // Audit S2-1: the unmap runs under IrqGuard + group guard —
            // the same serial section as the spawn maps, so concurrent
            // create/exit on this root cannot race intermediate-table
            // alloc/free (VMM map/unmap take no locks).
            uint64_t own_stack_va = user_stack_va_ + arch::PAGE_SIZE;
            size_t own_pages =
                (user_stack_size_ + 4095) / arch::PAGE_SIZE;
            {
                arch::IrqGuard thread_unmap_guard{};
                SpinLockGuard<sync::SpinLock> thread_unmap_group(
                    g_thread_group_lock);
                for (size_t own_idx = 0; own_idx < own_pages; ++own_idx) {
                    VMM::unmap_page_in_pml4(
                        own_stack_va + own_idx * arch::PAGE_SIZE,
                        get_page_table());
                }
            }
        }
        if (thread_group_ == 0 || user_stack_va_ != 0) {
            size_t pages = (user_stack_size_ + 4095) / arch::PAGE_SIZE;
            for (size_t i = 0; i < pages; ++i) {
                PMM::free_page(user_stack_ + i * arch::PAGE_SIZE);
            }
        }
        user_stack_ = 0;
    }

    if (stack_phys_) {
        // INV-BUD-9 (#659 fix2): the credit amount is a function of the
        // TCB (live geometry = birth stack size), never a nominal
        // STACK_SIZE. The pre-fix ternary over-credited 12 pages for the
        // priority-1 tier under the harness fallback and simultaneously
        // over-freed 12 PMM pages.
        size_t pages = kstack_pages();
#if defined(CONFIG_DEBUG)
        // Tripwire for any future birth site that sets a slot of a
        // different size than the stack geometry: slot layout is
        // ceil(size/4096)*4096 + 4096 (stack + guard), so the slot
        // derivation must equal kstack_pages() by construction.
        // ENSURE (not ASSERT: ASSERT takes error codes, not conditions;
        // the #if keeps this debug-only, and a mismatch is a broken
        // invariant — halt, never silently credit).
        if (kstack_slot_va_ != 0) {
            ENSURE(((kstack_slot_size_ - 4096) / 4096) == pages);
        }
#endif
        if (kstack_slot_va_) {
            uint64_t slot_va = kstack_slot_va_;
            uint64_t stack_va = slot_va + 4096;
            for (size_t i = 0; i < pages; ++i)
                kslot_backend::unmap_window_page(stack_va +
                                                 i * arch::PAGE_SIZE);
            free_kslot(slot_va, kstack_slot_size_);
        }
        // Free physical pages (no poison — see NOTE).
        // NOTE: 0xDD poison removed — it persists in the freed page and
        // corrupts the next allocation after PMM restore recycles the page.
        // Use-after-free detection relies on TCB magic checks instead.
        for (size_t i = 0; i < pages; ++i)
            PMM::free_page(stack_phys_ + i * arch::PAGE_SIZE);
#if CONFIG_MEMORY_BUDGET
        // INV-BUD-1 (#659) + INV-BUD-9 (#659 fix2): this is the single
        // release for every cleanup()-routed teardown. `pages` comes from
        // kstack_pages() (live geometry = birth stack size), never from a
        // nominal STACK_SIZE; the pre-fix2 ternary over-credited 12 pages
        // for the priority-1 tier under the harness fallback and
        // simultaneously over-freed 12 PMM pages. Any new kernel-stack
        // birth site must reserve, or the budget inflates without bound.
        Scheduler::release_memory_pages(pages);
#endif
        stack_phys_ = 0;
        kernel_stack = nullptr;
        kernel_stack_top = 0;
        kstack_slot_va_ = 0;
        kstack_slot_size_ = 0;
    }
    kernel::task_step(kernel::TaskCleanupSteps::MemFree); // issue #347 Slice C

    if (page_table_) {
        // Free any zero-copy buffers owned by this task before tearing down
        // page tables
        BufferPool::unmap_all(*this);

        // Issue #8: drain the task's user MMIO mappings from the OLD page
        // table BEFORE it is freed - a stored slot pml4 must never be walked
        // after the PML4 (and its PDPT/PD/PT pages) are released.  VMM's
        // map_page_in_pml4 (get_table, create=true) allocates fresh table
        // pages and writes table[index] = new_page; running drain_task after
        // free_user_pages/PMM::free_page would write those entries into freed
        // page-table memory (UAF), exactly the defect the exec-into-current
        // drain was added to prevent (iter-2 S1).  Runs while the mapping's
        // cap reference is still valid (before release_all_objects).
        cap::MmioUserMap::drain_task(*this);
        cap::FrameUserMap::drain_task(*this);
        // Issue #107: drain the pager registry BEFORE free_user_pages — a
        // pager-mapped ledger PTE must never outlive the frames it references
        // (the pager owns the frames; the client's teardown unmaps them first).
        kernel::ipc::PagerRegistry::drain_task(*this);
        // Issue #95: release acquired shared libs BEFORE free_user_pages —
        // shared RO phys lifetime belongs to the cache (refcount); the
        // blind per-pml4 teardown would otherwise double-free it.  The
        // drain unmaps shared RO from this pml4 first.
        kernel::elf::release_task_libs(this);

        // Unconditional teardown (v0.4.0 MP-7): every PML4 is either private
        // (deep-copied or freshly built via clone_kernel_pml4) or the boot
        // kernel PML4; issue #52 threads share their group's root (handled
        // below — the root dies with the last member only).
        // free_user_pages() skips kernel-owned table/data pages via
        // PMM::is_user_page, so a partially deep-copied address space (OOM
        // during clone) is fully reclaimed here — no leak.
        // Issue #271 P1: unmap retained golden pages first so the blind
        // free below skips them (pages owned by mapping tasks, retention
        // decides frees at zero/zero).
        // Issue #53 S1-2: retention unmap is root-scoped, not task-scoped.
        // Threads share their group's root, so unmap_golden's phys-match
        // guard (which assumes private fork-style tables) matches a live
        // survivor's pages: a non-last member must neither unmap the set
        // nor drop the group's single ref.  Private roots unmap here; the
        // last group member unmaps below, just ahead of its root free.
        if (thread_group_ == 0) {
            kernel::elf::ElfLoader::unmap_golden(this);
        }
        if (thread_group_ != 0) {
            // Issue #52: shared-root teardown.  Own stack pages were
            // unmapped + freed above; recycle the window slot, then leave
            // the group.  Only the last member frees the root (audit
            // S1(b)): its free_user_pages walk reclaims the shared
            // TEXT/DATA/HEAP leaves and tables, then the root page and
            // the shared context ID die with it (audit S2-4).
            // Audit S2-1: leave-to-free is atomic under IrqGuard + group
            // guard — no concurrent join/create can observe the
            // zero-count group and build on the root mid-free (VMM and
            // PMM take no group-ordered locks, so the nesting
            // group -> pmm/shootdown has no reverse path).
            bool last_member = false;
            {
                arch::IrqGuard irq_guard{};
                SpinLockGuard<sync::SpinLock> group_guard(
                    g_thread_group_lock);
                if (user_stack_va_ != 0) {
                    thread_stack_slot_free_locked(user_stack_va_);
                    user_stack_va_ = 0;
                }
                uint64_t group_root = 0;
                uint16_t group_pcid = 0;
                last_member = thread_group_leave_locked(
                    *this, group_root, group_pcid);
                if (last_member) {
                    // Issue #53 S1-2: the root dies with us — unmap the
                    // retained set (and drop its single ref) before the
                    // blind free reclaims the shared leaves + tables.
                    kernel::elf::ElfLoader::unmap_golden(this);
                    VMM::free_user_pages(group_root);
                    arch::context_id_free(group_pcid);
                    PMM::free_page(group_root);
                }
            }
            pcid_ = 0;
#if defined(CONFIG_ARCH_X86_64)
            // Threads never allocate a private stack PDPT (fork-only
            // shape): stack_pdpt_phys_ stays 0 by construction.
#endif
            clear_page_table();
            user_stack_size_ = 0;
        } else {
            // Private root: the single releaser (issue #564, F11 Stage
            // C).  CLONE frees the PMM-owned root; CARVED drops links,
            // drains foreign frames and deactivates (caps own the pages).
            release_address_space();
        }
    }
    kernel::task_step(kernel::TaskCleanupSteps::PageTeardown); // issue #347 Slice C

    msg_queue.~MessageQueue();
    kernel::test::ResourceTracker::instance().track_msg_queue_remove();

    notify.~Notify();
    kernel::test::ResourceTracker::instance().track_notify_remove();

    event_group.~EventGroup();
    kernel::task_step(kernel::TaskCleanupSteps::IpcDestroy); // issue #347 Slice C
    kernel::test::ResourceTracker::instance().track_event_group_remove();

    // Release the task's I/O permission bitmap slot (x86_64, issue #3)
    // before tearing down its capability objects.
    arch::iopb_release(*this);
    // Drop the task's capability-grant ledger entries (issue #8).
    arch::iopb_ledger_drop_task(*this);

    // Drain the user-space IRQ delivery table: a dying task must never leave
    // a dangling recipient/waiter (issue #2).  Runs before capability teardown
    // so no slot reference survives into a recycled TCB.
    IrqDelivery::drain_task(*this);

    release_all_objects();
    if (cwd_vnode)
        vfs::vnode_ref_dec(cwd_vnode);
    cwd_vnode = nullptr;
    kernel::task_step(kernel::TaskCleanupSteps::CapRelease); // issue #347 Slice C
    // Issue #542: the single canonical remove — pairs the birth add from
    // init_task_common/clone/spawn_thread for every cleanup() caller. The
    // only other remove is the loader's manual-free bypass
    // (ElfLoader::destroy_completed_tcb), which never runs cleanup().
    kernel::test::ResourceTracker::instance().track_task_remove();
    // If this block was the deadline-monitor task's TCB, clear the scheduler's
    // pointer so s_monitor_task_ can never dangle into a reused block (the
    // on_tick wake path would otherwise write state + enqueue_ready into
    // foreign memory — a corruption time bomb).
#if CONFIG_DEADLINE_MONITOR_TASK
    if (this == Scheduler::get_monitor_task())
        Scheduler::reset_monitor_task();
#endif
    kernel::task_step(kernel::TaskCleanupSteps::Finalize); // issue #347 Slice C
    // Issue #373: teardown ran to completion — any further cleanup() or
    // destroy() on this TCB is a safe no-op, never a re-teardown.
    teardown_completed_ = true;
    // Issue #564, F11 Stage C (INV-CARVE-4): the carved drain is the last
    // statement — after it nothing may read or write `this` (its storage
    // may be gone).  The drain runs only on the destroy-owned tail
    // (teardown_claimed_): waitpid/reaper cleanups run unclaimed and
    // must not free — destroy() or the claimed reaper tail drains.
    // Replay is a generation-mismatch no-op.  The gate covers CARVED
    // storage (composer child) and a CARVED kind on POOL storage (bare-
    // 104-activated task: one-pin binding, drained here so the claimed
    // reaper tail — which frees without destroy() — cannot leak it).
    if ((tcb_storage_ == TcbStorage::CARVED ||
         vspace_kind_ == VspaceKind::CARVED) &&
        teardown_claimed_) {
        const uint64_t drain_pid = id;
        const uint32_t drain_gen = generation;
        cap::CarveBinding::drain_task(drain_pid, drain_gen);
        // Nothing may read or write `this` after this line.
    }
}

} // namespace kernel

// --- Error-returning overloads ---
namespace kernel {

using namespace errors;

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
TaskError TaskControlBlock::create_err(void (*entry)(), uint64_t priority,
                                       uint64_t period_ticks,
                                       TaskControlBlock *&out_tcb) {
    out_tcb = create(entry, priority, period_ticks);
    return out_tcb ? TASK_ERR_OK : TASK_ERR_OOM;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
TaskError TaskControlBlock::create_user_err(void (*entry)(), uint64_t priority,
                                            uint64_t period_ticks,
                                            size_t user_stack_size,
                                            TaskControlBlock *&out_tcb) {
    out_tcb = create_user(entry, priority, period_ticks, user_stack_size);
    return out_tcb ? TASK_ERR_OK : TASK_ERR_OOM;
}

TaskError TaskControlBlock::clone_err(uint64_t *regs,
                                      TaskControlBlock *&out_tcb) {
    out_tcb = clone(regs);
    return out_tcb ? TASK_ERR_OK : TASK_ERR_OOM;
}

// Issue #409: exactly-once teardown ownership. The tick-ISR deferred kill
// and task-context teardown (test end, reaper, drain, waitpid) can both
// reach the same TCB: the loser must skip the ENTIRE teardown including
// the free, and the winner is obliged to complete the full tail (this is
// what refutes the S1 leak objection — the tail is never abandoned, only
// never doubled). The single common exclusion window is interrupts-off:
// the claim is one atomic check-and-set under IrqGuard, consulted by
// every path that frees. The deferred-kill generation snapshot answers
// "same task?" (recycled occupants are rejected before the claim is
// consulted); the claim answers "teardown still unowned?".
bool TaskControlBlock::try_claim_teardown(TaskControlBlock *tcb) noexcept {
    if (!tcb || tcb->magic != TCB_MAGIC)
        return false;
    arch::IrqGuard irq_guard{};
    // Issue #409: reject ONLY a rival in-flight claim. A completed-but-
    // unclaimed tail (waitpid/test cleanup(); delete; flows complete the
    // tail without claiming — the claim is taken at destroy entry) must
    // still proceed to the free; the ISR-side predicate (kill_declined)
    // is where completed_/REAPED/unregistered decline a NEW teardown.
    if (tcb->teardown_claimed_)
        return false;
    tcb->teardown_claimed_ = true;
    return true;
}

void TaskControlBlock::release_teardown_claim(TaskControlBlock *tcb) noexcept {
    if (!tcb || tcb->magic != TCB_MAGIC)
        return;
    arch::IrqGuard irq_guard{};
    tcb->teardown_claimed_ = false;
}

void TaskControlBlock::destroy(TaskControlBlock *tcb) noexcept {
    // Issue #324 Tick 1: tri-state magic contract — TCB_MAGIC (normal),
    // 0 (OOM-path partial TCB, free directly), 0xDD (already freed, skip).
    // No validate_task_ptr ENSURE: states 0/0xDD are legitimate entries.
    if (!tcb)
        return;
    if (tcb->magic == 0) {
        // OOM-path partial TCB: never initialized, never published, so no
        // teardown to own — free directly (unchanged pre-#409 path).
        MemPool::free(tcb);
        return;
    }
    // Issue #409: claim teardown ownership before touching anything. A
    // rival-owned (claimed), completed, or already-freed (0xDD) block is a
    // no-op — the owner completes the full tail exactly once.
    if (!TaskControlBlock::try_claim_teardown(tcb))
        return;
    if (tcb->magic == TCB_MAGIC) {
        // Issue #564, F11 Stage C: capture the carved identity BEFORE any
        // teardown (the drain frees the block — no read after it).
        // `carved` is the storage class (CARVED TCBs are never
        // MemPool-owned); `carved_kind` covers a bare-104-activated POOL
        // task (one-pin binding, drained here so the root pin cannot
        // leak past the MemPool free).
        const bool carved = (tcb->tcb_storage_ == TcbStorage::CARVED);
        const bool carved_kind =
            (tcb->vspace_kind_ == VspaceKind::CARVED);
        const uint64_t saved_pid = tcb->id;
        const uint32_t saved_gen = tcb->generation;
        // If the caller already called cleanup() before destroy, state
        // is REAPED and we must NOT cleanup/remove again — doing so
        // double-frees resources and corrupts the scheduler lists.
        if (tcb->state != TaskState::REAPED) {
            if (carved) {
                // Carved live path: unregister while the block is alive
                // — cleanup() drains (claimed tail) as its last act,
                // so a remove after cleanup would touch freed storage.
                // Unregister is idempotent (complete_teardown re-runs
                // the same path); an unpublished child no-ops here.
                // Issue #665: latch BEFORE the removal (INV-665-1),
                // deliver AFTER (never fused-before-removal, #593 class).
                // The cleanup() backstop below re-enters both harmlessly
                // (no ACTIVE slot remains — empty poke list, no-op).
                ipc::DeathNotify::DeathPokes destroy_pokes{};
                Scheduler::latch_task_death(
                    *tcb, kernel::ipc::DeathCause::Teardown, destroy_pokes);
                Scheduler::remove_task(*tcb);
                Scheduler::deliver_task_death(
                    *tcb, kernel::ipc::DeathCause::Teardown, destroy_pokes);
            }
            tcb->cleanup();
            if (!carved)
                Scheduler::remove_task(*tcb);
        } else if (!tcb->teardown_completed_ &&
                   !kernel::MemPool::is_block_pinned(tcb)) {
            // Issue #373: REAPED-with-resources-pending — the first
            // destroy ran on a pinned TCB (teardown skipped, block kept)
            // and the block has since been unpinned. Complete the
            // deferred resource teardown now. Table removal already
            // happened on the first destroy and the tail's Unregister
            // block is idempotent, so remove_task() must NOT run again.
            tcb->complete_teardown();
        }
        if (carved) {
            // CARVED arm (INV-CARVE-4): the claimed tail above already
            // drained; this replay is a generation-mismatch no-op when
            // it did, and the effective drain when the tail ran
            // unclaimed.  The block is never MemPool-owned.
            // Nothing may read or write `tcb` after this line.
            cap::CarveBinding::drain_task(saved_pid, saved_gen);
            return;
        }
        if (carved_kind) {
            // Bare-104-activated POOL task: the one-pin binding dies
            // with the block (the block itself stays MemPool-owned —
            // drain releases binding pins only, never the TCB).
            cap::CarveBinding::drain_task(saved_pid, saved_gen);
        }
        // Baseline-owned (pinned) blocks are never freed: the snapshot
        // owns the block and restore rewinds it (cleanup() already skips
        // teardown for pinned for the same reason). In production nothing
        // is pinned, so this changes nothing outside tests. Issue
        // #409/#373: a pinned teardown takes nothing — release the claim
        // so the second destroy (unpinned since) re-claims fresh.
        if (kernel::MemPool::is_block_pinned(tcb)) {
            TaskControlBlock::release_teardown_claim(tcb);
            return;
        }
        tcb->magic =
            0; // Prevent double-free if caller re-enters the destroy path
        MemPool::free(tcb);
        return;
    }
    if (tcb->magic == 0)
        MemPool::free(tcb);
    // magic == 0xDD: reaper already freed it — skip silently.
}

void TaskControlBlock::operator delete(void *ptr) noexcept {
    destroy(static_cast<TaskControlBlock *>(ptr));
}

} // namespace kernel
