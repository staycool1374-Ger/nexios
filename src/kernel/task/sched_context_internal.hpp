#pragma once

/*
 * NexIOS RTOS — Scheduling contexts (M13, issue #190)
 * Copyright (C) 2026 Arnold Hasshold
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

/// @file sched_context_internal.hpp
/// @brief Internal sidecar structures shared by sched_context.cpp and
///        scheduler_schedctx.cpp.  Not a public interface.

#include <types.hpp>
#include <kernel/task/sched_context.hpp>

namespace kernel {
struct TaskControlBlock;
struct MessageQueue;
class KernelObject;
} // namespace kernel

namespace kernel::sc_detail {

enum PinKind : uint8_t {
    PIN_OWNER_PHYS = 0,
    PIN_LOAN_PHYS = 1,
    PIN_ENDPOINT = 2,
};

struct PinRelease {
    uint8_t kind = 0;
    void *ptr = nullptr;
    uint64_t phys = 0;
    uint32_t gen = 0;
};

struct PinReleaseBatch {
    static constexpr uint8_t kMaxPins = 8;
    PinRelease items[kMaxPins];
    uint8_t count = 0;
    void add(const PinRelease &pr) noexcept {
        if (count < kMaxPins) {
            items[count++] = pr;
        }
    }
};

enum PendingBits : uint8_t {
    PENDING_RESET = 1u << 0,
    PENDING_PEER_OVERRUN = 1u << 1,
    PENDING_SC_REVOKED = 1u << 2,
    PENDING_PIN_RELEASE = 1u << 3,
    PENDING_PURGE = 1u << 4,
    PENDING_FAULT = 1u << 5,
    PENDING_RESET_WAKE = 1u << 6,
    PENDING_WAIT_TOKEN_LIVE = 1u << 7,
};

enum WakeFlags : uint8_t {
    WAKE_REPLY_DEFERRED = 1u << 0,
};

enum ScClass : uint8_t {
    SC_CLASS_NORMAL = 0,
    SC_CLASS_PASSIVE = 1,
};

/// @brief Per-(task_id, task_gen) sidecar state (no TCB data bytes).
struct ScTaskState {
    bool valid = false;
    uint64_t task_id = 0;
    uint64_t task_gen = 0;
    uint64_t sc_bound_phys = 0;
    uint64_t sc_held_phys = 0;
    uint64_t sc_call_phys = 0;
    uint8_t sc_call_depth = 0;
    uint64_t sc_callee_id = 0;
    uint32_t sc_callee_gen = 0;
    // Per-pin fields (INV-SC-6).
    uint64_t sc_owner_pin_phys = 0;
    uint64_t sc_loan_pin_phys = 0;
    cap::Endpoint *fault_ep_pin = nullptr;
    PinRelease deferred_pins[4];
    uint8_t deferred_pin_count = 0;
    uint64_t fault_handler_id = 0;
    uint32_t fault_handler_gen = 0;
    uint8_t sc_class = SC_CLASS_NORMAL;
    uint8_t pending_bits = 0;
    uint8_t wake_flags = 0;
    uint8_t abort_code = 0;
    uint8_t fault_attempts = 0;
    uint8_t wait_scope_cpu = 0;
    uint8_t trap_scope_cpu = 0;
    uint64_t purge_sender_id = 0;
    uint64_t purge_server_id = 0;
    uint32_t purge_server_gen = 0;
    uint64_t fault_consumed = 0;
    uint64_t fault_budget = 0;
    uint64_t wait_scope_token = 0;
    uint64_t trap_scope_tag = 0;
    uint32_t trap_scope_gen = 0;
};

/// @brief Post-unlock actions collected under the scheduler lock.
struct PostUnlockResult {
    static constexpr uint8_t kMaxWakes = 16;
    static constexpr uint8_t kMaxSenderWakes = 8;
    TaskControlBlock *wake_tasks[kMaxWakes] = {};
    uint32_t wake_gens[kMaxWakes] = {};
    uint8_t wake_count = 0;
    MessageQueue *sender_queues[kMaxSenderWakes] = {};
    TaskControlBlock *sender_receivers[kMaxSenderWakes] = {};
    uint8_t sender_count = 0;
    PinReleaseBatch pins;

    void add_wake(TaskControlBlock *t, uint32_t gen) noexcept {
        if (t == nullptr) {
            return;
        }
        for (uint8_t idx = 0; idx < wake_count; ++idx) {
            if (wake_tasks[idx] == t) {
                return;
            }
        }
        if (wake_count < kMaxWakes) {
            wake_tasks[wake_count] = t;
            wake_gens[wake_count] = gen;
            ++wake_count;
        }
    }
    void add_sender_wake(MessageQueue *q, TaskControlBlock *receiver) noexcept {
        if (q == nullptr || receiver == nullptr) {
            return;
        }
        for (uint8_t idx = 0; idx < sender_count; ++idx) {
            if (sender_queues[idx] == q) {
                return;
            }
        }
        if (sender_count < kMaxSenderWakes) {
            sender_queues[sender_count] = q;
            sender_receivers[sender_count] = receiver;
            ++sender_count;
        }
    }
    void add_pin(uint8_t kind, void *ptr, uint64_t phys, uint32_t gen) noexcept {
        PinRelease item{};
        item.kind = kind;
        item.ptr = ptr;
        item.phys = phys;
        item.gen = gen;
        pins.add(item);
    }
    void *clear_slot = nullptr;
};

/// @brief Record runtime counters (defined in sched_context.cpp).
void note_owner_overrun() noexcept;
void note_stale_request_purged() noexcept;
void note_fault_dropped_full() noexcept;
void note_fault_delivered() noexcept;
void note_fault_handler_gone() noexcept;

extern ScTaskState s_sc_tasks[task::kScTaskSlots];
extern task::TaskBirthInfo s_births[task::kScBirthSlots];

ScTaskState *find_slot_by_id_gen(uint64_t task_id, uint64_t task_gen) noexcept;
ScTaskState *find_slot_for_task(const TaskControlBlock &t) noexcept;
ScTaskState *ensure_slot_locked(TaskControlBlock &t) noexcept;
void clear_slot_locked(ScTaskState &slot) noexcept;

task::SchedContext *payload(uint64_t phys) noexcept;
bool valid_phys(uint64_t phys) noexcept;
void map_purge_locked(const task::SchedContextFrame &frame) noexcept;
void post_unlock_run(PostUnlockResult &res) noexcept;
void release_pin(const PinRelease &pr) noexcept;
bool pin_acquire_sc(uint64_t phys, KernelObject *obj) noexcept;
bool has_live_sc_reference(uint64_t phys) noexcept;
void ensure_sc_payload_init(uint64_t phys) noexcept;

/// @brief Park a task for reset-receive (INV-SC-20).  Caller holds the
///        scheduler lock; dequeue_ready is idempotent.
void park_reset_receive_locked(TaskControlBlock &t, uint8_t abort_code,
                               PostUnlockResult *res) noexcept;

/// @brief Fail-safe common unlock-and-run helper.
void run_post_unlocked(PostUnlockResult &res) noexcept;

} // namespace kernel::sc_detail

namespace kernel {

// Internal locked entry points implemented in scheduler_schedctx.cpp.
// All assume IrqGuard + SchedulerLockGuard are held; they never take locks.
task::SchedContextError bind_locked(TaskControlBlock &target,
                                    cap::CarvedObjectCap *sc_cap,
                                    bool configure, uint64_t budget_c,
                                    uint64_t period_t) noexcept;
task::SchedContextError unbind_locked(
    TaskControlBlock &target, cap::CarvedObjectCap *sc_cap,
    sc_detail::PostUnlockResult &res) noexcept;
task::SchedContextError donate_explicit_locked(
    TaskControlBlock &donor, cap::CarvedObjectCap *sc_cap,
    TaskControlBlock &target, sc_detail::PostUnlockResult &res) noexcept;
task::SchedContextError donate_for_call_locked(
    TaskControlBlock &caller, TaskControlBlock &dest) noexcept;
bool note_reply_delivered_locked(TaskControlBlock &server,
                                 TaskControlBlock &client) noexcept;
bool return_on_receive_block_locked(
    TaskControlBlock &server, sc_detail::PostUnlockResult &res) noexcept;
bool return_on_running_exit_locked(
    TaskControlBlock &server, bool discard_popped,
    sc_detail::PostUnlockResult &res) noexcept;
bool abort_call_locked(TaskControlBlock &caller, TaskControlBlock *dest,
                       sc_detail::PostUnlockResult &res) noexcept;
void service_pending_locked(sc_detail::PostUnlockResult &res) noexcept;
void on_tcb_death_locked(TaskControlBlock &dead,
                         sc_detail::PostUnlockResult &res) noexcept;
void on_tcb_teardown_locked(TaskControlBlock &dead,
                            sc_detail::PostUnlockResult &res) noexcept;
void on_revoke_locked(uint64_t phys, sc_detail::PostUnlockResult &res) noexcept;
bool on_dispose_locked(uint64_t phys) noexcept;
task::SchedContextError attach_fault_endpoint_locked(
    TaskControlBlock &server, cap::Endpoint *ep,
    sc_detail::PostUnlockResult &res) noexcept;
void update_priority_locked(TaskControlBlock &task) noexcept;
void sched_context_priority_sync_locked(TaskControlBlock &task) noexcept;
void tick_scan_locked(uint64_t now) noexcept;

} // namespace kernel
