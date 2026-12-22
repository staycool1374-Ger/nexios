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

/// @file sched_context.hpp
/// @brief Carved-page SchedContext payload, birth metadata, fault payload,
///        derived sidecar bounds and the kernel API declarations.

#include <types.hpp>
#include <constants.hpp>
#include <kernel/nexios_config.h>
#include <kernel/cap/object_sizing.hpp>
#include <kernel/task/sched_context_errors.hpp>

namespace kernel {
struct TaskControlBlock;
struct MessageQueue;
namespace cap {
class CarvedObjectCap;
class Endpoint;
} // namespace cap
} // namespace kernel

namespace kernel::task {

/// @brief Donation chain depth bound (inclusive max depth).
constexpr uint8_t kSchedContextMaxChainDepth = 4;
/// @brief Extra refills per window (0: one refill per period).
constexpr uint64_t kSchedContextExtraRefills = 0;
/// @brief Priority an exhausted BOUND owner is demoted to.
constexpr uint64_t kSchedContextExhaustedPriority = 1;
/// @brief IPC message type of the 48 B timeout-fault payload.
constexpr uint64_t kScTimeoutFaultType = 0x53434654ULL;
/// @brief Timeout-fault payload size in bytes.
constexpr size_t kScFaultPayloadBytes = 48;
/// @brief Priority of the fault message (must stay < IPC_PRIORITY_LEVELS).
constexpr uint64_t kScFaultPriority = 0;
static_assert(kScFaultPriority < 8, "fault priority must be a valid level");
/// @brief Maximum delivery attempts before a fault is dropped.
constexpr uint8_t kScFaultMaxDeliveryAttempts = 4;
/// @brief Derived sidecar slot counts (no TCB data bytes added).
constexpr size_t kScTaskSlots =
    static_cast<size_t>(CONFIG_MAX_TASKS) * 2;
constexpr size_t kScBirthSlots =
    static_cast<size_t>(CONFIG_MAX_TASKS) * 2;
static_assert(kScTaskSlots > CONFIG_MAX_TASKS,
              "sidecar must exceed the live task bound");
static_assert(kScBirthSlots > CONFIG_MAX_TASKS,
              "birth sidecar must exceed the live task bound");

/// @brief Magic word of an initialised SchedContext carved page.
constexpr uint64_t kSchedContextMagic = 0x53434F4E54455854ULL;

/// @brief SchedContext lifecycle state.
enum class SchedContextState : uint8_t {
    UNCONFIGURED = 0,
    UNBOUND = 1,
    BOUND = 2,
    DONATED = 3,
    LOANED = 4,
    DEAD = 5,
};

/// @brief Fault reason codes in SchedContextFaultMsg::reason.
enum class SchedContextFaultReason : uint32_t {
    TIMEOUT_OVERRUN = 1,
};

/// @brief One call-chain frame: donor -> callee.
struct SchedContextFrame {
    uint64_t donor_id;
    uint32_t donor_gen;
    uint64_t callee_id;
    uint32_t callee_gen;
};

/// @brief Fixed-size payload carved into a single SchedContext page.
struct SchedContext {
    uint64_t magic;
    uint8_t state;
    uint8_t depth;
    uint8_t return_pending;
    uint8_t exhausted_owner;
    uint64_t budget_c;
    uint64_t period_t;
    uint64_t priority;
    uint64_t remaining;
    uint64_t consumed_total;
    uint64_t consumed_donation;
    uint64_t last_replenish_tick;
    uint64_t last_scan_tick;
    uint64_t last_overrun_tick;
    uint64_t bound_id;
    uint32_t bound_gen;
    uint64_t holder_id;
    uint32_t holder_gen;
    SchedContextFrame stack[kSchedContextMaxChainDepth];
};

static_assert(sizeof(SchedContext) <= cap::kObjectBytesSchedContext,
              "SchedContext payload must fit the carved page");

/// @brief 48-byte little-endian timeout-fault message payload (INV-SC-10).
struct SchedContextFaultMsg {
    uint32_t version;  ///< word0 low32 = 1
    uint32_t reason;   ///< word0 high32 = SchedContextFaultReason
    uint64_t server_id; ///< word1
    uint32_t server_gen; ///< word2 low32
    uint32_t flags;      ///< word2 high32 = 0
    uint64_t consumed_ticks; ///< word3
    uint64_t budget_ticks;   ///< word4
    uint64_t reserved;       ///< word5 = 0
};

static_assert(sizeof(SchedContextFaultMsg) == kScFaultPayloadBytes,
              "SchedContextFaultMsg must be 48 bytes");

/// @brief Birth metadata classification (INV-SC-16).
enum class TaskBirthKind : uint8_t {
    NONE = 0,
    KERNEL = 1,
    USER = 2,
    THREAD = 3,
    USER_ELF = 4,
};

/// @brief Birth metadata used to rebuild a task's entry frame on reset.
struct TaskBirthInfo {
    bool valid;
    TaskBirthKind kind;
    uint64_t entry_addr;
    uint64_t entry_arg;
    uint64_t thread_tid;
    uint64_t initial_user_rsp;
    bool entry_is_user;
};

} // namespace kernel::task

namespace kernel {

/// @brief Sidecar counters (snapshot drain/reset safe).
struct SchedContextStats {
    uint64_t owner_overruns;
    uint64_t stale_next_request_dropped;
    uint64_t stale_request_purged;
    uint64_t fault_dropped_full;
    uint64_t fault_delivered;
    uint64_t fault_handler_gone;
};

/// @brief Initialise the scheduler sidecar (before idle/AP creation).
void sched_context_init() noexcept;

// ---------------------------------------------------------------------------
// Lock-free readers/checks (never take SchedulerLockGuard)
// ---------------------------------------------------------------------------

/// @brief Effective priority contributed by a held/bound SchedContext, or
///        the legacy priority when no SC is held/bound.
uint64_t sched_context_held_priority(const TaskControlBlock *t) noexcept;
/// @brief Effective priority override helper (legacy fallback).
uint64_t sched_context_effective_priority(const TaskControlBlock *t) noexcept;
/// @brief True when a PASSIVE task without a held SC must never be READY.
bool sched_context_is_passive_unrunnable(const TaskControlBlock &t) noexcept;
/// @brief True when the task may not enter a blocking wait (INV-SC-12).
bool sched_context_forbids_blocking_wait(const TaskControlBlock *t) noexcept;
/// @brief True when the task holds a SchedContext.
bool sched_context_task_has_sc(const TaskControlBlock *t) noexcept;
/// @brief Guard for every READY write/queue: true when the task may run.
bool sched_context_mark_ready_guarded(const TaskControlBlock &t) noexcept;
/// @brief True when the running task is being billed by the SC tick scan
///        (legacy remaining_ticks charge must be skipped).
bool sched_context_running_holds_sc(const TaskControlBlock *t) noexcept;
/// @brief True when the task's effective priority comes from its SC.
bool sched_context_controls_priority(const TaskControlBlock *t) noexcept;
/// @brief True when the target is a passive server.
bool sched_context_target_is_passive(const TaskControlBlock *t) noexcept;
/// @brief Plain-send PASSIVE rule helper (INV-SC-2).
bool sched_context_plain_send_passive_allowed(
    const TaskControlBlock *dest) noexcept;
/// @brief Call-donation publish rule: PASSIVE target permitted only while
///        the SC is DONATED with matching holder and top-frame donor.
bool sched_context_call_send_passive_allowed(
    const TaskControlBlock *dest, const TaskControlBlock *caller) noexcept;
/// @brief True when the task has an implicit return pending.
bool sched_context_return_pending(const TaskControlBlock *t) noexcept;
/// @brief True when the task holds an explicit LOANED SC (depth1 donor0).
bool sched_context_is_explicit_loan(const TaskControlBlock *t) noexcept;

/// @brief Record birth metadata for a freshly created task.
void sched_context_birth_note(TaskControlBlock &t, task::TaskBirthKind kind,
                              uint64_t entry_addr, uint64_t entry_arg,
                              uint64_t thread_tid,
                              uint64_t initial_user_rsp,
                              bool entry_is_user) noexcept;
/// @brief Clear birth metadata at teardown.
void sched_context_birth_clear(const TaskControlBlock &t) noexcept;
/// @brief Read birth metadata (false when invalid/absent).
bool sched_context_birth_get(const TaskControlBlock &t,
                             task::TaskBirthInfo &out) noexcept;
/// @brief Deterministic clone/carved birth copy (parent -> child).
void sched_context_birth_copy(const TaskControlBlock &parent,
                              TaskControlBlock &child) noexcept;

/// @brief Reset frame built: clear reset_pending, set reset_wake.
void sched_context_reset_built(TaskControlBlock &t) noexcept;
/// @brief Scoped wait/trap token hooks (reset token-exact release).
void sched_context_note_wait_scope_enter(TaskControlBlock &t,
                                         uint64_t token) noexcept;
void sched_context_note_wait_scope_exit(TaskControlBlock &t,
                                        uint64_t token) noexcept;
void sched_context_note_trap_scope_enter(TaskControlBlock &t,
                                         uint64_t tag) noexcept;
void sched_context_note_trap_scope_exit(TaskControlBlock &t,
                                        uint64_t tag) noexcept;

/// @brief Lock-free read+clear of the task abort code latch.
uint8_t sched_context_take_abort_code(TaskControlBlock &t) noexcept;
/// @brief Lock-free peek of the task abort code latch.
uint8_t sched_context_peek_abort_code(const TaskControlBlock &t) noexcept;
/// @brief Take/clear root latches (send_sync loop top).
bool sched_context_take_peer_overrun(TaskControlBlock &t) noexcept;
bool sched_context_take_sc_revoked(TaskControlBlock &t) noexcept;
/// @brief Clear client-side deferred-wake flag at send_sync exit.
void sched_context_clear_client_wait(TaskControlBlock &t) noexcept;

/// @brief Snapshot counters and reset for test isolation.
SchedContextStats sched_context_stats() noexcept;
void sched_context_snapshot_drain() noexcept;
void sched_context_snapshot_reset() noexcept;

// ---------------------------------------------------------------------------
// Carved-page hooks
// ---------------------------------------------------------------------------

/// @brief Initialise a freshly carved SchedContext page.
void sched_context_page_init(uint64_t phys) noexcept;
/// @brief Validate a carved SchedContext page (magic + non-DEAD).
bool sched_context_page_valid(uint64_t phys) noexcept;
/// @brief True when physical SC page has any pin or live reference.
bool sched_context_page_pinned_or_live(uint64_t phys) noexcept;
/// @brief Page invalidate at free.
void sched_context_page_invalidate(uint64_t phys) noexcept;

// ---------------------------------------------------------------------------
// Lock-taking wrappers (IrqGuard outer + SchedulerLockGuard inner; task
// context only, no scheduler lock held)
// ---------------------------------------------------------------------------

task::SchedContextError sched_context_bind_err(
    TaskControlBlock &target, cap::CarvedObjectCap *sc_cap, bool configure,
    uint64_t budget_c = 0, uint64_t period_t = 0) noexcept;
task::SchedContextError sched_context_unbind_err(
    TaskControlBlock &target, cap::CarvedObjectCap *sc_cap) noexcept;
task::SchedContextError sched_context_donate_explicit_err(
    TaskControlBlock &donor, cap::CarvedObjectCap *sc_cap,
    TaskControlBlock &target) noexcept;
task::SchedContextError sched_context_donate_for_call_err(
    TaskControlBlock &caller, TaskControlBlock &dest) noexcept;
bool sched_context_note_reply_delivered(TaskControlBlock &server,
                                        TaskControlBlock &client) noexcept;
bool sched_context_return_on_receive_block(TaskControlBlock &server) noexcept;
bool sched_context_return_on_running_exit(TaskControlBlock &server,
                                          bool discard_popped) noexcept;
bool sched_context_abort_call(TaskControlBlock &caller,
                              TaskControlBlock *dest) noexcept;
void sched_context_service_pending() noexcept;
void sched_context_on_tcb_death(TaskControlBlock &dead) noexcept;
void sched_context_on_tcb_teardown(TaskControlBlock &dead) noexcept;
void sched_context_on_revoke(uint64_t phys) noexcept;
/// @brief Disposal fail-safe: returns true when safe to free the page.
bool sched_context_on_dispose(uint64_t phys) noexcept;
task::SchedContextError sched_context_attach_fault_endpoint(
    TaskControlBlock &server, cap::Endpoint *ep) noexcept;
task::SchedContextError sched_context_validate_fault_endpoint(
    cap::Endpoint *ep) noexcept;
void sched_context_update_priority(TaskControlBlock &task) noexcept;

/// @brief Tick scan called from Scheduler::on_tick under the tick lock.
void sched_context_tick_scan_locked(uint64_t now) noexcept;

/// @brief Non-blocking inbox emptiness probe (Queue rank, try_lock only).
bool sched_context_inbox_empty_trylock(MessageQueue &q) noexcept;

/// @brief Internal: find sidecar slot by direct (id, gen) scan. Caller
///        holds the scheduler lock.
void *sched_context_find_slot_locked(uint64_t task_id,
                                     uint64_t task_gen) noexcept;

/// @brief Internal: park helper for chain unwind (caller holds lock).
void sched_context_park_reset_sidecar_locked(TaskControlBlock &t,
                                             uint8_t abort_code) noexcept;

} // namespace kernel
