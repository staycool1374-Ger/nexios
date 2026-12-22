/*
 * NexIOS RTOS — Scheduling contexts (M13, issue #190)
 * Copyright (C) 2026 Arnold Hasshold
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

/// @file sched_context.cpp
/// @brief SchedContext sidecar tables, birth metadata, carved-page hooks,
///        pin registry and post-unlock action runner.

#include <kernel/task/sched_context_internal.hpp>
#include <kernel/task/sched_context.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/ipc/ipc.hpp>
#include <kernel/cap/endpoint.hpp>
#include <kernel/arch/hal/irq_guard.hpp>
#include <kernel/sync/spinlock.hpp>
#include <kernel/sync/spinlock_guard.hpp>
#include <kernel/arch/timer.hpp>
#include <constants.hpp>
#include <assert.hpp>

namespace kernel::sc_detail {

ScTaskState s_sc_tasks[task::kScTaskSlots] = {};
task::TaskBirthInfo s_births[task::kScBirthSlots] = {};

namespace {

struct PinRefEntry {
    uint64_t phys = 0;
    KernelObject *obj = nullptr;
    uint8_t refs = 0;
};

constinit PinRefEntry s_pin_refs[task::kScTaskSlots] = {};
constinit sync::SpinLock s_pin_lock{sync::LockRank::Leaf};
uint64_t s_birth_keys_id[task::kScBirthSlots] = {};
uint64_t s_birth_keys_gen[task::kScBirthSlots] = {};

uint64_t s_owner_overruns = 0;
uint64_t s_stale_next_request_dropped = 0;
uint64_t s_stale_request_purged = 0;
uint64_t s_fault_dropped_full = 0;
uint64_t s_fault_delivered = 0;
uint64_t s_fault_handler_gone = 0;

inline bool load_bool(const bool &field) noexcept {
    return __atomic_load_n(&field, __ATOMIC_ACQUIRE);
}
inline void store_bool(bool &field, bool value) noexcept {
    __atomic_store_n(&field, value, __ATOMIC_RELEASE);
}
inline uint64_t load64(const uint64_t &field) noexcept {
    return __atomic_load_n(&field, __ATOMIC_ACQUIRE);
}
inline void store64(uint64_t &field, uint64_t value) noexcept {
    __atomic_store_n(&field, value, __ATOMIC_RELEASE);
}
inline uint8_t load8(const uint8_t &field) noexcept {
    return __atomic_load_n(&field, __ATOMIC_ACQUIRE);
}
inline void store8(uint8_t &field, uint8_t value) noexcept {
    __atomic_store_n(&field, value, __ATOMIC_RELEASE);
}

} // namespace

ScTaskState *find_slot_by_id_gen(uint64_t task_id, uint64_t task_gen) noexcept {
    for (size_t idx = 0; idx < task::kScTaskSlots; ++idx) {
        ScTaskState &slot = s_sc_tasks[idx];
        if (!load_bool(slot.valid)) {
            continue;
        }
        if (load64(slot.task_id) == task_id &&
            load64(slot.task_gen) == task_gen) {
            return &slot;
        }
    }
    return nullptr;
}

ScTaskState *find_slot_for_task(const TaskControlBlock &t) noexcept {
    return find_slot_by_id_gen(t.id, t.generation);
}

ScTaskState *ensure_slot_locked(TaskControlBlock &t) noexcept {
    ScTaskState *existing = find_slot_by_id_gen(t.id, t.generation);
    if (existing != nullptr) {
        return existing;
    }
    for (size_t idx = 0; idx < task::kScTaskSlots; ++idx) {
        ScTaskState &slot = s_sc_tasks[idx];
        if (load_bool(slot.valid)) {
            continue;
        }
        clear_slot_locked(slot);
        store64(slot.task_id, t.id);
        store64(slot.task_gen, t.generation);
        store_bool(slot.valid, true);
        return &slot;
    }
    return nullptr;
}

void clear_slot_locked(ScTaskState &slot) noexcept {
    store_bool(slot.valid, false);
    store64(slot.task_id, 0);
    store64(slot.task_gen, 0);
    store64(slot.sc_bound_phys, 0);
    store64(slot.sc_held_phys, 0);
    store64(slot.sc_call_phys, 0);
    slot.sc_call_depth = 0;
    slot.sc_callee_id = 0;
    slot.sc_callee_gen = 0;
    slot.sc_owner_pin_phys = 0;
    slot.sc_loan_pin_phys = 0;
    slot.fault_ep_pin = nullptr;
    slot.deferred_pin_count = 0;
    slot.fault_handler_id = 0;
    slot.fault_handler_gen = 0;
    slot.sc_class = SC_CLASS_NORMAL;
    slot.pending_bits = 0;
    slot.wake_flags = 0;
    slot.abort_code = 0;
    slot.fault_attempts = 0;
    slot.wait_scope_cpu = 0;
    slot.trap_scope_cpu = 0;
    slot.purge_sender_id = 0;
    slot.purge_server_id = 0;
    slot.purge_server_gen = 0;
    slot.fault_consumed = 0;
    slot.fault_budget = 0;
    slot.wait_scope_token = 0;
    slot.trap_scope_tag = 0;
    slot.trap_scope_gen = 0;
}

task::SchedContext *payload(uint64_t phys) noexcept {
    if (phys == 0) {
        return nullptr;
    }
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    return reinterpret_cast<task::SchedContext *>(arch::HHDM_OFFSET + phys);
}

bool valid_phys(uint64_t phys) noexcept {
    task::SchedContext *sc = payload(phys);
    if (sc == nullptr) {
        return false;
    }
    if (sc->magic != task::kSchedContextMagic) {
        return false;
    }
    const uint8_t state = load8(sc->state);
    return state <= static_cast<uint8_t>(task::SchedContextState::LOANED);
}

void map_purge_locked(const task::SchedContextFrame &frame) noexcept {
    ScTaskState *callee = find_slot_by_id_gen(frame.callee_id,
                                               frame.callee_gen);
    if (callee == nullptr) {
        return;
    }
    store8(callee->pending_bits,
           static_cast<uint8_t>(load8(callee->pending_bits) |
                                PENDING_PURGE));
    callee->purge_sender_id = frame.donor_id;
    callee->purge_server_id = frame.callee_id;
    callee->purge_server_gen = frame.callee_gen;
}

void post_unlock_run(PostUnlockResult &res) noexcept {
    for (uint8_t idx = 0; idx < res.wake_count; ++idx) {
        TaskControlBlock *task = res.wake_tasks[idx];
        if (task == nullptr || task->magic != TaskControlBlock::TCB_MAGIC) {
            continue;
        }
        if (task->generation != res.wake_gens[idx]) {
            continue;
        }
        if (task->state == TaskState::TERMINATED ||
            task->state == TaskState::REAPED) {
            continue;
        }
        if (!sched_context_mark_ready_guarded(*task)) {
            continue;
        }
        Scheduler::set_task_ready(*task);
    }
    for (uint8_t idx = 0; idx < res.sender_count; ++idx) {
        MessageQueue *queue = res.sender_queues[idx];
        TaskControlBlock *receiver = res.sender_receivers[idx];
        if (queue == nullptr || receiver == nullptr) {
            continue;
        }
        if (receiver->magic != TaskControlBlock::TCB_MAGIC) {
            continue;
        }
        if (queue->blocked_senders_head != nullptr) {
            IPC::wake_sender(*queue, *receiver);
        }
    }
    for (uint8_t idx = 0; idx < res.pins.count; ++idx) {
        release_pin(res.pins.items[idx]);
    }
    if (res.clear_slot != nullptr) {
        clear_slot_locked(*static_cast<ScTaskState *>(res.clear_slot));
        res.clear_slot = nullptr;
    }
}

void note_owner_overrun() noexcept {
    __atomic_fetch_add(&s_owner_overruns, 1, __ATOMIC_RELAXED);
}
void note_stale_request_purged() noexcept {
    __atomic_fetch_add(&s_stale_request_purged, 1, __ATOMIC_RELAXED);
}
void note_fault_dropped_full() noexcept {
    __atomic_fetch_add(&s_fault_dropped_full, 1, __ATOMIC_RELAXED);
}
void note_fault_delivered() noexcept {
    __atomic_fetch_add(&s_fault_delivered, 1, __ATOMIC_RELAXED);
}
void note_fault_handler_gone() noexcept {
    __atomic_fetch_add(&s_fault_handler_gone, 1, __ATOMIC_RELAXED);
}

void release_pin(const PinRelease &pr) noexcept {
    if (pr.kind == PIN_ENDPOINT) {
        if (pr.ptr != nullptr) {
            auto *ep = static_cast<cap::Endpoint *>(pr.ptr);
            ep->release();
        }
        return;
    }
    KernelObject *obj = nullptr;
    {
        arch::IrqGuard irq_guard{};
        SpinLockGuard<sync::SpinLock> guard(s_pin_lock);
        for (size_t idx = 0; idx < task::kScTaskSlots; ++idx) {
            PinRefEntry &entry = s_pin_refs[idx];
            if (entry.refs == 0 || entry.phys != pr.phys) {
                continue;
            }
            obj = entry.obj;
            --entry.refs;
            if (entry.refs == 0) {
                entry.obj = nullptr;
                entry.phys = 0;
            }
            break;
        }
    }
    if (obj != nullptr) {
        obj->release();
    }
}

bool pin_acquire_sc(uint64_t phys, KernelObject *obj) noexcept {
    if (phys == 0) {
        return false;
    }
    if (obj == nullptr) {
        return true;
    }
    if (!obj->acquire()) {
        return false;
    }
    arch::IrqGuard irq_guard{};
    SpinLockGuard<sync::SpinLock> guard(s_pin_lock);
    for (size_t idx = 0; idx < task::kScTaskSlots; ++idx) {
        PinRefEntry &entry = s_pin_refs[idx];
        if (entry.refs == 0) {
            entry.phys = phys;
            entry.obj = obj;
            entry.refs = 1;
            return true;
        }
        if (entry.phys == phys) {
            ++entry.refs;
            return true;
        }
    }
    obj->release();
    return false;
}

bool has_live_sc_reference(uint64_t phys) noexcept {
    if (phys == 0) {
        return false;
    }
    {
        arch::IrqGuard irq_guard{};
        SpinLockGuard<sync::SpinLock> guard(s_pin_lock);
        for (size_t idx = 0; idx < task::kScTaskSlots; ++idx) {
            if (s_pin_refs[idx].refs != 0 &&
                s_pin_refs[idx].phys == phys) {
                return true;
            }
        }
    }
    for (size_t idx = 0; idx < task::kScTaskSlots; ++idx) {
        const ScTaskState &slot = s_sc_tasks[idx];
        if (!load_bool(slot.valid)) {
            continue;
        }
        if (load64(slot.sc_bound_phys) == phys ||
            load64(slot.sc_held_phys) == phys ||
            load64(slot.sc_call_phys) == phys ||
            load64(slot.sc_owner_pin_phys) == phys ||
            load64(slot.sc_loan_pin_phys) == phys) {
            return true;
        }
    }
    return false;
}

void ensure_sc_payload_init(uint64_t phys) noexcept {
    task::SchedContext *sc = payload(phys);
    if (sc == nullptr) {
        return;
    }
    if (sc->magic != task::kSchedContextMagic) {
        sched_context_page_init(phys);
    }
}

void park_reset_receive_locked(TaskControlBlock &t, uint8_t abort_code,
                               PostUnlockResult *res) noexcept {
    (void)res;
    Scheduler::dequeue_ready(t);
    ENSURE(!t.in_ready_queue_);
    t.state = TaskState::BLOCKED;
    t.blocked_in_recv = true;
    Scheduler::note_block_transition("schedctx_park_reset", &t);
    __atomic_store_n(&t.reply_wait, false, __ATOMIC_RELEASE);
    t.reply_wait_dest_id = 0;
    t.reply_wait_dest_gen = 0;
    t.reply_ticket = 0;
    t.blocked_on_queue = nullptr;
    ScTaskState *slot = find_slot_for_task(t);
    if (slot != nullptr) {
        store8(slot->pending_bits,
               static_cast<uint8_t>(load8(slot->pending_bits) |
                                    PENDING_RESET));
        store64(slot->sc_held_phys, 0);
        store64(slot->sc_call_phys, 0);
        slot->sc_call_depth = 0;
        slot->sc_callee_id = 0;
        slot->sc_callee_gen = 0;
        if (abort_code != 0) {
            store8(slot->abort_code, abort_code);
        }
    }
}

void run_post_unlocked(PostUnlockResult &res) noexcept {
    post_unlock_run(res);
}

} // namespace kernel::sc_detail

namespace kernel {

using namespace sc_detail;

void sched_context_init() noexcept {
    for (size_t idx = 0; idx < task::kScTaskSlots; ++idx) {
        clear_slot_locked(s_sc_tasks[idx]);
    }
    for (size_t idx = 0; idx < task::kScBirthSlots; ++idx) {
        s_births[idx] = task::TaskBirthInfo{};
        s_births[idx].valid = false;
        s_births[idx].kind = task::TaskBirthKind::NONE;
        s_birth_keys_id[idx] = 0;
        s_birth_keys_gen[idx] = 0;
    }
    s_owner_overruns = 0;
    s_stale_next_request_dropped = 0;
    s_stale_request_purged = 0;
    s_fault_dropped_full = 0;
    s_fault_delivered = 0;
    s_fault_handler_gone = 0;
}

// ---------------------------------------------------------------------------
// Birth metadata
// ---------------------------------------------------------------------------

namespace {

size_t find_birth_slot(uint64_t task_id, uint64_t task_gen,
                       bool create) noexcept {
    size_t free_idx = task::kScBirthSlots;
    for (size_t idx = 0; idx < task::kScBirthSlots; ++idx) {
        const bool valid = __atomic_load_n(&s_births[idx].valid,
                                           __ATOMIC_ACQUIRE);
        if (valid && s_birth_keys_id[idx] == task_id &&
            s_birth_keys_gen[idx] == task_gen) {
            return idx;
        }
        if (!valid && free_idx == task::kScBirthSlots) {
            free_idx = idx;
        }
    }
    if (!create || free_idx >= task::kScBirthSlots) {
        return task::kScBirthSlots;
    }
    s_birth_keys_id[free_idx] = task_id;
    s_birth_keys_gen[free_idx] = task_gen;
    return free_idx;
}

} // namespace

void sched_context_birth_note(TaskControlBlock &t, task::TaskBirthKind kind,
                              uint64_t entry_addr, uint64_t entry_arg,
                              uint64_t thread_tid, uint64_t initial_user_rsp,
                              bool entry_is_user) noexcept {
    task::TaskBirthInfo info{};
    info.valid = (kind != task::TaskBirthKind::NONE);
    info.kind = kind;
    info.entry_addr = entry_addr;
    info.entry_arg = entry_arg;
    info.thread_tid = thread_tid;
    info.initial_user_rsp = initial_user_rsp;
    info.entry_is_user = entry_is_user;
    const size_t idx = find_birth_slot(t.id, t.generation, info.valid);
    if (idx >= task::kScBirthSlots) {
        return;
    }
    __atomic_store_n(&s_births[idx].valid, false, __ATOMIC_RELEASE);
    s_births[idx] = info;
    __atomic_store_n(&s_births[idx].valid, info.valid, __ATOMIC_RELEASE);
}

bool sched_context_birth_get(const TaskControlBlock &t,
                             task::TaskBirthInfo &out) noexcept {
    out = task::TaskBirthInfo{};
    out.kind = task::TaskBirthKind::NONE;
    const size_t idx = find_birth_slot(t.id, t.generation, false);
    if (idx >= task::kScBirthSlots) {
        return false;
    }
    if (!__atomic_load_n(&s_births[idx].valid, __ATOMIC_ACQUIRE)) {
        return false;
    }
    out = s_births[idx];
    return out.valid;
}

void sched_context_birth_clear(const TaskControlBlock &t) noexcept {
    const size_t idx = find_birth_slot(t.id, t.generation, false);
    if (idx >= task::kScBirthSlots) {
        return;
    }
    __atomic_store_n(&s_births[idx].valid, false, __ATOMIC_RELEASE);
    s_births[idx].kind = task::TaskBirthKind::NONE;
}

void sched_context_birth_copy(const TaskControlBlock &parent,
                              TaskControlBlock &child) noexcept {
    task::TaskBirthInfo info{};
    if (!sched_context_birth_get(parent, info) || !info.valid) {
        sched_context_birth_note(child, task::TaskBirthKind::NONE, 0, 0, 0,
                                 0, false);
        return;
    }
    sched_context_birth_note(child, info.kind, info.entry_addr,
                             info.entry_arg, info.thread_tid,
                             info.initial_user_rsp, info.entry_is_user);
}

void sched_context_reset_built(TaskControlBlock &t) noexcept {
    ScTaskState *slot = find_slot_for_task(t);
    if (slot == nullptr) {
        return;
    }
    uint8_t bits = load8(slot->pending_bits);
    bits &= static_cast<uint8_t>(~PENDING_RESET);
    bits |= PENDING_RESET_WAKE;
    store8(slot->pending_bits, bits);
    store8(slot->abort_code, 0);
}

void sched_context_note_wait_scope_enter(TaskControlBlock &t,
                                         uint64_t token) noexcept {
    ScTaskState *slot = find_slot_for_task(t);
    if (slot == nullptr) {
        return;
    }
    slot->wait_scope_cpu = static_cast<uint8_t>(arch::cpu_index());
    slot->wait_scope_token = token;
    store8(slot->pending_bits,
           static_cast<uint8_t>(load8(slot->pending_bits) |
                                PENDING_WAIT_TOKEN_LIVE));
}

void sched_context_note_wait_scope_exit(TaskControlBlock &t,
                                        uint64_t token) noexcept {
    ScTaskState *slot = find_slot_for_task(t);
    if (slot == nullptr) {
        return;
    }
    if (slot->wait_scope_token != token) {
        return;
    }
    slot->wait_scope_token = 0;
    slot->wait_scope_cpu = 0;
    store8(slot->pending_bits,
           static_cast<uint8_t>(load8(slot->pending_bits) &
                                ~PENDING_WAIT_TOKEN_LIVE));
}

void sched_context_note_trap_scope_enter(TaskControlBlock &t,
                                         uint64_t tag) noexcept {
    ScTaskState *slot = find_slot_for_task(t);
    if (slot == nullptr) {
        return;
    }
    slot->trap_scope_cpu = static_cast<uint8_t>(arch::cpu_index());
    slot->trap_scope_gen = t.generation;
    slot->trap_scope_tag = tag;
}

void sched_context_note_trap_scope_exit(TaskControlBlock &t,
                                        uint64_t tag) noexcept {
    ScTaskState *slot = find_slot_for_task(t);
    if (slot == nullptr) {
        return;
    }
    if (slot->trap_scope_tag != tag) {
        return;
    }
    slot->trap_scope_tag = 0;
    slot->trap_scope_cpu = 0;
    slot->trap_scope_gen = 0;
}

uint8_t sched_context_take_abort_code(TaskControlBlock &t) noexcept {
    ScTaskState *slot = find_slot_for_task(t);
    if (slot == nullptr) {
        return 0;
    }
    return static_cast<uint8_t>(
        __atomic_exchange_n(&slot->abort_code, static_cast<uint8_t>(0),
                            __ATOMIC_ACQ_REL));
}

uint8_t sched_context_peek_abort_code(const TaskControlBlock &t) noexcept {
    const ScTaskState *slot = find_slot_for_task(t);
    if (slot == nullptr) {
        return 0;
    }
    return load8(slot->abort_code);
}

namespace {
bool take_pending_bit(TaskControlBlock &t, uint8_t bit) noexcept {
    ScTaskState *slot = find_slot_for_task(t);
    if (slot == nullptr) {
        return false;
    }
    uint8_t bits = load8(slot->pending_bits);
    while ((bits & bit) != 0) {
        if (__atomic_compare_exchange_n(&slot->pending_bits, &bits,
                                        static_cast<uint8_t>(bits & ~bit),
                                        false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
            return true;
        }
    }
    return false;
}
} // namespace

bool sched_context_take_peer_overrun(TaskControlBlock &t) noexcept {
    return take_pending_bit(t, PENDING_PEER_OVERRUN);
}

bool sched_context_take_sc_revoked(TaskControlBlock &t) noexcept {
    return take_pending_bit(t, PENDING_SC_REVOKED);
}

void sched_context_clear_client_wait(TaskControlBlock &t) noexcept {
    ScTaskState *slot = find_slot_for_task(t);
    if (slot == nullptr) {
        return;
    }
    __atomic_and_fetch(&slot->wake_flags,
                       static_cast<uint8_t>(~WAKE_REPLY_DEFERRED),
                       __ATOMIC_ACQ_REL);
    (void)sched_context_take_abort_code(t);
}

SchedContextStats sched_context_stats() noexcept {
    SchedContextStats out{};
    out.owner_overruns = __atomic_load_n(&s_owner_overruns, __ATOMIC_RELAXED);
    out.stale_next_request_dropped =
        __atomic_load_n(&s_stale_next_request_dropped, __ATOMIC_RELAXED);
    out.stale_request_purged =
        __atomic_load_n(&s_stale_request_purged, __ATOMIC_RELAXED);
    out.fault_dropped_full =
        __atomic_load_n(&s_fault_dropped_full, __ATOMIC_RELAXED);
    out.fault_delivered =
        __atomic_load_n(&s_fault_delivered, __ATOMIC_RELAXED);
    out.fault_handler_gone =
        __atomic_load_n(&s_fault_handler_gone, __ATOMIC_RELAXED);
    return out;
}

void sched_context_snapshot_drain() noexcept {
    __atomic_store_n(&s_owner_overruns, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_stale_next_request_dropped, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_stale_request_purged, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_fault_dropped_full, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_fault_delivered, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_fault_handler_gone, 0, __ATOMIC_RELAXED);
}

void sched_context_snapshot_reset() noexcept {
    sched_context_init();
}

// ---------------------------------------------------------------------------
// Carved page hooks
// ---------------------------------------------------------------------------

void sched_context_page_init(uint64_t phys) noexcept {
    task::SchedContext *sc = payload(phys);
    if (sc == nullptr) {
        return;
    }
    __builtin_memset(sc, 0, sizeof(task::SchedContext));
    sc->magic = task::kSchedContextMagic;
    sc->state = static_cast<uint8_t>(task::SchedContextState::UNCONFIGURED);
}

bool sched_context_page_valid(uint64_t phys) noexcept {
    return valid_phys(phys);
}

bool sched_context_page_pinned_or_live(uint64_t phys) noexcept {
    return has_live_sc_reference(phys);
}

void sched_context_page_invalidate(uint64_t phys) noexcept {
    task::SchedContext *sc = payload(phys);
    if (sc == nullptr || sc->magic != task::kSchedContextMagic) {
        return;
    }
    __atomic_store_n(&sc->state,
                     static_cast<uint8_t>(task::SchedContextState::DEAD),
                     __ATOMIC_RELEASE);
    sc->holder_id = 0;
    sc->holder_gen = 0;
    sc->bound_id = 0;
    sc->bound_gen = 0;
    sc->depth = 0;
    sc->return_pending = 0;
    sc->exhausted_owner = 0;
}

// Internal helpers used by sched_context_internal.hpp consumers.
void *sched_context_find_slot_locked(uint64_t task_id,
                                     uint64_t task_gen) noexcept {
    return find_slot_by_id_gen(task_id, task_gen);
}

void sched_context_park_reset_sidecar_locked(TaskControlBlock &t,
                                             uint8_t abort_code) noexcept {
    park_reset_receive_locked(t, abort_code, nullptr);
}

bool sched_context_inbox_empty_trylock(MessageQueue &q) noexcept {
    if (!q.lock_.try_lock()) {
        return false;
    }
    const bool empty = __atomic_load_n(&q.count, __ATOMIC_RELAXED) == 0;
    q.lock_.unlock();
    return empty;
}

uint64_t sched_context_held_priority(const TaskControlBlock *t) noexcept {
    if (t == nullptr) {
        return 0;
    }
    const ScTaskState *slot = find_slot_for_task(*t);
    if (slot == nullptr) {
        return t->priority;
    }
    const uint64_t held = load64(slot->sc_held_phys);
    const uint64_t bound = load64(slot->sc_bound_phys);
    if (held == 0 && bound == 0) {
        return t->priority;
    }
    const uint64_t phys = held != 0 ? held : bound;
    const task::SchedContext *sc = payload(phys);
    if (sc == nullptr || sc->magic != task::kSchedContextMagic) {
        return t->priority;
    }
    if (__atomic_load_n(&sc->exhausted_owner, __ATOMIC_ACQUIRE) != 0) {
        return task::kSchedContextExhaustedPriority;
    }
    const uint64_t prio = __atomic_load_n(&sc->priority, __ATOMIC_ACQUIRE);
    return prio != 0 ? prio : t->priority;
}

uint64_t sched_context_effective_priority(
    const TaskControlBlock *t) noexcept {
    return sched_context_held_priority(t);
}

bool sched_context_is_passive_unrunnable(
    const TaskControlBlock &t) noexcept {
    const ScTaskState *slot = find_slot_for_task(t);
    if (slot == nullptr) {
        return false;
    }
    if (load8(slot->sc_class) != SC_CLASS_PASSIVE) {
        return false;
    }
    return load64(slot->sc_held_phys) == 0;
}

bool sched_context_forbids_blocking_wait(const TaskControlBlock *t) noexcept {
    if (t == nullptr) {
        return false;
    }
    const ScTaskState *slot = find_slot_for_task(*t);
    if (slot == nullptr) {
        return false;
    }
    if (load8(slot->sc_class) == SC_CLASS_PASSIVE) {
        return true;
    }
    if (load64(slot->sc_held_phys) != 0 || load64(slot->sc_call_phys) != 0) {
        return true;
    }
    const uint8_t bits = load8(slot->pending_bits);
    if ((bits & PENDING_RESET) != 0) {
        return true;
    }
    return load8(slot->abort_code) != 0;
}

bool sched_context_task_has_sc(const TaskControlBlock *t) noexcept {
    if (t == nullptr) {
        return false;
    }
    const ScTaskState *slot = find_slot_for_task(*t);
    if (slot == nullptr) {
        return false;
    }
    return load64(slot->sc_bound_phys) != 0 ||
           load64(slot->sc_held_phys) != 0 ||
           load64(slot->sc_call_phys) != 0 ||
           load64(slot->sc_loan_pin_phys) != 0 ||
           load64(slot->sc_owner_pin_phys) != 0 ||
           slot->fault_ep_pin != nullptr;
}

bool sched_context_mark_ready_guarded(const TaskControlBlock &t) noexcept {
    return !sched_context_is_passive_unrunnable(t);
}

bool sched_context_controls_priority(const TaskControlBlock *t) noexcept {
    if (t == nullptr) {
        return false;
    }
    const ScTaskState *slot = find_slot_for_task(*t);
    if (slot == nullptr) {
        return false;
    }
    const uint64_t held = load64(slot->sc_held_phys);
    const uint64_t bound = load64(slot->sc_bound_phys);
    if (held == 0 && bound == 0) {
        return false;
    }
    const task::SchedContext *sc = payload(held != 0 ? held : bound);
    return sc != nullptr && sc->magic == task::kSchedContextMagic;
}

bool sched_context_running_holds_sc(const TaskControlBlock *t) noexcept {
    if (t == nullptr) {
        return false;
    }
    const ScTaskState *slot = find_slot_for_task(*t);
    if (slot == nullptr) {
        return false;
    }
    if (load64(slot->sc_held_phys) == 0) {
        return false;
    }
    const task::SchedContext *sc = payload(load64(slot->sc_held_phys));
    if (sc == nullptr || sc->magic != task::kSchedContextMagic) {
        return false;
    }
    const uint8_t state = load8(sc->state);
    return state == static_cast<uint8_t>(task::SchedContextState::BOUND) ||
           state == static_cast<uint8_t>(task::SchedContextState::DONATED) ||
           state == static_cast<uint8_t>(task::SchedContextState::LOANED);
}

bool sched_context_target_is_passive(const TaskControlBlock *t) noexcept {
    if (t == nullptr) {
        return false;
    }
    const ScTaskState *slot = find_slot_for_task(*t);
    if (slot == nullptr) {
        return false;
    }
    return load8(slot->sc_class) == SC_CLASS_PASSIVE;
}

bool sched_context_plain_send_passive_allowed(
    const TaskControlBlock *dest) noexcept {
    if (dest == nullptr) {
        return true;
    }
    if (!sched_context_target_is_passive(dest)) {
        return true;
    }
    const ScTaskState *slot = find_slot_for_task(*dest);
    if (slot == nullptr) {
        return false;
    }
    if (load64(slot->sc_held_phys) == 0) {
        return false;
    }
    const uint64_t held = load64(slot->sc_held_phys);
    const task::SchedContext *sc = payload(held);
    if (sc == nullptr || sc->magic != task::kSchedContextMagic) {
        return false;
    }
    if (load8(sc->state) !=
        static_cast<uint8_t>(task::SchedContextState::LOANED)) {
        return false;
    }
    if (sc->holder_id != dest->id ||
        sc->holder_gen != static_cast<uint32_t>(dest->generation)) {
        return false;
    }
    if (sc->depth != 1) {
        return false;
    }
    if (sc->stack[0].donor_id != 0 || sc->stack[0].donor_gen != 0) {
        return false;
    }
    if (__atomic_load_n(&sc->return_pending, __ATOMIC_ACQUIRE) != 0) {
        return false;
    }
    return true;
}

bool sched_context_call_send_passive_allowed(
    const TaskControlBlock *dest, const TaskControlBlock *caller) noexcept {
    if (dest == nullptr || caller == nullptr) {
        return false;
    }
    if (!sched_context_target_is_passive(dest)) {
        return true;
    }
    const ScTaskState *slot = find_slot_for_task(*dest);
    if (slot == nullptr) {
        return false;
    }
    const uint64_t held = load64(slot->sc_held_phys);
    if (held == 0 || !valid_phys(held)) {
        return false;
    }
    const task::SchedContext *sc = payload(held);
    if (sc == nullptr || sc->magic != task::kSchedContextMagic) {
        return false;
    }
    if (load8(sc->state) !=
        static_cast<uint8_t>(task::SchedContextState::DONATED)) {
        return false;
    }
    if (sc->holder_id != dest->id ||
        sc->holder_gen != static_cast<uint32_t>(dest->generation)) {
        return false;
    }
    if (sc->depth == 0 || sc->depth > task::kSchedContextMaxChainDepth) {
        return false;
    }
    const task::SchedContextFrame &top =
        sc->stack[static_cast<uint8_t>(sc->depth - 1)];
    if (top.callee_id != dest->id ||
        top.callee_gen != static_cast<uint32_t>(dest->generation)) {
        return false;
    }
    return top.donor_id == caller->id &&
           top.donor_gen == static_cast<uint32_t>(caller->generation);
}

bool sched_context_return_pending(const TaskControlBlock *t) noexcept {
    if (t == nullptr) {
        return false;
    }
    const ScTaskState *slot = find_slot_for_task(*t);
    if (slot == nullptr) {
        return false;
    }
    const uint64_t held = load64(slot->sc_held_phys);
    if (held == 0) {
        return false;
    }
    const task::SchedContext *sc = payload(held);
    if (sc == nullptr || sc->magic != task::kSchedContextMagic) {
        return false;
    }
    return __atomic_load_n(&sc->return_pending, __ATOMIC_ACQUIRE) != 0;
}

bool sched_context_is_explicit_loan(const TaskControlBlock *t) noexcept {
    if (t == nullptr) {
        return false;
    }
    const ScTaskState *slot = find_slot_for_task(*t);
    if (slot == nullptr) {
        return false;
    }
    const uint64_t held = load64(slot->sc_held_phys);
    if (held == 0) {
        return false;
    }
    const task::SchedContext *sc = payload(held);
    if (sc == nullptr || sc->magic != task::kSchedContextMagic) {
        return false;
    }
    if (load8(sc->state) !=
        static_cast<uint8_t>(task::SchedContextState::LOANED)) {
        return false;
    }
    return sc->depth == 1 && sc->stack[0].donor_id == 0;
}

} // namespace kernel
