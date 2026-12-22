/*
 * NexIOS RTOS — Scheduling contexts (M13, issue #190)
 * Copyright (C) 2026 Arnold Hasshold
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

/// @file scheduler_schedctx.cpp
/// @brief SchedContext scheduler integration: disjoint lock-free readers
///        and lock-taking wrappers, bind/unbind/donation, return-on-reply,
///        chain unwind/purge, fault delivery, tick scan tuning, and death/
///        revoke/teardown hooks.

#include <kernel/task/sched_context_internal.hpp>
#include <kernel/task/sched_context_hooks.hpp>
#include <kernel/task/sched_context.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/scheduler_lock_guard.hpp>
#include <kernel/ipc/ipc.hpp>
#include <kernel/cap/carved_object.hpp>
#include <kernel/cap/endpoint.hpp>
#include <kernel/arch/timer.hpp>
#include <kernel/arch/hal/irq_guard.hpp>
#include <kernel/arch/cpu_context.hpp>
#include <kernel/sync/spinlock_guard.hpp>
#include <constants.hpp>
#include <assert.hpp>

namespace kernel {

using namespace sc_detail;

namespace {

constexpr uint64_t kScFaultVersion = 1;
constexpr uint8_t kScopeTokenSlots = CONFIG_MAX_CPUS;
uint64_t s_wait_token_seq[kScopeTokenSlots] = {};
uint64_t s_trap_token_seq[kScopeTokenSlots] = {};
uint64_t s_wait_live_token[kScopeTokenSlots] = {};
uint64_t s_trap_live_token[kScopeTokenSlots] = {};

inline uint64_t sat_inc(uint64_t &value) noexcept {
    if (value != ~0ULL) {
        ++value;
    }
    return value;
}

inline uint64_t load64f(const uint64_t &field) noexcept {
    return __atomic_load_n(&field, __ATOMIC_ACQUIRE);
}
inline void store64f(uint64_t &field, uint64_t value) noexcept {
    __atomic_store_n(&field, value, __ATOMIC_RELEASE);
}
inline uint8_t load8f(const uint8_t &field) noexcept {
    return __atomic_load_n(&field, __ATOMIC_ACQUIRE);
}
inline void store8f(uint8_t &field, uint8_t value) noexcept {
    __atomic_store_n(&field, value, __ATOMIC_RELEASE);
}
inline bool loadbf(const bool &field) noexcept {
    return __atomic_load_n(&field, __ATOMIC_ACQUIRE);
}

bool task_live(const TaskControlBlock &t) noexcept {
    if (t.magic != TaskControlBlock::TCB_MAGIC) {
        return false;
    }
    return t.state != TaskState::TERMINATED && t.state != TaskState::REAPED;
}

TaskControlBlock *find_live_task_gen(uint64_t id, uint32_t gen,
                                     const TaskControlBlock *exclude) noexcept {
    if (exclude != nullptr && exclude->id == id &&
        exclude->generation == gen) {
        return nullptr;
    }
    TaskControlBlock *task = Scheduler::find_task(id);
    if (task == nullptr || task->magic != TaskControlBlock::TCB_MAGIC) {
        return nullptr;
    }
    if (task->generation != gen) {
        return nullptr;
    }
    if (task->state == TaskState::TERMINATED ||
        task->state == TaskState::REAPED) {
        return nullptr;
    }
    return task;
}

void local_wake_locked(TaskControlBlock *task) noexcept {
    if (task == nullptr || task->magic != TaskControlBlock::TCB_MAGIC) {
        return;
    }
    if (task->state == TaskState::TERMINATED ||
        task->state == TaskState::REAPED) {
        return;
    }
    if (!sched_context_mark_ready_guarded(*task)) {
        return;
    }
    if (Scheduler::admin_absorb_wake(*task)) {
        return;
    }
    if (Scheduler::queue_target(*task) != Scheduler::sched_cpu()) {
        return;
    }
    if (task->state == TaskState::BLOCKED ||
        task->state == TaskState::READY) {
        task->state = TaskState::READY;
        Scheduler::enqueue_ready(*task);
    }
}

void process_tick_wakes(PostUnlockResult &res) noexcept {
    for (uint8_t idx = 0; idx < res.wake_count; ++idx) {
        TaskControlBlock *task = res.wake_tasks[idx];
        if (task == nullptr) {
            continue;
        }
        if (task->generation != res.wake_gens[idx]) {
            continue;
        }
        local_wake_locked(task);
    }
    res.wake_count = 0;
    res.sender_count = 0;
    // ISR paths never free pins; defer any collected pins to slots.
    res.pins.count = 0;
}

void defer_pin_to_slot(ScTaskState &slot, uint8_t kind, void *ptr,
                       uint64_t phys, uint32_t gen) noexcept {
    if (slot.deferred_pin_count >= 4) {
        return;
    }
    PinRelease &item = slot.deferred_pins[slot.deferred_pin_count++];
    item.kind = kind;
    item.ptr = ptr;
    item.phys = phys;
    item.gen = gen;
    store8f(slot.pending_bits,
            static_cast<uint8_t>(load8f(slot.pending_bits) |
                                 PENDING_PIN_RELEASE));
}

void collect_slot_pins(ScTaskState &slot, PostUnlockResult &res) noexcept {
    if (slot.sc_owner_pin_phys != 0) {
        res.add_pin(PIN_OWNER_PHYS, nullptr, slot.sc_owner_pin_phys,
                    static_cast<uint32_t>(slot.task_gen));
        slot.sc_owner_pin_phys = 0;
    }
    if (slot.sc_loan_pin_phys != 0) {
        res.add_pin(PIN_LOAN_PHYS, nullptr, slot.sc_loan_pin_phys,
                    static_cast<uint32_t>(slot.task_gen));
        slot.sc_loan_pin_phys = 0;
    }
    if (slot.fault_ep_pin != nullptr) {
        res.add_pin(PIN_ENDPOINT, slot.fault_ep_pin, 0,
                    static_cast<uint32_t>(slot.task_gen));
        slot.fault_ep_pin = nullptr;
    }
    slot.fault_handler_id = 0;
    slot.fault_handler_gen = 0;
    for (uint8_t idx = 0; idx < slot.deferred_pin_count; ++idx) {
        res.pins.add(slot.deferred_pins[idx]);
    }
    slot.deferred_pin_count = 0;
    store8f(slot.pending_bits,
            static_cast<uint8_t>(load8f(slot.pending_bits) &
                                 ~PENDING_PIN_RELEASE));
}

void drain_deferred_pins(ScTaskState &slot, PostUnlockResult &res) noexcept {
    for (uint8_t idx = 0; idx < slot.deferred_pin_count; ++idx) {
        res.pins.add(slot.deferred_pins[idx]);
    }
    slot.deferred_pin_count = 0;
    store8f(slot.pending_bits,
            static_cast<uint8_t>(load8f(slot.pending_bits) &
                                 ~PENDING_PIN_RELEASE));
}

void clear_active_refs(ScTaskState &slot) noexcept {
    store64f(slot.sc_bound_phys, 0);
    store64f(slot.sc_held_phys, 0);
    store64f(slot.sc_call_phys, 0);
    slot.sc_call_depth = 0;
    slot.sc_callee_id = 0;
    slot.sc_callee_gen = 0;
}

task::SchedContextError map_state_error(uint8_t state) noexcept {
    if (state == static_cast<uint8_t>(task::SchedContextState::DEAD)) {
        return task::SchedContextError::SC_REVOKED;
    }
    if (state == static_cast<uint8_t>(task::SchedContextState::DONATED) ||
        state == static_cast<uint8_t>(task::SchedContextState::LOANED)) {
        return task::SchedContextError::DONATED;
    }
    return task::SchedContextError::SC_UNCONFIGURED;
}

/// @brief Unwind call-chain frames [old_depth, new_depth) down to new_depth
///        and restore root ownership (INV-SC-11 / INV-SC-20).
void unwind_frames_locked(task::SchedContext &sc, uint8_t old_depth,
                          uint8_t new_depth, TaskControlBlock *dead,
                          bool overrun, bool revoked,
                          PostUnlockResult &res) noexcept {
    const uint64_t phys = reinterpret_cast<uint64_t>(&sc) - arch::HHDM_OFFSET;
    for (uint8_t step = old_depth; step > new_depth; --step) {
        const uint8_t idx = static_cast<uint8_t>(step - 1);
        const task::SchedContextFrame frame = sc.stack[idx];
        map_purge_locked(frame);
        TaskControlBlock *callee = find_live_task_gen(
            frame.callee_id, frame.callee_gen, dead);
        if (callee == nullptr) {
            continue;
        }
        if (idx == static_cast<uint8_t>(old_depth - 1)) {
            park_reset_receive_locked(*callee, 0, &res);
        } else {
            park_reset_receive_locked(
                *callee,
                static_cast<uint8_t>(task::SchedContextError::DONATION_UNWOUND),
                &res);
        }
    }
    sc.depth = new_depth;
    __atomic_store_n(&sc.return_pending, static_cast<uint8_t>(0),
                     __ATOMIC_RELEASE);
    const uint64_t root_id = sc.bound_id;
    const uint32_t root_gen = sc.bound_gen;
    TaskControlBlock *root =
        find_live_task_gen(root_id, root_gen, dead);
    ScTaskState *root_slot = find_slot_by_id_gen(root_id, root_gen);
    if (root == nullptr || root_slot == nullptr) {
        __atomic_store_n(&sc.state,
                         static_cast<uint8_t>(task::SchedContextState::DEAD),
                         __ATOMIC_RELEASE);
        sc.holder_id = 0;
        sc.holder_gen = 0;
        sc.bound_id = 0;
        sc.bound_gen = 0;
        if (root_slot != nullptr) {
            clear_active_refs(*root_slot);
            store64f(root_slot->sc_held_phys, 0);
        }
        return;
    }
    if (revoked) {
        __atomic_store_n(&sc.state,
                         static_cast<uint8_t>(task::SchedContextState::DEAD),
                         __ATOMIC_RELEASE);
        sc.holder_id = 0;
        sc.holder_gen = 0;
        sc.bound_id = 0;
        sc.bound_gen = 0;
        store8f(root_slot->pending_bits,
                static_cast<uint8_t>(load8f(root_slot->pending_bits) |
                                     PENDING_SC_REVOKED));
        clear_active_refs(*root_slot);
        if (root_slot->sc_owner_pin_phys != 0) {
            res.add_pin(PIN_OWNER_PHYS, nullptr,
                        root_slot->sc_owner_pin_phys, root->generation);
            root_slot->sc_owner_pin_phys = 0;
        }
        if (root->state == TaskState::BLOCKED) {
            res.add_wake(root, root->generation);
        }
        return;
    }
    __atomic_store_n(&sc.state,
                     static_cast<uint8_t>(task::SchedContextState::BOUND),
                     __ATOMIC_RELEASE);
    sc.holder_id = root->id;
    sc.holder_gen = root->generation;
    store64f(root_slot->sc_held_phys, phys);
    store64f(root_slot->sc_call_phys, 0);
    root_slot->sc_call_depth = 0;
    root_slot->sc_callee_id = 0;
    root_slot->sc_callee_gen = 0;
    if (overrun) {
        store8f(root_slot->pending_bits,
                static_cast<uint8_t>(load8f(root_slot->pending_bits) |
                                     PENDING_PEER_OVERRUN));
    } else {
        store8f(root_slot->abort_code,
                static_cast<uint8_t>(
                    task::SchedContextError::DONATION_UNWOUND));
    }
    if (root->state == TaskState::BLOCKED) {
        res.add_wake(root, root->generation);
    }
}

void return_sc_locked(TaskControlBlock &server, task::SchedContext &sc,
                      uint64_t phys, bool explicit_loan,
                      PostUnlockResult &res) noexcept {
    ScTaskState *server_slot = find_slot_for_task(server);
    if (explicit_loan) {
        if (server_slot != nullptr) {
            store64f(server_slot->sc_held_phys, 0);
            store64f(server_slot->sc_call_phys, 0);
            server_slot->sc_call_depth = 0;
            server_slot->sc_callee_id = 0;
            server_slot->sc_callee_gen = 0;
            if (server_slot->sc_loan_pin_phys != 0) {
                res.add_pin(PIN_LOAN_PHYS, nullptr,
                            server_slot->sc_loan_pin_phys,
                            static_cast<uint32_t>(server.generation));
                server_slot->sc_loan_pin_phys = 0;
            }
        }
        __atomic_store_n(&sc.state,
                         static_cast<uint8_t>(task::SchedContextState::UNBOUND),
                         __ATOMIC_RELEASE);
        sc.depth = 0;
        sc.holder_id = 0;
        sc.holder_gen = 0;
        sc.bound_id = 0;
        sc.bound_gen = 0;
        __atomic_store_n(&sc.return_pending, static_cast<uint8_t>(0),
                         __ATOMIC_RELEASE);
        __atomic_store_n(&sc.exhausted_owner, static_cast<uint8_t>(0),
                         __ATOMIC_RELEASE);
        return;
    }
    const uint8_t depth = sc.depth;
    if (depth == 0) {
        return;
    }
    const task::SchedContextFrame top =
        sc.stack[static_cast<uint8_t>(depth - 1)];
    sc.depth = static_cast<uint8_t>(depth - 1);
    const uint8_t post_depth = sc.depth;
    __atomic_store_n(&sc.return_pending, static_cast<uint8_t>(0),
                     __ATOMIC_RELEASE);
    if (server_slot != nullptr) {
        store64f(server_slot->sc_held_phys, 0);
        store64f(server_slot->sc_call_phys, 0);
        server_slot->sc_call_depth = 0;
        server_slot->sc_callee_id = 0;
        server_slot->sc_callee_gen = 0;
    }
    TaskControlBlock *donor =
        find_live_task_gen(top.donor_id, top.donor_gen, nullptr);
    ScTaskState *donor_slot = find_slot_by_id_gen(top.donor_id, top.donor_gen);
    if (donor != nullptr && donor_slot != nullptr) {
        sc.holder_id = donor->id;
        sc.holder_gen = donor->generation;
        __atomic_store_n(
            &sc.state,
            static_cast<uint8_t>(post_depth == 0
                                     ? task::SchedContextState::BOUND
                                     : task::SchedContextState::DONATED),
            __ATOMIC_RELEASE);
        store64f(donor_slot->sc_held_phys, phys);
        store64f(donor_slot->sc_call_phys, 0);
        donor_slot->sc_callee_id = 0;
        donor_slot->sc_callee_gen = 0;
        donor_slot->sc_call_depth = post_depth;
        __atomic_and_fetch(
            &donor_slot->wake_flags,
            static_cast<uint8_t>(~WakeFlags::WAKE_REPLY_DEFERRED),
            __ATOMIC_ACQ_REL);
        if (donor->state == TaskState::BLOCKED) {
            res.add_wake(donor, donor->generation);
        }
        return;
    }
    __atomic_store_n(&sc.state,
                     static_cast<uint8_t>(task::SchedContextState::DEAD),
                     __ATOMIC_RELEASE);
    sc.holder_id = 0;
    sc.holder_gen = 0;
    if (donor_slot != nullptr) {
        clear_active_refs(*donor_slot);
    }
}

bool deliver_fault_locked(ScTaskState &server, PostUnlockResult &res) noexcept {
    TaskControlBlock *handler = find_live_task_gen(
        server.fault_handler_id, server.fault_handler_gen, nullptr);
    if (handler == nullptr) {
        __atomic_and_fetch(&server.pending_bits,
                           static_cast<uint8_t>(~PENDING_FAULT),
                           __ATOMIC_ACQ_REL);
        server.fault_attempts = 0;
        note_fault_handler_gone();
        return true;
    }
    cap::Endpoint *ep = server.fault_ep_pin;
    if (ep != nullptr) {
        if (ep->revoked() || ep->disposed_) {
            __atomic_and_fetch(&server.pending_bits,
                               static_cast<uint8_t>(~PENDING_FAULT),
                               __ATOMIC_ACQ_REL);
            server.fault_attempts = 0;
            note_fault_handler_gone();
            return true;
        }
        if (!ep->lock_.try_lock()) {
            return false;
        }
        const bool ok = !ep->revoked() && !ep->disposed_ &&
                        ep->bound_receiver == handler;
        ep->lock_.unlock();
        if (!ok) {
            __atomic_and_fetch(&server.pending_bits,
                               static_cast<uint8_t>(~PENDING_FAULT),
                               __ATOMIC_ACQ_REL);
            server.fault_attempts = 0;
            note_fault_handler_gone();
            return true;
        }
    }
    Message msg{};
    msg.sender_id = 0;
    msg.type = task::kScTimeoutFaultType;
    msg.priority = task::kScFaultPriority;
    msg.data_size = task::kScFaultPayloadBytes;
    msg.buf_handle = 0;
    task::SchedContextFaultMsg payload{};
    payload.version = static_cast<uint32_t>(kScFaultVersion);
    payload.reason =
        static_cast<uint32_t>(task::SchedContextFaultReason::TIMEOUT_OVERRUN);
    payload.server_id = server.task_id;
    payload.server_gen = static_cast<uint32_t>(server.task_gen);
    payload.flags = 0;
    payload.consumed_ticks = server.fault_consumed;
    payload.budget_ticks = server.fault_budget;
    payload.reserved = 0;
    __builtin_memcpy(msg.data, &payload, task::kScFaultPayloadBytes);
    if (!handler->msg_queue.lock_.try_lock()) {
        return false;
    }
    if (handler->msg_queue.is_full()) {
        handler->msg_queue.lock_.unlock();
        ++server.fault_attempts;
        if (server.fault_attempts >= task::kScFaultMaxDeliveryAttempts) {
            __atomic_and_fetch(&server.pending_bits,
                               static_cast<uint8_t>(~PENDING_FAULT),
                               __ATOMIC_ACQ_REL);
            server.fault_attempts = 0;
            note_fault_dropped_full();
        }
        return true;
    }
    (void)handler->msg_queue.push_locked(msg, 0);
    handler->msg_queue.lock_.unlock();
    __atomic_and_fetch(&server.pending_bits,
                       static_cast<uint8_t>(~PENDING_FAULT),
                       __ATOMIC_ACQ_REL);
    server.fault_attempts = 0;
    note_fault_delivered();
    if (handler->state == TaskState::BLOCKED &&
        handler->blocked_in_recv) {
        res.add_wake(handler, handler->generation);
    }
    return true;
}

} // namespace

// ------------------------------------------------------------------
// Locked entry points
// ------------------------------------------------------------------

task::SchedContextError bind_locked(TaskControlBlock &target,
                                    cap::CarvedObjectCap *sc_cap,
                                    bool configure, uint64_t budget_c,
                                    uint64_t period_t) noexcept {
    if (!task_live(target)) {
        return task::SchedContextError::TARGET_OFFLINE;
    }
    if (sc_cap == nullptr) {
        return task::SchedContextError::BAD_HANDLE;
    }
    if (sc_cap->tag != cap::CarvedObjectCap::kCarvedObjectTag ||
        sc_cap->kind != cap::CapType::SchedContext ||
        sc_cap->phys == 0 || !valid_phys(sc_cap->phys)) {
        if (sc_cap->revoked()) {
            return task::SchedContextError::SC_REVOKED;
        }
        return task::SchedContextError::BAD_OBJECT;
    }
    if (sc_cap->revoked()) {
        return task::SchedContextError::SC_REVOKED;
    }
    const uint64_t phys = sc_cap->phys;
    task::SchedContext *sc = payload(phys);
    if (sc == nullptr || sc->magic != task::kSchedContextMagic) {
        return task::SchedContextError::BAD_OBJECT;
    }
    const uint8_t state = load8f(sc->state);
    if (state == static_cast<uint8_t>(task::SchedContextState::DEAD)) {
        return task::SchedContextError::SC_REVOKED;
    }
    ScTaskState *tslot = find_slot_for_task(target);
    if (tslot == nullptr) {
        tslot = ensure_slot_locked(target);
    }
    if (tslot == nullptr) {
        return task::SchedContextError::OPERATION_FORBIDDEN;
    }
    if (load64f(tslot->sc_bound_phys) != 0 ||
        load64f(tslot->sc_held_phys) != 0 ||
        load64f(tslot->sc_call_phys) != 0) {
        return task::SchedContextError::ALREADY_BOUND;
    }
    if ((load8f(tslot->pending_bits) &
         (PENDING_RESET | PENDING_FAULT | PENDING_PIN_RELEASE |
          PENDING_PURGE)) != 0) {
        return task::SchedContextError::TARGET_BUSY;
    }
    if (target.sporadic_server != nullptr) {
        return task::SchedContextError::TARGET_HAS_SPORADIC;
    }
    if (configure) {
        if (state !=
            static_cast<uint8_t>(task::SchedContextState::UNCONFIGURED)) {
            return map_state_error(state) ==
                           task::SchedContextError::SC_UNCONFIGURED
                       ? task::SchedContextError::ALREADY_BOUND
                       : map_state_error(state);
        }
        if (budget_c == 0 || period_t < budget_c) {
            return task::SchedContextError::INVALID_ARGS;
        }
        if (sc->depth != 0 || sc->bound_id != 0 || sc->bound_gen != 0 ||
            sc->holder_id != 0) {
            return task::SchedContextError::ALREADY_BOUND;
        }
    } else {
        if (state ==
            static_cast<uint8_t>(task::SchedContextState::UNCONFIGURED)) {
            return task::SchedContextError::SC_UNCONFIGURED;
        }
        if (state == static_cast<uint8_t>(task::SchedContextState::BOUND)) {
            return task::SchedContextError::ALREADY_BOUND;
        }
        if (state != static_cast<uint8_t>(task::SchedContextState::UNBOUND)) {
            return map_state_error(state);
        }
        if (sc->depth != 0 || sc->bound_id != 0 || sc->bound_gen != 0 ||
            sc->holder_id != 0) {
            return task::SchedContextError::OPERATION_FORBIDDEN;
        }
    }
    if (!pin_acquire_sc(phys, sc_cap)) {
        return task::SchedContextError::OPERATION_FORBIDDEN;
    }
    const uint64_t now = arch::Timer::ticks();
    if (configure) {
        sc->budget_c = budget_c;
        sc->period_t = period_t;
        sc->consumed_total = 0;
    } else {
        if (sc->budget_c == 0) {
            return task::SchedContextError::SC_UNCONFIGURED;
        }
    }
    sc->priority = target.priority;
    __atomic_store_n(&sc->state,
                     static_cast<uint8_t>(task::SchedContextState::BOUND),
                     __ATOMIC_RELEASE);
    sc->bound_id = target.id;
    sc->bound_gen = target.generation;
    sc->holder_id = target.id;
    sc->holder_gen = target.generation;
    sc->depth = 0;
    __atomic_store_n(&sc->return_pending, static_cast<uint8_t>(0),
                     __ATOMIC_RELEASE);
    __atomic_store_n(&sc->exhausted_owner, static_cast<uint8_t>(0),
                     __ATOMIC_RELEASE);
    sc->remaining = sc->budget_c;
    sc->consumed_donation = 0;
    sc->last_replenish_tick = now;
    sc->last_scan_tick = now;
    sc->last_overrun_tick = 0;
    store64f(tslot->sc_bound_phys, phys);
    store64f(tslot->sc_held_phys, phys);
    store64f(tslot->sc_call_phys, 0);
    tslot->sc_call_depth = 0;
    tslot->sc_callee_id = 0;
    tslot->sc_callee_gen = 0;
    tslot->sc_class = SC_CLASS_NORMAL;
    tslot->sc_owner_pin_phys = phys;
    return task::SchedContextError::OK;
}

task::SchedContextError unbind_locked(
    TaskControlBlock &target, cap::CarvedObjectCap *sc_cap,
    PostUnlockResult &res) noexcept {
    if (!task_live(target)) {
        return task::SchedContextError::TARGET_OFFLINE;
    }
    if (sc_cap == nullptr) {
        return task::SchedContextError::BAD_HANDLE;
    }
    if (sc_cap->tag != cap::CarvedObjectCap::kCarvedObjectTag ||
        sc_cap->kind != cap::CapType::SchedContext ||
        sc_cap->phys == 0 || !valid_phys(sc_cap->phys)) {
        if (sc_cap->revoked()) {
            return task::SchedContextError::SC_REVOKED;
        }
        return task::SchedContextError::BAD_OBJECT;
    }
    if (sc_cap->revoked()) {
        return task::SchedContextError::SC_REVOKED;
    }
    const uint64_t phys = sc_cap->phys;
    task::SchedContext *sc = payload(phys);
    if (sc == nullptr || sc->magic != task::kSchedContextMagic) {
        return task::SchedContextError::BAD_OBJECT;
    }
    ScTaskState *tslot = find_slot_for_task(target);
    if (tslot == nullptr || load64f(tslot->sc_bound_phys) != phys ||
        load64f(tslot->sc_held_phys) != phys ||
        load64f(tslot->sc_call_phys) != 0) {
        return task::SchedContextError::NOT_BOUND;
    }
    const uint8_t state = load8f(sc->state);
    if (state == static_cast<uint8_t>(task::SchedContextState::DEAD)) {
        return task::SchedContextError::SC_REVOKED;
    }
    if (state != static_cast<uint8_t>(task::SchedContextState::BOUND) ||
        sc->depth != 0 || __atomic_load_n(&sc->return_pending,
                                          __ATOMIC_ACQUIRE) != 0) {
        return task::SchedContextError::DONATED;
    }
    if (tslot->sc_call_depth != 0) {
        return task::SchedContextError::DONATED;
    }
    if (target.sporadic_server != nullptr) {
        return task::SchedContextError::TARGET_HAS_SPORADIC;
    }
    const uint8_t bits = load8f(tslot->pending_bits);
    if ((bits & (PENDING_RESET | PENDING_FAULT | PENDING_PIN_RELEASE |
                 PENDING_PURGE | PENDING_PEER_OVERRUN |
                 PENDING_SC_REVOKED)) != 0) {
        return task::SchedContextError::TARGET_BUSY;
    }
    if (load8f(tslot->abort_code) != 0) {
        return task::SchedContextError::TARGET_BUSY;
    }
    if (target.state != TaskState::BLOCKED ||
        !target.blocked_in_recv || target.in_ready_queue_) {
        return task::SchedContextError::TARGET_NOT_AT_RECEIVE;
    }
    task::TaskBirthInfo birth{};
    if (!sched_context_birth_get(target, birth) || !birth.valid) {
        return task::SchedContextError::NO_RESET_CONTEXT;
    }
    if ((bits & PENDING_WAIT_TOKEN_LIVE) != 0 || target.reply_wait ||
        target.recv_timeout_armed) {
        return task::SchedContextError::TARGET_HAS_ARMED_WAIT;
    }
    if ((target.cpu_affinity & 1ULL) == 0 ||
        Scheduler::queue_target(target) != 0) {
        return task::SchedContextError::TARGET_BUSY;
    }
    if (!sched_context_inbox_empty_trylock(target.msg_queue)) {
        return task::SchedContextError::TARGET_BUSY;
    }
    __atomic_store_n(&sc->state,
                     static_cast<uint8_t>(task::SchedContextState::UNBOUND),
                     __ATOMIC_RELEASE);
    sc->bound_id = 0;
    sc->bound_gen = 0;
    sc->holder_id = 0;
    sc->holder_gen = 0;
    sc->depth = 0;
    __atomic_store_n(&sc->return_pending, static_cast<uint8_t>(0),
                     __ATOMIC_RELEASE);
    __atomic_store_n(&sc->exhausted_owner, static_cast<uint8_t>(0),
                     __ATOMIC_RELEASE);
    store64f(tslot->sc_bound_phys, 0);
    store64f(tslot->sc_held_phys, 0);
    store64f(tslot->sc_call_phys, 0);
    tslot->sc_call_depth = 0;
    tslot->sc_class = SC_CLASS_PASSIVE;
    if (tslot->sc_owner_pin_phys != 0) {
        res.add_pin(PIN_OWNER_PHYS, nullptr, tslot->sc_owner_pin_phys,
                    static_cast<uint32_t>(target.generation));
        tslot->sc_owner_pin_phys = 0;
    }
    return task::SchedContextError::OK;
}

task::SchedContextError donate_explicit_locked(
    TaskControlBlock &donor, cap::CarvedObjectCap *sc_cap,
    TaskControlBlock &target, PostUnlockResult &res) noexcept {
    (void)donor;
    if (!task_live(target)) {
        return task::SchedContextError::TARGET_OFFLINE;
    }
    if (sc_cap == nullptr) {
        return task::SchedContextError::BAD_HANDLE;
    }
    if (sc_cap->tag != cap::CarvedObjectCap::kCarvedObjectTag ||
        sc_cap->kind != cap::CapType::SchedContext ||
        sc_cap->phys == 0 || !valid_phys(sc_cap->phys)) {
        if (sc_cap->revoked()) {
            return task::SchedContextError::SC_REVOKED;
        }
        return task::SchedContextError::BAD_OBJECT;
    }
    if (sc_cap->revoked()) {
        return task::SchedContextError::SC_REVOKED;
    }
    const uint64_t phys = sc_cap->phys;
    task::SchedContext *sc = payload(phys);
    if (sc == nullptr || sc->magic != task::kSchedContextMagic) {
        return task::SchedContextError::BAD_OBJECT;
    }
    const uint8_t state = load8f(sc->state);
    if (state == static_cast<uint8_t>(task::SchedContextState::UNCONFIGURED)) {
        return task::SchedContextError::SC_UNCONFIGURED;
    }
    if (state == static_cast<uint8_t>(task::SchedContextState::BOUND)) {
        return task::SchedContextError::ALREADY_BOUND;
    }
    if (state != static_cast<uint8_t>(task::SchedContextState::UNBOUND)) {
        return map_state_error(state);
    }
    if (sc->depth != 0 || sc->bound_id != 0 || sc->bound_gen != 0 ||
        sc->holder_id != 0) {
        return task::SchedContextError::DONATED;
    }
    ScTaskState *tslot = find_slot_for_task(target);
    if (tslot == nullptr) {
        return task::SchedContextError::TARGET_NOT_PASSIVE;
    }
    if (load8f(tslot->sc_class) != SC_CLASS_PASSIVE) {
        return task::SchedContextError::TARGET_NOT_PASSIVE;
    }
    if (target.state != TaskState::BLOCKED || !target.blocked_in_recv ||
        target.in_ready_queue_) {
        return task::SchedContextError::TARGET_NOT_AT_RECEIVE;
    }
    if (target.sporadic_server != nullptr) {
        return task::SchedContextError::TARGET_HAS_SPORADIC;
    }
    const uint8_t bits = load8f(tslot->pending_bits);
    if ((bits & PENDING_SC_REVOKED) != 0) {
        return task::SchedContextError::SC_REVOKED;
    }
    if ((bits & (PENDING_PURGE | PENDING_PIN_RELEASE | PENDING_FAULT)) != 0) {
        return task::SchedContextError::TARGET_BUSY;
    }
    if (load64f(tslot->sc_held_phys) != 0 ||
        load64f(tslot->sc_bound_phys) != 0 ||
        load64f(tslot->sc_loan_pin_phys) != 0 ||
        load64f(tslot->sc_owner_pin_phys) != 0) {
        return task::SchedContextError::TARGET_BUSY;
    }
    if (!sched_context_inbox_empty_trylock(target.msg_queue)) {
        return task::SchedContextError::TARGET_BUSY;
    }
    task::TaskBirthInfo birth{};
    if ((bits & PENDING_RESET) != 0 &&
        (!sched_context_birth_get(target, birth) || !birth.valid)) {
        return task::SchedContextError::NO_RESET_CONTEXT;
    }
    if (!pin_acquire_sc(phys, sc_cap)) {
        return task::SchedContextError::OPERATION_FORBIDDEN;
    }
    const uint64_t now = arch::Timer::ticks();
    sc->remaining = sc->budget_c;
    sc->last_replenish_tick = now;
    sc->last_scan_tick = now;
    sc->last_overrun_tick = 0;
    __atomic_store_n(&sc->exhausted_owner, static_cast<uint8_t>(0),
                     __ATOMIC_RELEASE);
    sc->consumed_donation = 0;
    sc->stack[0].donor_id = 0;
    sc->stack[0].donor_gen = 0;
    sc->stack[0].callee_id = target.id;
    sc->stack[0].callee_gen = target.generation;
    sc->depth = 1;
    __atomic_store_n(&sc->state,
                     static_cast<uint8_t>(task::SchedContextState::LOANED),
                     __ATOMIC_RELEASE);
    sc->holder_id = target.id;
    sc->holder_gen = target.generation;
    __atomic_store_n(&sc->return_pending, static_cast<uint8_t>(0),
                     __ATOMIC_RELEASE);
    store64f(tslot->sc_held_phys, phys);
    store64f(tslot->sc_call_phys, 0);
    tslot->sc_call_depth = 1;
    tslot->sc_callee_id = 0;
    tslot->sc_callee_gen = 0;
    tslot->sc_loan_pin_phys = phys;
    (void)res;
    if ((bits & PENDING_RESET) != 0) {
        if (target.reset_to_entry()) {
            sched_context_reset_built(target);
        }
    }
    return task::SchedContextError::OK;
}

task::SchedContextError donate_for_call_locked(
    TaskControlBlock &caller, TaskControlBlock &dest) noexcept {
    if (caller.state != TaskState::RUNNING) {
        return task::SchedContextError::OPERATION_FORBIDDEN;
    }
    if (!task_live(caller)) {
        return task::SchedContextError::TARGET_OFFLINE;
    }
    ScTaskState *cslot = find_slot_for_task(caller);
    if (cslot == nullptr) {
        return task::SchedContextError::NO_CONTEXT;
    }
    if ((load8f(cslot->pending_bits) & PENDING_SC_REVOKED) != 0) {
        return task::SchedContextError::SC_REVOKED;
    }
    const uint64_t held = load64f(cslot->sc_held_phys);
    if (held == 0) {
        return task::SchedContextError::NO_CONTEXT;
    }
    if (!valid_phys(held)) {
        return task::SchedContextError::SC_REVOKED;
    }
    task::SchedContext *sc = payload(held);
    if (sc == nullptr || sc->magic != task::kSchedContextMagic) {
        return task::SchedContextError::NO_CONTEXT;
    }
    const uint8_t cstate = load8f(sc->state);
    if (cstate == static_cast<uint8_t>(task::SchedContextState::LOANED)) {
        return task::SchedContextError::DONATED;
    }
    if (cstate == static_cast<uint8_t>(task::SchedContextState::DEAD)) {
        return task::SchedContextError::SC_REVOKED;
    }
    if (cstate != static_cast<uint8_t>(task::SchedContextState::BOUND) &&
        cstate != static_cast<uint8_t>(task::SchedContextState::DONATED)) {
        return task::SchedContextError::NO_CONTEXT;
    }
    if (sc->holder_id != caller.id ||
        sc->holder_gen != static_cast<uint32_t>(caller.generation) ||
        sc->depth != cslot->sc_call_depth) {
        return task::SchedContextError::DONATED;
    }
    if (load8f(sc->return_pending) != 0) {
        return task::SchedContextError::DONATED;
    }
    if ((load8f(cslot->pending_bits) &
         (PENDING_PURGE | PENDING_PIN_RELEASE)) != 0) {
        return task::SchedContextError::OPERATION_FORBIDDEN;
    }
    if (sc->depth >= task::kSchedContextMaxChainDepth) {
        return task::SchedContextError::DEPTH_EXCEEDED;
    }
    if (!task_live(dest)) {
        return task::SchedContextError::TARGET_OFFLINE;
    }
    ScTaskState *dslot = find_slot_for_task(dest);
    if (dslot == nullptr || load8f(dslot->sc_class) != SC_CLASS_PASSIVE) {
        return task::SchedContextError::TARGET_NOT_PASSIVE;
    }
    if (dest.state != TaskState::BLOCKED || !dest.blocked_in_recv ||
        dest.in_ready_queue_) {
        return task::SchedContextError::TARGET_NOT_AT_RECEIVE;
    }
    const uint8_t dbits = load8f(dslot->pending_bits);
    if ((dbits & PENDING_SC_REVOKED) != 0) {
        return task::SchedContextError::SC_REVOKED;
    }
    if ((dbits & (PENDING_PURGE | PENDING_PIN_RELEASE | PENDING_FAULT)) != 0) {
        return task::SchedContextError::TARGET_BUSY;
    }
    if (dest.sporadic_server != nullptr) {
        return task::SchedContextError::TARGET_HAS_SPORADIC;
    }
    if (load64f(dslot->sc_held_phys) != 0 ||
        load64f(dslot->sc_bound_phys) != 0 ||
        load64f(dslot->sc_loan_pin_phys) != 0 ||
        load64f(dslot->sc_owner_pin_phys) != 0) {
        return task::SchedContextError::TARGET_BUSY;
    }
    if (!sched_context_inbox_empty_trylock(dest.msg_queue)) {
        return task::SchedContextError::TARGET_BUSY;
    }
    task::TaskBirthInfo birth{};
    if ((dbits & PENDING_RESET) != 0 &&
        (!sched_context_birth_get(dest, birth) || !birth.valid)) {
        return task::SchedContextError::NO_RESET_CONTEXT;
    }
    const uint8_t pre = sc->depth;
    const uint64_t now = arch::Timer::ticks();
    sc->stack[pre].donor_id = caller.id;
    sc->stack[pre].donor_gen = caller.generation;
    sc->stack[pre].callee_id = dest.id;
    sc->stack[pre].callee_gen = dest.generation;
    sc->depth = static_cast<uint8_t>(pre + 1);
    sc->holder_id = dest.id;
    sc->holder_gen = dest.generation;
    __atomic_store_n(&sc->state,
                     static_cast<uint8_t>(task::SchedContextState::DONATED),
                     __ATOMIC_RELEASE);
    __atomic_store_n(&sc->return_pending, static_cast<uint8_t>(0),
                     __ATOMIC_RELEASE);
    sc->consumed_donation = 0;
    sc->last_scan_tick = now;
    store64f(cslot->sc_call_phys, held);
    cslot->sc_call_depth = pre;
    store64f(cslot->sc_held_phys, 0);
    cslot->sc_callee_id = dest.id;
    cslot->sc_callee_gen = dest.generation;
    store64f(dslot->sc_held_phys, held);
    store64f(dslot->sc_call_phys, 0);
    dslot->sc_call_depth = static_cast<uint8_t>(pre + 1);
    dslot->sc_callee_id = 0;
    dslot->sc_callee_gen = 0;
    if ((dbits & PENDING_RESET) != 0) {
        if (dest.reset_to_entry()) {
            sched_context_reset_built(dest);
        }
    }
    return task::SchedContextError::OK;
}

bool note_reply_delivered_locked(TaskControlBlock &server,
                                 TaskControlBlock &client) noexcept {
    ScTaskState *sslot = find_slot_for_task(server);
    if (sslot == nullptr) {
        return false;
    }
    const uint64_t held = load64f(sslot->sc_held_phys);
    if (held == 0 || !valid_phys(held)) {
        return false;
    }
    task::SchedContext *sc = payload(held);
    if (sc == nullptr || sc->magic != task::kSchedContextMagic) {
        return false;
    }
    if (sc->holder_id != server.id ||
        sc->holder_gen != static_cast<uint32_t>(server.generation)) {
        return false;
    }
    if (sc->depth == 0 || sc->depth > task::kSchedContextMaxChainDepth) {
        return false;
    }
    const uint8_t state = load8f(sc->state);
    const task::SchedContextFrame &top =
        sc->stack[static_cast<uint8_t>(sc->depth - 1)];
    if (state == static_cast<uint8_t>(task::SchedContextState::LOANED) &&
        top.donor_id == 0) {
        return false;
    }
    if (state == static_cast<uint8_t>(task::SchedContextState::DONATED) &&
        top.donor_id == client.id &&
        top.donor_gen == static_cast<uint32_t>(client.generation)) {
        __atomic_store_n(&sc->return_pending, static_cast<uint8_t>(1),
                         __ATOMIC_RELEASE);
        ScTaskState *cslot = find_slot_for_task(client);
        if (cslot != nullptr) {
            __atomic_or_fetch(&cslot->wake_flags,
                              static_cast<uint8_t>(
                                  WakeFlags::WAKE_REPLY_DEFERRED),
                              __ATOMIC_ACQ_REL);
        }
        __atomic_store_n(&client.reply_wait, false, __ATOMIC_RELEASE);
        return true;
    }
    return false;
}

bool return_on_receive_block_locked(
    TaskControlBlock &server, PostUnlockResult &res) noexcept {
    if (server.state != TaskState::BLOCKED || !server.blocked_in_recv ||
        server.in_ready_queue_) {
        return false;
    }
    ScTaskState *sslot = find_slot_for_task(server);
    if (sslot == nullptr) {
        return false;
    }
    const uint64_t held = load64f(sslot->sc_held_phys);
    if (held == 0 || !valid_phys(held)) {
        return false;
    }
    task::SchedContext *sc = payload(held);
    if (sc == nullptr || sc->magic != task::kSchedContextMagic) {
        return false;
    }
    if (sc->holder_id != server.id ||
        sc->holder_gen != static_cast<uint32_t>(server.generation)) {
        return false;
    }
    const uint8_t state = load8f(sc->state);
    if (state == static_cast<uint8_t>(task::SchedContextState::LOANED) &&
        sc->depth == 1 && sc->stack[0].donor_id == 0) {
        return_sc_locked(server, *sc, held, true, res);
        return true;
    }
    if (state == static_cast<uint8_t>(task::SchedContextState::DONATED) &&
        load8f(sc->return_pending) != 0 && sc->depth > 0) {
        return_sc_locked(server, *sc, held, false, res);
        return true;
    }
    return false;
}

bool return_on_running_exit_locked(
    TaskControlBlock &server, bool discard_popped,
    PostUnlockResult &res) noexcept {
    (void)discard_popped;
    if (Scheduler::current_task() != &server) {
        return false;
    }
    if (server.state != TaskState::RUNNING || server.in_ready_queue_) {
        return false;
    }
    ScTaskState *sslot = find_slot_for_task(server);
    if (sslot == nullptr) {
        return false;
    }
    const uint64_t held = load64f(sslot->sc_held_phys);
    if (held == 0 || !valid_phys(held)) {
        return false;
    }
    task::SchedContext *sc = payload(held);
    if (sc == nullptr || sc->magic != task::kSchedContextMagic) {
        return false;
    }
    if (sc->holder_id != server.id ||
        sc->holder_gen != static_cast<uint32_t>(server.generation)) {
        return false;
    }
    const uint8_t state = load8f(sc->state);
    const bool implicit =
        state == static_cast<uint8_t>(task::SchedContextState::DONATED) &&
        load8f(sc->return_pending) != 0 && sc->depth > 0;
    const bool explicit_loan =
        state == static_cast<uint8_t>(task::SchedContextState::LOANED) &&
        sc->depth == 1 && sc->stack[0].donor_id == 0;
    if (!implicit && !explicit_loan) {
        return false;
    }
    return_sc_locked(server, *sc, held, explicit_loan, res);
    park_reset_receive_locked(server, 0, &res);
    return true;
}

bool abort_call_locked(TaskControlBlock &caller, TaskControlBlock *dest,
                       PostUnlockResult &res) noexcept {
    (void)dest;
    ScTaskState *cslot = find_slot_for_task(caller);
    if (cslot == nullptr) {
        return false;
    }
    const uint64_t call_phys = load64f(cslot->sc_call_phys);
    if (call_phys == 0) {
        return false;
    }
    if (!valid_phys(call_phys)) {
        store64f(cslot->sc_call_phys, 0);
        return false;
    }
    task::SchedContext *sc = payload(call_phys);
    if (sc == nullptr || sc->magic != task::kSchedContextMagic) {
        store64f(cslot->sc_call_phys, 0);
        return false;
    }
    if (sc->depth == 0) {
        return false;
    }
    if (load8f(sc->state) !=
        static_cast<uint8_t>(task::SchedContextState::DONATED)) {
        return false;
    }
    if (sc->holder_id == caller.id &&
        sc->holder_gen == static_cast<uint32_t>(caller.generation) &&
        sc->depth == 0) {
        return false;
    }
    const uint8_t old_depth = sc->depth;
    unwind_frames_locked(*sc, old_depth, 0, nullptr, false, false, res);
    return true;
}

void service_pending_locked(PostUnlockResult &res) noexcept {
    uint8_t fault_passes = 0;
    uint8_t purge_passes = 0;
    constexpr uint8_t kMaxPasses = 8;
    for (size_t idx = 0; idx < task::kScTaskSlots; ++idx) {
        ScTaskState &slot = s_sc_tasks[idx];
        if (!loadbf(slot.valid)) {
            continue;
        }
        uint8_t bits = load8f(slot.pending_bits);
        if ((bits & PENDING_PIN_RELEASE) != 0 ||
            slot.deferred_pin_count != 0) {
            drain_deferred_pins(slot, res);
            bits = load8f(slot.pending_bits);
        }
        if ((bits & PENDING_PURGE) != 0 && purge_passes < kMaxPasses) {
            ++purge_passes;
            const uint64_t server_id = slot.purge_server_id;
            const uint32_t server_gen = slot.purge_server_gen;
            TaskControlBlock *dest =
                find_live_task_gen(server_id, server_gen, nullptr);
            if (dest == nullptr) {
                bits = static_cast<uint8_t>(bits & ~PENDING_PURGE);
                store8f(slot.pending_bits, bits);
                slot.purge_sender_id = 0;
                slot.purge_server_id = 0;
                slot.purge_server_gen = 0;
            } else {
                bool cleared = false;
                bool have_senders = false;
                for (uint32_t attempt = 0; attempt < IPC_MAX_QUEUE_MSG;
                     ++attempt) {
                    Message tmp{};
                    const auto probe =
                        dest->msg_queue.probe_pop_from_sender(
                            tmp, slot.purge_sender_id);
                    if (probe == MessageQueue::QueueProbe::Consumed) {
                        note_stale_request_purged();
                        continue;
                    }
                    if (probe == MessageQueue::QueueProbe::Empty) {
                        cleared = true;
                    }
                    break;
                }
                if (cleared) {
                    bits = static_cast<uint8_t>(bits & ~PENDING_PURGE);
                    store8f(slot.pending_bits, bits);
                    slot.purge_sender_id = 0;
                    slot.purge_server_id = 0;
                    slot.purge_server_gen = 0;
                }
                have_senders =
                    dest->msg_queue.blocked_senders_head != nullptr;
                if (have_senders) {
                    res.add_sender_wake(&dest->msg_queue, dest);
                }
            }
        }
        bits = load8f(slot.pending_bits);
        if ((bits & PENDING_FAULT) != 0 && fault_passes < kMaxPasses) {
            if (deliver_fault_locked(slot, res)) {
                ++fault_passes;
            }
        }
    }
}

void on_tcb_death_locked(TaskControlBlock &dead,
                         PostUnlockResult &res) noexcept {
    ScTaskState *dslot = find_slot_by_id_gen(dead.id, dead.generation);
    if (dslot == nullptr) {
        return;
    }
    const uint64_t held = load64f(dslot->sc_held_phys);
    const uint64_t call_phys = load64f(dslot->sc_call_phys);
    if (held != 0 && valid_phys(held)) {
        task::SchedContext *sc = payload(held);
        if (sc != nullptr && sc->magic == task::kSchedContextMagic &&
            sc->holder_id == dead.id &&
            sc->holder_gen == static_cast<uint32_t>(dead.generation)) {
            const uint8_t state = load8f(sc->state);
            if (state ==
                    static_cast<uint8_t>(task::SchedContextState::DONATED) &&
                sc->depth > 0 && load8f(sc->return_pending) != 0) {
                return_sc_locked(dead, *sc, held, false, res);
                clear_active_refs(*dslot);
            } else if (state ==
                           static_cast<uint8_t>(
                               task::SchedContextState::DONATED) &&
                       sc->depth > 0) {
                unwind_frames_locked(*sc, sc->depth, 0, &dead, false, false,
                                     res);
                clear_active_refs(*dslot);
            } else if (state ==
                       static_cast<uint8_t>(
                           task::SchedContextState::LOANED)) {
                if (dslot->sc_loan_pin_phys != 0) {
                    defer_pin_to_slot(
                        *dslot, PIN_LOAN_PHYS, nullptr,
                        dslot->sc_loan_pin_phys,
                        static_cast<uint32_t>(dead.generation));
                    dslot->sc_loan_pin_phys = 0;
                }
                __atomic_store_n(
                    &sc->state,
                    static_cast<uint8_t>(task::SchedContextState::UNBOUND),
                    __ATOMIC_RELEASE);
                sc->holder_id = 0;
                sc->holder_gen = 0;
                sc->bound_id = 0;
                sc->bound_gen = 0;
                sc->depth = 0;
                __atomic_store_n(&sc->return_pending,
                                 static_cast<uint8_t>(0), __ATOMIC_RELEASE);
                clear_active_refs(*dslot);
            } else if (state ==
                           static_cast<uint8_t>(
                               task::SchedContextState::BOUND) &&
                       sc->depth == 0) {
                __atomic_store_n(
                    &sc->state,
                    static_cast<uint8_t>(task::SchedContextState::DEAD),
                    __ATOMIC_RELEASE);
                sc->holder_id = 0;
                sc->holder_gen = 0;
                sc->bound_id = 0;
                sc->bound_gen = 0;
                __atomic_store_n(&sc->return_pending,
                                 static_cast<uint8_t>(0), __ATOMIC_RELEASE);
                clear_active_refs(*dslot);
            }
        }
    } else if (call_phys != 0 && valid_phys(call_phys)) {
        task::SchedContext *sc = payload(call_phys);
        if (sc != nullptr && sc->magic == task::kSchedContextMagic &&
            sc->depth > 0) {
            unwind_frames_locked(*sc, sc->depth, 0, &dead, false, false, res);
            clear_active_refs(*dslot);
        }
    } else {
        const uint64_t bound = load64f(dslot->sc_bound_phys);
        if (bound != 0 && valid_phys(bound)) {
            task::SchedContext *sc = payload(bound);
            if (sc != nullptr && sc->magic == task::kSchedContextMagic &&
                sc->depth == 0 && sc->bound_id == dead.id &&
                sc->bound_gen ==
                    static_cast<uint32_t>(dead.generation)) {
                __atomic_store_n(
                    &sc->state,
                    static_cast<uint8_t>(task::SchedContextState::DEAD),
                    __ATOMIC_RELEASE);
                sc->holder_id = 0;
                sc->holder_gen = 0;
                sc->bound_id = 0;
                sc->bound_gen = 0;
                __atomic_store_n(&sc->return_pending,
                                 static_cast<uint8_t>(0), __ATOMIC_RELEASE);
                clear_active_refs(*dslot);
            }
        }
    }
    // Move remaining dead pins to the deferred batch (released post-unlock
    // or at teardown); clear the slot's active references.
    if (dslot->sc_owner_pin_phys != 0) {
        res.add_pin(PIN_OWNER_PHYS, nullptr, dslot->sc_owner_pin_phys,
                    static_cast<uint32_t>(dead.generation));
        dslot->sc_owner_pin_phys = 0;
    }
    if (dslot->sc_loan_pin_phys != 0) {
        res.add_pin(PIN_LOAN_PHYS, nullptr, dslot->sc_loan_pin_phys,
                    static_cast<uint32_t>(dead.generation));
        dslot->sc_loan_pin_phys = 0;
    }
    if (dslot->fault_ep_pin != nullptr) {
        res.add_pin(PIN_ENDPOINT, dslot->fault_ep_pin, 0,
                    static_cast<uint32_t>(dead.generation));
        dslot->fault_ep_pin = nullptr;
    }
    for (uint8_t idx = 0; idx < dslot->deferred_pin_count; ++idx) {
        res.pins.add(dslot->deferred_pins[idx]);
    }
    dslot->deferred_pin_count = 0;
    dslot->fault_handler_id = 0;
    dslot->fault_handler_gen = 0;
    dslot->fault_attempts = 0;
    clear_active_refs(*dslot);
    store8f(dslot->pending_bits,
            static_cast<uint8_t>(load8f(dslot->pending_bits) &
                                 ~(PENDING_PIN_RELEASE | PENDING_FAULT)));
}

void on_tcb_teardown_locked(TaskControlBlock &dead,
                            PostUnlockResult &res) noexcept {
    ScTaskState *dslot = find_slot_by_id_gen(dead.id, dead.generation);
    if (dslot == nullptr) {
        return;
    }
    collect_slot_pins(*dslot, res);
    if (dslot->sc_owner_pin_phys != 0) {
        res.add_pin(PIN_OWNER_PHYS, nullptr, dslot->sc_owner_pin_phys,
                    static_cast<uint32_t>(dead.generation));
        dslot->sc_owner_pin_phys = 0;
    }
    if (dslot->sc_loan_pin_phys != 0) {
        res.add_pin(PIN_LOAN_PHYS, nullptr, dslot->sc_loan_pin_phys,
                    static_cast<uint32_t>(dead.generation));
        dslot->sc_loan_pin_phys = 0;
    }
    clear_active_refs(*dslot);
    dslot->pending_bits = 0;
    dslot->wake_flags = 0;
    dslot->abort_code = 0;
    // Slot stays valid until post_unlock releases the pin batch.
    res.clear_slot = dslot;
}

void on_revoke_locked(uint64_t phys, PostUnlockResult &res) noexcept {
    if (phys == 0) {
        return;
    }
    task::SchedContext *sc = payload(phys);
    if (sc == nullptr || sc->magic != task::kSchedContextMagic) {
        return;
    }
    const uint8_t state = load8f(sc->state);
    if (state == static_cast<uint8_t>(task::SchedContextState::DONATED) &&
        sc->depth > 0) {
        unwind_frames_locked(*sc, sc->depth, 0, nullptr, false, true, res);
    } else if (state ==
               static_cast<uint8_t>(task::SchedContextState::BOUND)) {
        __atomic_store_n(&sc->state,
                         static_cast<uint8_t>(task::SchedContextState::DEAD),
                         __ATOMIC_RELEASE);
        sc->holder_id = 0;
        sc->holder_gen = 0;
        sc->bound_id = 0;
        sc->bound_gen = 0;
        sc->depth = 0;
        __atomic_store_n(&sc->return_pending, static_cast<uint8_t>(0),
                         __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&sc->state,
                         static_cast<uint8_t>(task::SchedContextState::DEAD),
                         __ATOMIC_RELEASE);
        sc->holder_id = 0;
        sc->holder_gen = 0;
        sc->bound_id = 0;
        sc->bound_gen = 0;
        sc->depth = 0;
        __atomic_store_n(&sc->return_pending, static_cast<uint8_t>(0),
                         __ATOMIC_RELEASE);
    }
    for (size_t idx = 0; idx < task::kScTaskSlots; ++idx) {
        ScTaskState &slot = s_sc_tasks[idx];
        if (!loadbf(slot.valid)) {
            continue;
        }
        const bool refs = load64f(slot.sc_bound_phys) == phys ||
                          load64f(slot.sc_held_phys) == phys ||
                          load64f(slot.sc_call_phys) == phys ||
                          load64f(slot.sc_loan_pin_phys) == phys ||
                          load64f(slot.sc_owner_pin_phys) == phys;
        if (!refs) {
            continue;
        }
        store8f(slot.pending_bits,
                static_cast<uint8_t>(load8f(slot.pending_bits) |
                                     PENDING_SC_REVOKED));
        TaskControlBlock *task = find_live_task_gen(
            slot.task_id, static_cast<uint32_t>(slot.task_gen), nullptr);
        if (task != nullptr && task->state == TaskState::BLOCKED) {
            res.add_wake(task, task->generation);
        }
        if (slot.sc_owner_pin_phys != 0) {
            res.add_pin(PIN_OWNER_PHYS, nullptr, slot.sc_owner_pin_phys,
                        static_cast<uint32_t>(slot.task_gen));
            slot.sc_owner_pin_phys = 0;
        }
        if (slot.sc_loan_pin_phys != 0) {
            res.add_pin(PIN_LOAN_PHYS, nullptr, slot.sc_loan_pin_phys,
                        static_cast<uint32_t>(slot.task_gen));
            slot.sc_loan_pin_phys = 0;
        }
        if (slot.fault_ep_pin != nullptr) {
            res.add_pin(PIN_ENDPOINT, slot.fault_ep_pin, 0,
                        static_cast<uint32_t>(slot.task_gen));
            slot.fault_ep_pin = nullptr;
            slot.fault_handler_id = 0;
            slot.fault_handler_gen = 0;
        }
        clear_active_refs(slot);
    }
}

bool on_dispose_locked(uint64_t phys) noexcept {
    if (phys == 0) {
        return true;
    }
    if (has_live_sc_reference(phys)) {
        return false;
    }
    sched_context_page_invalidate(phys);
    return true;
}

task::SchedContextError attach_fault_endpoint_locked(
    TaskControlBlock &server, cap::Endpoint *ep,
    PostUnlockResult &res) noexcept {
    ScTaskState *slot = find_slot_for_task(server);
    if (ep == nullptr) {
        if (slot != nullptr && slot->fault_ep_pin != nullptr) {
            res.add_pin(PIN_ENDPOINT, slot->fault_ep_pin, 0,
                        static_cast<uint32_t>(server.generation));
            slot->fault_ep_pin = nullptr;
            slot->fault_handler_id = 0;
            slot->fault_handler_gen = 0;
        }
        return task::SchedContextError::OK;
    }
    if (ep->revoked() || ep->disposed_) {
        return task::SchedContextError::ENDPOINT_INVALID;
    }
    if (slot == nullptr) {
        slot = ensure_slot_locked(server);
        if (slot == nullptr) {
            return task::SchedContextError::OPERATION_FORBIDDEN;
        }
    }
    uint64_t handler_id = 0;
    uint32_t handler_gen = 0;
    {
        SpinLockGuard<sync::SpinLock> guard(ep->lock_);
        if (ep->revoked() || ep->disposed_ || ep->bound_receiver == nullptr) {
            return task::SchedContextError::ENDPOINT_INVALID;
        }
        TaskControlBlock *receiver = ep->bound_receiver;
        if (receiver->magic != TaskControlBlock::TCB_MAGIC ||
            receiver->state == TaskState::TERMINATED ||
            receiver->state == TaskState::REAPED) {
            return task::SchedContextError::TARGET_OFFLINE;
        }
        handler_id = receiver->id;
        handler_gen = receiver->generation;
    }
    if (!ep->acquire()) {
        return task::SchedContextError::ENDPOINT_INVALID;
    }
    if (slot->fault_ep_pin != nullptr) {
        res.add_pin(PIN_ENDPOINT, slot->fault_ep_pin, 0,
                    static_cast<uint32_t>(server.generation));
    }
    slot->fault_ep_pin = ep;
    slot->fault_handler_id = handler_id;
    slot->fault_handler_gen = handler_gen;
    return task::SchedContextError::OK;
}

void update_priority_locked(TaskControlBlock &task) noexcept {
    ScTaskState *slot = find_slot_for_task(task);
    if (slot == nullptr) {
        return;
    }
    const uint64_t held = load64f(slot->sc_held_phys);
    const uint64_t bound = load64f(slot->sc_bound_phys);
    const uint64_t phys = held != 0 ? held : bound;
    if (phys == 0 || !valid_phys(phys)) {
        return;
    }
    task::SchedContext *sc = payload(phys);
    if (sc == nullptr || sc->magic != task::kSchedContextMagic) {
        return;
    }
    const bool exhausted =
        __atomic_load_n(&sc->exhausted_owner, __ATOMIC_ACQUIRE) != 0;
    const uint64_t old_prio = sc->priority;
    if (old_prio == task.priority) {
        return;
    }
    sc->priority = task.priority;
    if (!exhausted && (task.in_ready_queue_ || task.in_edf_queue_)) {
        Scheduler::move_priority(task, old_prio, task.priority);
    }
}

void sched_context_priority_sync_locked(TaskControlBlock &task) noexcept {
    ScTaskState *slot = find_slot_for_task(task);
    if (slot == nullptr) {
        return;
    }
    const uint64_t held = load64f(slot->sc_held_phys);
    const uint64_t bound = load64f(slot->sc_bound_phys);
    const uint64_t phys = held != 0 ? held : bound;
    if (phys == 0 || !valid_phys(phys)) {
        return;
    }
    task::SchedContext *sc = payload(phys);
    if (sc == nullptr || sc->magic != task::kSchedContextMagic) {
        return;
    }
    sc->priority = task.priority;
}

void tick_scan_locked(uint64_t now) noexcept {
    uint64_t sc_phys[task::kScTaskSlots] = {};
    size_t sc_count = 0;
    for (size_t idx = 0; idx < task::kScTaskSlots; ++idx) {
        ScTaskState &slot = s_sc_tasks[idx];
        if (!loadbf(slot.valid)) {
            continue;
        }
        uint64_t phys = load64f(slot.sc_bound_phys);
        if (phys == 0) {
            phys = load64f(slot.sc_held_phys);
        }
        if (phys == 0 || !valid_phys(phys)) {
            continue;
        }
        bool seen = false;
        for (size_t j = 0; j < sc_count; ++j) {
            if (sc_phys[j] == phys) {
                seen = true;
                break;
            }
        }
        if (!seen && sc_count < task::kScTaskSlots) {
            sc_phys[sc_count++] = phys;
        }
    }
    TaskControlBlock *cur = Scheduler::current_task();
    for (size_t idx = 0; idx < sc_count; ++idx) {
        const uint64_t phys = sc_phys[idx];
        task::SchedContext *sc = payload(phys);
        if (sc == nullptr || sc->magic != task::kSchedContextMagic) {
            continue;
        }
        if (sc->last_scan_tick == now) {
            continue;
        }
        if (sc->period_t > 0) {
            for (uint8_t refill = 0; refill < 2; ++refill) {
                if (now < sc->last_replenish_tick + sc->period_t) {
                    break;
                }
                sc->last_replenish_tick += sc->period_t;
                sc->remaining = sc->budget_c;
                if (load8f(sc->state) ==
                        static_cast<uint8_t>(
                            task::SchedContextState::BOUND) &&
                    sc->depth == 0 &&
                    __atomic_load_n(&sc->exhausted_owner,
                                    __ATOMIC_ACQUIRE) != 0) {
                    __atomic_store_n(&sc->exhausted_owner,
                                     static_cast<uint8_t>(0),
                                     __ATOMIC_RELEASE);
                    TaskControlBlock *owner = find_live_task_gen(
                        sc->bound_id, sc->bound_gen, nullptr);
                    if (owner != nullptr &&
                        (owner->in_ready_queue_ || owner->in_edf_queue_)) {
                        Scheduler::move_priority(
                            *owner, task::kSchedContextExhaustedPriority,
                            sc->priority);
                    }
                }
            }
        }
        if (cur != nullptr && cur->magic == TaskControlBlock::TCB_MAGIC) {
            ScTaskState *cslot = find_slot_for_task(*cur);
            if (cslot != nullptr && load64f(cslot->sc_held_phys) == phys &&
                sc->holder_id == cur->id &&
                sc->holder_gen ==
                    static_cast<uint32_t>(cur->generation)) {
                const uint8_t state = load8f(sc->state);
                const bool charge =
                    (state == static_cast<uint8_t>(
                                  task::SchedContextState::BOUND) &&
                     sc->depth == 0) ||
                    state ==
                        static_cast<uint8_t>(
                            task::SchedContextState::DONATED) ||
                    state ==
                        static_cast<uint8_t>(
                            task::SchedContextState::LOANED);
                if (charge) {
                    if (sc->remaining > 0) {
                        --sc->remaining;
                        (void)sat_inc(sc->consumed_total);
                        if (sc->depth > 0) {
                            (void)sat_inc(sc->consumed_donation);
                        }
                    }
                    if (sc->remaining == 0 &&
                        sc->last_overrun_tick != now) {
                        if (state ==
                                static_cast<uint8_t>(
                                    task::SchedContextState::BOUND) &&
                            sc->depth == 0) {
                            sc->last_overrun_tick = now;
                            if (__atomic_load_n(&sc->exhausted_owner,
                                                __ATOMIC_ACQUIRE) == 0) {
                                __atomic_store_n(&sc->exhausted_owner,
                                                 static_cast<uint8_t>(1),
                                                 __ATOMIC_RELEASE);
                                note_owner_overrun();
                                TaskControlBlock *owner = find_live_task_gen(
                                    sc->bound_id, sc->bound_gen, nullptr);
                                if (owner != nullptr &&
                                    (owner->in_ready_queue_ ||
                                     owner->in_edf_queue_)) {
                                    Scheduler::move_priority(
                                        *owner, sc->priority,
                                        task::kSchedContextExhaustedPriority);
                                }
                            }
                        } else if (state ==
                                       static_cast<uint8_t>(
                                           task::SchedContextState::DONATED) &&
                                   sc->depth > 0) {
                            const uint64_t consumed = sc->consumed_donation;
                            const uint64_t budget = sc->budget_c;
                            const uint8_t old_depth = sc->depth;
                            PostUnlockResult tick_res{};
                            unwind_frames_locked(*sc, old_depth, 0, nullptr,
                                                 true, false, tick_res);
                            sc->last_overrun_tick = now;
                            ScTaskState *sslot =
                                find_slot_for_task(*cur);
                            if (sslot != nullptr) {
                                sslot->fault_consumed = consumed;
                                sslot->fault_budget = budget;
                                sslot->fault_attempts = 0;
                                store8f(sslot->pending_bits,
                                        static_cast<uint8_t>(
                                            load8f(sslot->pending_bits) |
                                            PENDING_FAULT));
                                TaskControlBlock *handler =
                                    find_live_task_gen(
                                        sslot->fault_handler_id,
                                        sslot->fault_handler_gen, nullptr);
                                if (handler != nullptr &&
                                    handler->state == TaskState::BLOCKED &&
                                    handler->blocked_in_recv) {
                                    tick_res.add_wake(handler,
                                                      handler->generation);
                                }
                            }
                            process_tick_wakes(tick_res);
                        } else if (state ==
                                       static_cast<uint8_t>(
                                           task::SchedContextState::LOANED) &&
                                   sc->depth == 1) {
                            park_reset_receive_locked(*cur, 0, nullptr);
                            ScTaskState *sslot =
                                find_slot_for_task(*cur);
                            if (sslot != nullptr) {
                                if (sslot->sc_loan_pin_phys != 0) {
                                    defer_pin_to_slot(
                                        *sslot, PIN_LOAN_PHYS, nullptr,
                                        sslot->sc_loan_pin_phys,
                                        static_cast<uint32_t>(
                                            cur->generation));
                                    sslot->sc_loan_pin_phys = 0;
                                }
                                sslot->fault_consumed =
                                    sc->consumed_donation;
                                sslot->fault_budget = sc->budget_c;
                                sslot->fault_attempts = 0;
                                store8f(sslot->pending_bits,
                                        static_cast<uint8_t>(
                                            load8f(sslot->pending_bits) |
                                            PENDING_FAULT));
                                TaskControlBlock *handler =
                                    find_live_task_gen(
                                        sslot->fault_handler_id,
                                        sslot->fault_handler_gen, nullptr);
                                if (handler != nullptr &&
                                    handler->state == TaskState::BLOCKED &&
                                    handler->blocked_in_recv) {
                                    local_wake_locked(handler);
                                }
                            }
                            __atomic_store_n(
                                &sc->state,
                                static_cast<uint8_t>(
                                    task::SchedContextState::UNBOUND),
                                __ATOMIC_RELEASE);
                            sc->holder_id = 0;
                            sc->holder_gen = 0;
                            sc->bound_id = 0;
                            sc->bound_gen = 0;
                            sc->depth = 0;
                            __atomic_store_n(&sc->return_pending,
                                             static_cast<uint8_t>(0),
                                             __ATOMIC_RELEASE);
                            __atomic_store_n(&sc->exhausted_owner,
                                             static_cast<uint8_t>(0),
                                             __ATOMIC_RELEASE);
                            sc->last_overrun_tick = now;
                        }
                    }
                }
            }
        }
        sc->last_scan_tick = now;
    }
}

} // namespace kernel

// ---------------------------------------------------------------------------
// Lock-taking wrappers (IrqGuard outer + SchedulerLockGuard inner)
// ---------------------------------------------------------------------------

namespace kernel {

namespace {
template <typename Callable>
auto run_locked_with_post(PostUnlockResult &res, Callable callable)
    -> decltype(callable()) {
    using Ret = decltype(callable());
    Ret ret{};
    {
        arch::IrqGuard irq_guard{};
        SchedulerLockGuard guard(Scheduler::scheduler_lock_ref());
        ret = callable();
    }
    post_unlock_run(res);
    return ret;
}
} // namespace

task::SchedContextError sched_context_bind_err(
    TaskControlBlock &target, cap::CarvedObjectCap *sc_cap, bool configure,
    uint64_t budget_c, uint64_t period_t) noexcept {
    ENSURE(scheduler_lock_depth_own() == 0);
    PostUnlockResult res{};
    return run_locked_with_post(res, [&]() {
        return bind_locked(target, sc_cap, configure, budget_c, period_t);
    });
}

task::SchedContextError sched_context_unbind_err(
    TaskControlBlock &target, cap::CarvedObjectCap *sc_cap) noexcept {
    ENSURE(scheduler_lock_depth_own() == 0);
    PostUnlockResult res{};
    return run_locked_with_post(res, [&]() {
        return unbind_locked(target, sc_cap, res);
    });
}

task::SchedContextError sched_context_donate_explicit_err(
    TaskControlBlock &donor, cap::CarvedObjectCap *sc_cap,
    TaskControlBlock &target) noexcept {
    ENSURE(scheduler_lock_depth_own() == 0);
    PostUnlockResult res{};
    return run_locked_with_post(res, [&]() {
        return donate_explicit_locked(donor, sc_cap, target, res);
    });
}

task::SchedContextError sched_context_donate_for_call_err(
    TaskControlBlock &caller, TaskControlBlock &dest) noexcept {
    ENSURE(scheduler_lock_depth_own() == 0);
    if (caller.state == TaskState::RUNNING) {
        sched_context_service_pending();
    }
    PostUnlockResult res{};
    return run_locked_with_post(res, [&]() {
        return donate_for_call_locked(caller, dest);
    });
}

bool sched_context_note_reply_delivered(TaskControlBlock &server,
                                        TaskControlBlock &client) noexcept {
    ENSURE(scheduler_lock_depth_own() == 0);
    PostUnlockResult res{};
    return run_locked_with_post(res, [&]() {
        return note_reply_delivered_locked(server, client);
    });
}

bool sched_context_return_on_receive_block(TaskControlBlock &server) noexcept {
    ENSURE(scheduler_lock_depth_own() == 0);
    PostUnlockResult res{};
    return run_locked_with_post(res, [&]() {
        return return_on_receive_block_locked(server, res);
    });
}

bool sched_context_return_on_running_exit(TaskControlBlock &server,
                                          bool discard_popped) noexcept {
    ENSURE(scheduler_lock_depth_own() == 0);
    PostUnlockResult res{};
    return run_locked_with_post(res, [&]() {
        return return_on_running_exit_locked(server, discard_popped, res);
    });
}

bool sched_context_abort_call(TaskControlBlock &caller,
                              TaskControlBlock *dest) noexcept {
    ENSURE(scheduler_lock_depth_own() == 0);
    PostUnlockResult res{};
    return run_locked_with_post(res, [&]() {
        return abort_call_locked(caller, dest, res);
    });
}

void sched_context_service_pending() noexcept {
    if (scheduler_lock_depth_own() != 0) {
        return;
    }
    if (arch::irq_guard_depth_own() != 0) {
        return;
    }
    if (kernel::isr_nesting_own() != 0 &&
        !arch::in_syscall_trap_level()) {
        return;
    }
    TaskControlBlock *cur = Scheduler::current_task();
    if (cur != nullptr && cur->state == TaskState::BLOCKED) {
        return;
    }
    PostUnlockResult res{};
    {
        arch::IrqGuard irq_guard{};
        SchedulerLockGuard guard(Scheduler::scheduler_lock_ref());
        service_pending_locked(res);
    }
    post_unlock_run(res);
}

void sched_context_on_tcb_death(TaskControlBlock &dead) noexcept {
    if (!sched_context_task_has_sc(&dead)) {
        return;
    }
    ENSURE(scheduler_lock_depth_own() == 0);
    PostUnlockResult res{};
    {
        arch::IrqGuard irq_guard{};
        SchedulerLockGuard guard(Scheduler::scheduler_lock_ref());
        on_tcb_death_locked(dead, res);
    }
    post_unlock_run(res);
}

void sched_context_on_tcb_teardown(TaskControlBlock &dead) noexcept {
    ENSURE(scheduler_lock_depth_own() == 0);
    PostUnlockResult res{};
    {
        arch::IrqGuard irq_guard{};
        SchedulerLockGuard guard(Scheduler::scheduler_lock_ref());
        on_tcb_teardown_locked(dead, res);
    }
    post_unlock_run(res);
    sched_context_birth_clear(dead);
}

void sched_context_on_revoke(uint64_t phys) noexcept {
    if (scheduler_lock_depth_own() != 0) {
        return;
    }
    PostUnlockResult res{};
    {
        arch::IrqGuard irq_guard{};
        SchedulerLockGuard guard(Scheduler::scheduler_lock_ref());
        on_revoke_locked(phys, res);
    }
    post_unlock_run(res);
}

bool sched_context_on_dispose(uint64_t phys) noexcept {
    if (scheduler_lock_depth_own() != 0) {
        return false;
    }
    PostUnlockResult res{};
    return run_locked_with_post(res, [&]() {
        return on_dispose_locked(phys);
    });
}

task::SchedContextError sched_context_attach_fault_endpoint(
    TaskControlBlock &server, cap::Endpoint *ep) noexcept {
    ENSURE(scheduler_lock_depth_own() == 0);
    PostUnlockResult res{};
    return run_locked_with_post(res, [&]() {
        return attach_fault_endpoint_locked(server, ep, res);
    });
}

task::SchedContextError sched_context_validate_fault_endpoint(
    cap::Endpoint *ep) noexcept {
    if (ep == nullptr) {
        return task::SchedContextError::ENDPOINT_INVALID;
    }
    if (ep->revoked() || ep->disposed_) {
        return task::SchedContextError::ENDPOINT_INVALID;
    }
    SpinLockGuard<sync::SpinLock> guard(ep->lock_);
    if (ep->revoked() || ep->disposed_ || ep->bound_receiver == nullptr) {
        return task::SchedContextError::ENDPOINT_INVALID;
    }
    const TaskControlBlock *receiver = ep->bound_receiver;
    if (receiver->magic != TaskControlBlock::TCB_MAGIC ||
        receiver->state == TaskState::TERMINATED ||
        receiver->state == TaskState::REAPED) {
        return task::SchedContextError::TARGET_OFFLINE;
    }
    return task::SchedContextError::OK;
}

void sched_context_update_priority(TaskControlBlock &task) noexcept {
    ENSURE(scheduler_lock_depth_own() == 0);
    PostUnlockResult res{};
    run_locked_with_post(res, [&]() {
        update_priority_locked(task);
        return 0;
    });
}

void sched_context_tick_scan_locked(uint64_t now) noexcept {
    tick_scan_locked(now);
}

} // namespace kernel

// ---------------------------------------------------------------------------
// Out-of-line wait/trap scope hooks (token-exact per-CPU release)
// ---------------------------------------------------------------------------

namespace kernel {

uint64_t sched_context_wait_scope_enter(TaskControlBlock &t) noexcept {
    const uint64_t cpu = arch::cpu_index() % CONFIG_MAX_CPUS;
    const uint64_t token = ++s_wait_token_seq[cpu];
    s_wait_live_token[cpu] = token;
    sched_context_note_wait_scope_enter(t, token);
    return token;
}

void sched_context_wait_scope_exit(TaskControlBlock &t,
                                   uint64_t token) noexcept {
    const uint64_t cpu = arch::cpu_index() % CONFIG_MAX_CPUS;
    if (s_wait_live_token[cpu] == token) {
        s_wait_live_token[cpu] = 0;
    }
    sched_context_note_wait_scope_exit(t, token);
}

uint64_t sched_context_trap_scope_enter(TaskControlBlock &t) noexcept {
    const uint64_t cpu = arch::cpu_index() % CONFIG_MAX_CPUS;
    const uint64_t token = ++s_trap_token_seq[cpu];
    s_trap_live_token[cpu] = token;
    sched_context_note_trap_scope_enter(t, token);
    return token;
}

void sched_context_trap_scope_exit(TaskControlBlock &t,
                                   uint64_t token) noexcept {
    const uint64_t cpu = arch::cpu_index() % CONFIG_MAX_CPUS;
    if (s_trap_live_token[cpu] == token) {
        s_trap_live_token[cpu] = 0;
    }
    sched_context_note_trap_scope_exit(t, token);
}

void sched_context_release_scopes_for_reset(TaskControlBlock &t) noexcept {
    ScTaskState *slot = find_slot_for_task(t);
    if (slot == nullptr) {
        return;
    }
    const uint64_t cpu_wait = slot->wait_scope_cpu % CONFIG_MAX_CPUS;
    if (slot->wait_scope_token != 0 &&
        slot->wait_scope_token != s_wait_live_token[cpu_wait]) {
        slot->wait_scope_token = 0;
        slot->wait_scope_cpu = 0;
        store8f(slot->pending_bits,
                static_cast<uint8_t>(load8f(slot->pending_bits) &
                                     ~PENDING_WAIT_TOKEN_LIVE));
    }
    const uint64_t cpu_trap = slot->trap_scope_cpu % CONFIG_MAX_CPUS;
    if (slot->trap_scope_tag != 0 &&
        slot->trap_scope_tag != s_trap_live_token[cpu_trap]) {
        slot->trap_scope_tag = 0;
        slot->trap_scope_cpu = 0;
        slot->trap_scope_gen = 0;
    }
}

} // namespace kernel
