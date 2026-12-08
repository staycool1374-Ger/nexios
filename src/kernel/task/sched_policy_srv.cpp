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

/// @file sched_policy_srv.cpp
/// @brief Scheduler-policy externalization proxy (issue #568, F15).
///        Whole TU is `#if CONFIG_SCHED_POLICY_SRV`: the OFF build has no
///        symbols here at all (empty TU), so the shipped kernel path is
///        untouched by construction. State is file-owned (no
///        global_state.cpp entry), mirroring sync_srv/shm_mgr/entropy_srv.
///
///        Concurrency (S3): this TU takes no lock and must never be called
///        from under the scheduler lock, a quiesce window or an IRQ-off
///        region - the placement RPC is issued by the SET_AFFINITY syscall
///        handler *above* Scheduler::set_affinity_err. Every index and
///        counter is `__atomic_*` on every side (release/acquire on
///        publish). The teardown latch (`note_dead_owner`) runs inside
///        TaskControlBlock::cleanup(): atomic ring reservation + payload
///        store + counter, no lock, no IPC, no dmesg.

#include <kernel/task/sched_policy_srv.hpp>

#if CONFIG_SCHED_POLICY_SRV

#include <kernel/ipc/ipc.hpp>
#include <kernel/log/dmesg.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <string.hpp>

namespace kernel::sched::sched_policy_srv {
namespace {

/// @brief PID of the sched-policy daemon task (0 = unset).
uint64_t g_pid = 0;
/// @brief TCB generation captured with g_pid (recycled-id guard).
uint32_t g_generation = 0;
/// @brief Proxy epoch (bumped on restart; server purges on increase).
uint32_t g_epoch = 1;

/// @brief Dead-owner record for the piggyback tombstone drain.
struct Tombstone {
    uint32_t owner_id;
    uint32_t owner_gen;
};

/// @brief Pending dead owners, one slot per task (a kill burst can never
///        overflow the ring - the drain, not the ring, is the bound).
Tombstone g_tombstones[CONFIG_SCHED_POLICY_SRV_MAX_OWNERS] = {};
/// @brief Drain cursor (index of the oldest undelivered record).
uint64_t g_tombstone_head = 0;
/// @brief Reservation counter (index one past the newest record).
uint64_t g_tombstone_tail = 0;
/// @brief Single-drainer claim (a second concurrent drain returns: the
///        active drainer or the next place delivers the records).
bool g_drain_busy = false;
/// @brief Lifetime tombstone drops past the ring (evidence counter).
uint64_t g_tombstone_drops = 0;
/// @brief Tombstone drops already reported via dmesg (report-once seam).
uint64_t g_tombstone_drops_reported = 0;
/// @brief Lifetime OWNER_DEAD messages drained (evidence counter).
uint64_t g_owner_dead_sent = 0;
/// @brief Lifetime OWNER_DEAD sends refused (notices retained).
uint64_t g_owner_dead_refused = 0;

/// @brief Evidence counters.
PlaceStats g_stats = {};
/// @brief Shared one-in-64 rate limiter for the WARN rows.
uint64_t g_warn_count = 0;

#if CONFIG_SCHED_POLICY_SRV_FAULT_INJECT
/// @brief TEST-ONLY forced generation-conjunct failure.
bool g_force_stale_target = false;
/// @brief TEST-ONLY forced state-conjunct failure.
bool g_force_dead_target = false;
#endif

/// @brief One-in-64 rate limiter for WARN rows (shared counter).
bool rate_limit_hit(uint64_t &counter) noexcept {
    return (__atomic_fetch_add(&counter, 1ULL, __ATOMIC_RELAXED) % 64) == 0;
}

/// @brief The single liveness predicate (S7): present, not
///        TERMINATED/REAPED, generation match. Both the PID cell and the
///        post-RPC target use it - no second definition.
bool liveness_ok(const TaskControlBlock *target, uint32_t generation) {
    return target != nullptr && target->state != TaskState::TERMINATED &&
           target->state != TaskState::REAPED &&
           target->generation == generation;
}

/// @brief Derive the target class (pointer-free data only).
SchedPolicyClass class_of(const TaskControlBlock &target) {
    if (target.is_user_) {
        return SchedPolicyClass::USER;
    }
    if (target.period_ticks != 0) {
        return SchedPolicyClass::KERNEL_RT;
    }
    return SchedPolicyClass::KERNEL;
}

/// @brief Validated-reply core: epoch + owner (id+gen) + target (id+gen)
///        + op echo. The epoch is compared against the *request's* epoch,
///        so a reply carrying a newer epoch (in-flight PD restart) is
///        rejected too, never consumed as a verdict (F4).
bool check_reply(const SchedPolicyRpc &req, const SchedPolicyRpc &reply) {
    return reply.epoch == req.epoch && reply.owner_id == req.owner_id &&
           reply.owner_gen == req.owner_gen &&
           reply.target_id == req.target_id &&
           reply.target_gen == req.target_gen && reply.op == req.op;
}

/// @brief Single validated RPC round (bounded, INV-MK-3).
bool rpc(const SchedPolicyRpc &req, SchedPolicyRpc &reply) {
    const uint64_t pid = get_pid();
    if (pid == 0 || !alive()) {
        return false;
    }
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return false;
    }
    // The server must never call its own proxy: it would spend the full
    // CONFIG_SCHED_POLICY_SRV_RPC_TIMEOUT_TICKS waiting on itself.
    if (cur->id == pid) {
        return false;
    }
    Message msg{};
    msg.type = static_cast<uint64_t>(req.op);
    __builtin_memcpy(msg.data, &req, sizeof(req));
    msg.data_size = sizeof(req);
    Message raw{};
    const auto err =
        IPC::send_sync_bounded_err(pid, msg, raw,
                                   CONFIG_SCHED_POLICY_SRV_RPC_TIMEOUT_TICKS);
    if (err != errors::IPC_ERR_OK) {
        if (err == errors::IPC_ERR_TIMEOUT) {
            __atomic_fetch_add(&g_stats.rpc_timeout, 1ULL, __ATOMIC_RELAXED);
            if (rate_limit_hit(g_warn_count)) {
                log::dmesg_push_sev(log::ErrorSubsystem::DAEMON,
                                    log::kDmesgBase_DAEMON + 31,
                                    log::LogSeverity::WARN,
                                    "Sched-policy: place RPC bound expired", 0);
            }
        }
        return false;
    }
    if (raw.sender_id != pid || raw.data_size != sizeof(reply)) {
        return false;
    }
    __builtin_memcpy(&reply, raw.data, sizeof(reply));
    return check_reply(req, reply);
}

/// @brief One-way OWNER_DEAD drain (no reply, so no guard is burned).
///        A refused send stops the drain and advances the head only over
///        the accepted prefix: the remainder stays latched for the next
///        place (F3 - a notice is never lost silently).
void drain_tombstones() {
    const uint64_t pid = get_pid();
    if (pid == 0 || !alive()) {
        // Without a live server the records cannot be delivered; keep
        // them for the next live drain rather than dropping silently.
        return;
    }
    // One drainer at a time: two concurrent drains would advance the head
    // twice for the same records and skip notices. A second drainer
    // returns - the active one (or the next place) delivers.
    if (__atomic_exchange_n(&g_drain_busy, true, __ATOMIC_ACQ_REL)) {
        return;
    }
    const uint64_t head =
        __atomic_load_n(&g_tombstone_head, __ATOMIC_ACQUIRE);
    const uint64_t tail =
        __atomic_load_n(&g_tombstone_tail, __ATOMIC_ACQUIRE);
    uint64_t pending = tail - head;
    if (pending > CONFIG_SCHED_POLICY_SRV_MAX_OWNERS) {
        pending = CONFIG_SCHED_POLICY_SRV_MAX_OWNERS;
    }
    uint64_t accepted = 0;
    for (; accepted < pending; ++accepted) {
        const uint64_t slot =
            (head + accepted) % CONFIG_SCHED_POLICY_SRV_MAX_OWNERS;
        SchedPolicyRpc req{};
        req.op = static_cast<uint8_t>(SchedPolicyOp::OWNER_DEAD);
        req.owner_id = __atomic_load_n(&g_tombstones[slot].owner_id,
                                       __ATOMIC_RELAXED);
        req.owner_gen = __atomic_load_n(&g_tombstones[slot].owner_gen,
                                        __ATOMIC_RELAXED);
        Message msg{};
        msg.type = static_cast<uint64_t>(req.op);
        __builtin_memcpy(msg.data, &req, sizeof(req));
        msg.data_size = sizeof(req);
        if (!IPC::send(pid, msg, IpcFlags::NONBLOCK)) {
            break;
        }
        __atomic_fetch_add(&g_owner_dead_sent, 1ULL, __ATOMIC_RELAXED);
    }
    if (accepted != 0) {
        __atomic_fetch_add(&g_tombstone_head, accepted, __ATOMIC_ACQ_REL);
    }
    if (accepted < pending) {
        __atomic_fetch_add(&g_owner_dead_refused, 1ULL, __ATOMIC_RELAXED);
        if (rate_limit_hit(g_warn_count)) {
            log::dmesg_push_sev(
                log::ErrorSubsystem::DAEMON, log::kDmesgBase_DAEMON + 34,
                log::LogSeverity::WARN,
                "Sched-policy: owner-death notice refused (retained)", 0);
        }
    }
    __atomic_store_n(&g_drain_busy, false, __ATOMIC_RELEASE);
}

} // namespace

void set_pid(uint64_t pid) {
    uint32_t gen = 0;
    if (pid != 0) {
        auto *task = Scheduler::find_task(pid);
        if (task != nullptr) {
            gen = task->generation;
        }
    }
    __atomic_store_n(&g_generation, gen, __ATOMIC_RELEASE);
    __atomic_store_n(&g_pid, pid, __ATOMIC_RELEASE);
}

uint64_t get_pid() {
    return __atomic_load_n(&g_pid, __ATOMIC_ACQUIRE);
}

uint32_t get_generation() {
    return __atomic_load_n(&g_generation, __ATOMIC_ACQUIRE);
}

bool alive() {
    const uint64_t pid = get_pid();
    if (pid == 0) {
        return false;
    }
    return liveness_ok(Scheduler::find_task(pid), get_generation());
}

uint32_t epoch() {
    return __atomic_load_n(&g_epoch, __ATOMIC_ACQUIRE);
}

bool is_self() {
    auto *cur = Scheduler::current_task();
    if (cur == nullptr || get_pid() == 0) {
        return false;
    }
    // Generation-tagged: a recycled id in the death->restart window must
    // not be mistaken for the PD (same discipline as entropy_srv).
    return cur->id == get_pid() && cur->generation == get_generation();
}

void note_dead_owner(uint32_t owner_id, uint32_t owner_gen) {
    // Reservation first: a load-then-store would race two concurrent
    // cleanups into one slot (lost tombstone -> stale budget row). The
    // drainer advances the head, so a reserved-but-unfilled payload is
    // best-effort: the PD validates (id, gen) and discards a torn record.
    const uint64_t slot =
        __atomic_fetch_add(&g_tombstone_tail, 1ULL, __ATOMIC_ACQ_REL);
    const uint64_t head =
        __atomic_load_n(&g_tombstone_head, __ATOMIC_ACQUIRE);
    if (slot - head >= CONFIG_SCHED_POLICY_SRV_MAX_OWNERS) {
        __atomic_fetch_add(&g_tombstone_drops, 1ULL, __ATOMIC_RELAXED);
        return;
    }
    const uint64_t index = slot % CONFIG_SCHED_POLICY_SRV_MAX_OWNERS;
    __atomic_store_n(&g_tombstones[index].owner_id, owner_id,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&g_tombstones[index].owner_gen, owner_gen,
                     __ATOMIC_RELAXED);
}

void on_restart(uint64_t pid) {
    set_pid(pid);
    __atomic_fetch_add(&g_epoch, 1U, __ATOMIC_ACQ_REL);
    __atomic_store_n(&g_tombstone_tail, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_tombstone_head, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_drain_busy, false, __ATOMIC_RELEASE);
}

PlaceVerdict place(TaskControlBlock &target, uint64_t requested_mask,
                   uint64_t &mask_out) {
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return PlaceVerdict::KERNEL;
    }
    const uint64_t pid = get_pid();
    if (pid == 0 || !alive()) {
        __atomic_fetch_add(&g_stats.fallback, 1ULL, __ATOMIC_RELAXED);
        if (rate_limit_hit(g_warn_count)) {
            log::dmesg_push_sev(
                log::ErrorSubsystem::DAEMON, log::kDmesgBase_DAEMON + 32,
                log::LogSeverity::WARN,
                "Sched-policy: placement fallback (kernel mechanism)", 0);
        }
        return PlaceVerdict::KERNEL;
    }
    if (is_self()) {
        // Self leg: the PD's own placement request is served by the
        // kernel mechanism directly - never an RPC to itself.
        __atomic_fetch_add(&g_stats.self_leg, 1ULL, __ATOMIC_RELAXED);
        return PlaceVerdict::KERNEL;
    }
    // S11: the wire carries 32-bit ids. A wide id fails closed to the
    // kernel leg instead of truncating into the wire.
    if (cur->id > 0xFFFFFFFFULL || target.id > 0xFFFFFFFFULL) {
        __atomic_fetch_add(&g_stats.fallback, 1ULL, __ATOMIC_RELAXED);
        return PlaceVerdict::KERNEL;
    }
    SchedPolicyRpc req{};
    req.op = static_cast<uint8_t>(SchedPolicyOp::PLACE);
    req.epoch = epoch();
    req.owner_id = static_cast<uint32_t>(cur->id);
    req.owner_gen = cur->generation;
    req.target_id = static_cast<uint32_t>(target.id);
    req.target_gen = target.generation;
    // A wide parent id is sent as 0 (never a truncated false family
    // match): 0 matches no owner id, so the PD still treats it as
    // cross-family and denies.
    req.target_parent = target.parent_id > 0xFFFFFFFFULL
                            ? 0U
                            : static_cast<uint32_t>(target.parent_id);
    req.target_class = static_cast<uint8_t>(class_of(target));
    req.requested_mask = requested_mask;
    drain_tombstones();
    __atomic_fetch_add(&g_stats.place_rpc, 1ULL, __ATOMIC_RELAXED);
    SchedPolicyRpc reply{};
    if (!rpc(req, reply)) {
        // No server, bound expiry or identity mismatch: never a verdict,
        // fail-open to the certified mechanism even at ENFORCE=1 (F4).
        __atomic_fetch_add(&g_stats.fallback, 1ULL, __ATOMIC_RELAXED);
        if (rate_limit_hit(g_warn_count)) {
            log::dmesg_push_sev(
                log::ErrorSubsystem::DAEMON, log::kDmesgBase_DAEMON + 32,
                log::LogSeverity::WARN,
                "Sched-policy: placement fallback (kernel mechanism)", 0);
        }
        return PlaceVerdict::KERNEL;
    }
    if (reply.status != 0) {
        __atomic_fetch_add(&g_stats.deny, 1ULL, __ATOMIC_RELAXED);
        if (rate_limit_hit(g_warn_count)) {
            log::dmesg_push_sev(log::ErrorSubsystem::DAEMON,
                                log::kDmesgBase_DAEMON + 33,
                                log::LogSeverity::WARN,
                                "Sched-policy: placement denied", 0);
        }
        return CONFIG_SCHED_POLICY_SRV_ENFORCE ? PlaceVerdict::DENY
                                               : PlaceVerdict::KERNEL;
    }
    const uint64_t admitted_mask = requested_mask & reply.granted_mask;
    if (admitted_mask == 0) {
        __atomic_fetch_add(&g_stats.deny, 1ULL, __ATOMIC_RELAXED);
        if (rate_limit_hit(g_warn_count)) {
            log::dmesg_push_sev(log::ErrorSubsystem::DAEMON,
                                log::kDmesgBase_DAEMON + 33,
                                log::LogSeverity::WARN,
                                "Sched-policy: placement denied", 0);
        }
        return CONFIG_SCHED_POLICY_SRV_ENFORCE ? PlaceVerdict::DENY
                                               : PlaceVerdict::KERNEL;
    }
    if (admitted_mask == requested_mask) {
        __atomic_fetch_add(&g_stats.admitted, 1ULL, __ATOMIC_RELAXED);
    } else {
        __atomic_fetch_add(&g_stats.narrowed, 1ULL, __ATOMIC_RELAXED);
    }
    mask_out = admitted_mask;
    return PlaceVerdict::ADMIT;
}

bool target_live(const TaskControlBlock *target, uint32_t generation) {
#if CONFIG_SCHED_POLICY_SRV_FAULT_INJECT
    if (__atomic_load_n(&g_force_stale_target, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&g_force_dead_target, __ATOMIC_ACQUIRE)) {
        __atomic_fetch_add(&g_stats.stale_target, 1ULL, __ATOMIC_RELAXED);
        return false;
    }
#endif
    if (!liveness_ok(target, generation)) {
        __atomic_fetch_add(&g_stats.stale_target, 1ULL, __ATOMIC_RELAXED);
        return false;
    }
    return true;
}

void snapshot_reset() {
    __atomic_store_n(&g_pid, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_generation, 0U, __ATOMIC_RELEASE);
    __atomic_store_n(&g_epoch, 1U, __ATOMIC_RELEASE);
    __atomic_store_n(&g_tombstone_tail, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_tombstone_head, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_drain_busy, false, __ATOMIC_RELEASE);
    __atomic_store_n(&g_tombstone_drops, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_tombstone_drops_reported, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_owner_dead_sent, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_owner_dead_refused, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_warn_count, 0ULL, __ATOMIC_RELEASE);
#if CONFIG_SCHED_POLICY_SRV_FAULT_INJECT
    __atomic_store_n(&g_force_stale_target, false, __ATOMIC_RELEASE);
    __atomic_store_n(&g_force_dead_target, false, __ATOMIC_RELEASE);
#endif
    stats_reset();
}

PlaceStats stats() {
    PlaceStats out{};
    out.place_rpc = __atomic_load_n(&g_stats.place_rpc, __ATOMIC_RELAXED);
    out.admitted = __atomic_load_n(&g_stats.admitted, __ATOMIC_RELAXED);
    out.narrowed = __atomic_load_n(&g_stats.narrowed, __ATOMIC_RELAXED);
    out.deny = __atomic_load_n(&g_stats.deny, __ATOMIC_RELAXED);
    out.fallback = __atomic_load_n(&g_stats.fallback, __ATOMIC_RELAXED);
    out.rpc_timeout = __atomic_load_n(&g_stats.rpc_timeout, __ATOMIC_RELAXED);
    out.self_leg = __atomic_load_n(&g_stats.self_leg, __ATOMIC_RELAXED);
    out.stale_target =
        __atomic_load_n(&g_stats.stale_target, __ATOMIC_RELAXED);
    out.owner_dead_sent =
        __atomic_load_n(&g_owner_dead_sent, __ATOMIC_RELAXED);
    out.owner_dead_refused =
        __atomic_load_n(&g_owner_dead_refused, __ATOMIC_RELAXED);
    out.tombstone_drops =
        __atomic_load_n(&g_tombstone_drops, __ATOMIC_RELAXED);
    return out;
}

void stats_reset() {
    __atomic_store_n(&g_stats.place_rpc, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_stats.admitted, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_stats.narrowed, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_stats.deny, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_stats.fallback, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_stats.rpc_timeout, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_stats.self_leg, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_stats.stale_target, 0ULL, __ATOMIC_RELAXED);
}

#if CONFIG_SCHED_POLICY_SRV_FAULT_INJECT
void force_stale_target(bool enabled) {
    __atomic_store_n(&g_force_stale_target, enabled, __ATOMIC_RELEASE);
}

void force_dead_target(bool enabled) {
    __atomic_store_n(&g_force_dead_target, enabled, __ATOMIC_RELEASE);
}

bool stale_target_forced() {
    return __atomic_load_n(&g_force_stale_target, __ATOMIC_ACQUIRE);
}

bool dead_target_forced() {
    return __atomic_load_n(&g_force_dead_target, __ATOMIC_ACQUIRE);
}
#endif

} // namespace kernel::sched::sched_policy_srv

#endif // CONFIG_SCHED_POLICY_SRV
