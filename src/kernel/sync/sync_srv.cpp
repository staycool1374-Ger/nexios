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

/// @file sync_srv.cpp
/// @brief Sync externalization proxy (issue #565, F12 strangler step a).
///        Whole translation unit is `#if CONFIG_SYNC_SRV`-guarded: the OFF
///        build (`0`, shipped default) yields an empty TU (no symbols), so
///        the link is byte-identical to the pre-#565 tree.
///
///        Wait discipline (INV-S2): the caller parks on its own TCB notify
///        (tagged wake word, token-checked). A non-matching word is held
///        aside (never silently consumed) and re-injected on every exit so
///        a later NOTIFY_WAIT still observes it; the hold slot is
///        last-wins, matching Notify overwrite semantics. Past
///        kSyncWakeMismatchLimit distinct mismatches the proxy cancels and
///        fails typed (fail-closed flood backstop). Server death wakes via
///        the armed reply_wait tags (INV-MK-11); a restart voids the arm via
///        the epoch check. blocked_in_recv stays clear: a message arrival
///        is not a wake event for this wait (the queue retains it for a
///        later receive — no loss, no spurious wakeups).

#include <kernel/sync/sync_srv.hpp>

#if CONFIG_SYNC_SRV

#include <kernel/ipc/ipc.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/sched_context.hpp>
#include <kernel/task/task.hpp>
#include <kernel/task/tick_watchdog.hpp> // issue #546-C wait-loop coverage
#include <kernel/arch/hal/irq_guard.hpp>
#include <kernel/arch/io.hpp>
#include <kernel/log/dmesg.hpp>
#include <kernel/syscall/syscall_errors.hpp>

namespace kernel::sync::sync_srv {
namespace {

/// @brief PID of the sync-srv daemon task (0 = unset).
uint64_t g_sync_srv_pid = 0;
/// @brief Proxy epoch (bumped on restart; server purges on increase).
uint32_t g_sync_srv_epoch = 1;
/// @brief BIND completed this epoch (version gate passed).
bool g_bound = false;
/// @brief Cached BIND failure (surfaced; the BIND RPC itself is
///        re-attempted on every call while unbound, so a transient server
///        error self-heals — success requires `status == 0` AND the
///        version echo).
int64_t g_bind_status = 0;

/// @brief Dead-owner record for the piggyback tombstone drain.
struct Tombstone {
    uint32_t owner_id;
    uint32_t owner_gen;
};

/// @brief Pending dead owners (F10 sizing: one slot per task, so a burst
///        of kills can never overflow the ring — the drain, not the ring,
///        is the bound).
Tombstone g_tombstones[CONFIG_SYNC_SRV_MAX_GROUPS] = {};
/// @brief Pending tombstone count (lock-free: written in teardown context).
uint64_t g_tombstone_count = 0;
/// @brief Lifetime tombstone drops past the ring (evidence counter).
uint64_t g_tombstone_drops_total = 0;
/// @brief Tombstone drops already reported via dmesg (report-once seam).
uint64_t g_tombstone_drops_reported = 0;
/// @brief Lifetime stale-wake consumptions (evidence counter).
uint64_t g_stale_wake_drops = 0;

/// @brief Fill the invariant RPC fields from the calling task.
/// @return false when no current task (no owner identity available).
bool fill_owner(SyncRpc &req) {
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return false;
    }
    req.epoch = sync_srv_epoch();
    req.owner_id = static_cast<uint32_t>(cur->id);
    req.owner_gen = cur->generation;
    return true;
}

/// @brief Validated-reply core: epoch + owner (id+gen) + op echo.
///        A mismatch is dropped by the caller (bounded re-wait / typed
///        fail), never consumed.
bool check_reply(const SyncRpc &req, const SyncRpc &reply) {
    return reply.epoch == sync_srv_epoch() &&
           reply.owner_id == req.owner_id &&
           reply.owner_gen == req.owner_gen &&
           reply.op == req.op;
}

/// @brief Single validated RPC round (no tombstone/bind side work).
bool rpc_once(const SyncRpc &req, SyncRpc &reply) {
    const uint64_t pid = get_sync_srv_pid();
    if (pid == 0 || !sync_srv_alive()) {
        return false;
    }
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return false;
    }
    // Issue #565 (audit S3-R3 a): the server must never call its own proxy
    // — it would spend the full CONFIG_SYNC_SRV_RPC_TIMEOUT_TICKS guard
    // waiting on itself. Fail fast with a typed refusal instead.
    if (cur->id == pid) {
        return false;
    }
    Message msg{};
    msg.type = static_cast<uint64_t>(req.op);
    msg.priority = cur->priority;
    __builtin_memcpy(msg.data, &req, sizeof(req));
    msg.data_size = sizeof(req);
    Message raw{};
    const errors::IpcError call_err = IPC::send_sync_bounded_err(
        pid, msg, raw, CONFIG_SYNC_SRV_RPC_TIMEOUT_TICKS);
    if (call_err == errors::IPC_ERR_TIMEOUT) {
        // INV-MK-3: bound expiry is fail-noisy, never silent.
        log::dmesg_push_sev(log::ErrorSubsystem::SYNC,
                            log::kDmesgBase_SYNC + 20, log::LogSeverity::WARN,
                            "Sync: sync-srv RPC bound expired", cur->id);
        return false;
    }
    if (call_err != errors::IPC_ERR_OK) {
        return false;
    }
    if (raw.sender_id != pid) {
        return false;
    }
    if (raw.data_size != sizeof(reply)) {
        return false;
    }
    __builtin_memcpy(&reply, raw.data, sizeof(reply));
    // Reply identity: epoch + owner (id+gen) + op echo. A mismatch is
    // dropped by the caller (bounded re-wait), never consumed.
    if (!check_reply(req, reply)) {
        return false;
    }
    return true;
}

/// @brief Best-effort tombstone flush (piggyback path): one OWNER_DEAD
///        datagram per latched owner. One-way NONBLOCK sends — the server
///        sends no reply to OWNER_DEAD, so a bounded wait would only burn
///        kRpcGuardTicks per tombstone and litter the client queue with
///        unconsumable replies. Leftovers stay ringed for the next proxy
///        call. A drop past the ring is counted (fail-noisy via the +22
///        row reported from task context in sync_srv_rpc, never from the
///        teardown context that latched it).
void drain_tombstones() {
    const uint64_t pending =
        __atomic_load_n(&g_tombstone_count, __ATOMIC_ACQUIRE);
    if (pending == 0) {
        return;
    }
    const uint64_t server_pid = get_sync_srv_pid();
    if (server_pid == 0 || !sync_srv_alive()) {
        return;
    }
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return;
    }
    uint64_t limit = pending;
    if (limit > CONFIG_SYNC_SRV_MAX_GROUPS) {
        limit = CONFIG_SYNC_SRV_MAX_GROUPS;
    }
    for (uint64_t idx = 0; idx < limit; ++idx) {
        SyncRpc req{};
        req.op = static_cast<uint8_t>(SyncSrvOp::OWNER_DEAD);
        req.epoch = sync_srv_epoch();
        req.owner_id = g_tombstones[idx].owner_id;
        req.owner_gen = g_tombstones[idx].owner_gen;
        Message msg{};
        msg.type = static_cast<uint64_t>(req.op);
        msg.priority = cur->priority;
        __builtin_memcpy(msg.data, &req, sizeof(req));
        msg.data_size = sizeof(req);
        (void)IPC::send(server_pid, msg, IpcFlags::NONBLOCK);
    }
    __atomic_store_n(&g_tombstone_count, 0, __ATOMIC_RELEASE);
}

/// @brief Lazy BIND (version gate): the first proxy RPC per epoch stamps
///        kSyncSrvWireVersion; the proxy stays unbound and every call in
///        the epoch re-attempts the BIND; a mismatched version answers
///        -EPROTO and the epoch is refused (fail-closed, never guesses).
bool ensure_bound() {
    if (__atomic_load_n(&g_bound, __ATOMIC_ACQUIRE)) {
        return __atomic_load_n(&g_bind_status, __ATOMIC_ACQUIRE) == 0;
    }
    SyncRpc req{};
    req.op = static_cast<uint8_t>(SyncSrvOp::BIND);
    req.arg0 = kSyncSrvWireVersion;
    if (!fill_owner(req)) {
        return false;
    }
    SyncRpc reply{};
    if (!rpc_once(req, reply)) {
        return false;
    }
    if (reply.status != 0) {
        __atomic_store_n(&g_bind_status,
                         static_cast<int64_t>(reply.status),
                         __ATOMIC_RELEASE);
        return false;
    }
    if (reply.arg0 != kSyncSrvWireVersion) {
        __atomic_store_n(&g_bind_status, -1, __ATOMIC_RELEASE);
        return false;
    }
    __atomic_store_n(&g_bind_status, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_bound, true, __ATOMIC_RELEASE);
    return true;
}

/// @brief Clear every wait marker the park armed (all exit paths share
///        it): death tags, waiter detach, RUNNING restore, budget span,
///        IRQ restore. Mirrors the timer_srv wait_for_fire exit arms.
void clear_wait_state(TaskControlBlock &task, bool irq_on_entry) {
    __atomic_store_n(&task.reply_wait, false, __ATOMIC_RELEASE);
    __atomic_store_n(&task.reply_wait_dest_id, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&task.reply_wait_dest_gen, 0, __ATOMIC_RELEASE);
    if (task.in_ready_queue_) {
        Scheduler::dequeue_ready(task);
    }
    task.state = TaskState::RUNNING;
    (void)task.notify.remove_waiter(task);
    if (irq_on_entry) {
        // The park spans the sporadic budget (timer_srv precedent).
        task.remaining_ticks = task.period_ticks;
        arch::sti(); // Issue #513: restore IRQ-on (slow path).
    }
}

} // namespace

void set_sync_srv_pid(uint64_t pid) {
    __atomic_store_n(&g_sync_srv_pid, pid, __ATOMIC_RELAXED);
}

uint64_t get_sync_srv_pid() {
    return __atomic_load_n(&g_sync_srv_pid, __ATOMIC_RELAXED);
}

bool sync_srv_alive() {
    const uint64_t pid = get_sync_srv_pid();
    if (pid == 0) {
        return false;
    }
    auto *srv = Scheduler::find_task(pid);
    if (srv == nullptr) {
        return false;
    }
    return srv->state != TaskState::TERMINATED &&
           srv->state != TaskState::REAPED;
}

uint32_t sync_srv_epoch() {
    return __atomic_load_n(&g_sync_srv_epoch, __ATOMIC_ACQUIRE);
}

void sync_srv_bump_epoch() {
    __atomic_fetch_add(&g_sync_srv_epoch, 1U, __ATOMIC_ACQUIRE);
    __atomic_store_n(&g_tombstone_count, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_bound, false, __ATOMIC_RELEASE);
    __atomic_store_n(&g_bind_status, 0, __ATOMIC_RELEASE);
}

void on_restart(uint64_t pid) {
    set_sync_srv_pid(pid);
    sync_srv_bump_epoch();
}

void note_dead_owner(uint32_t owner_id, uint32_t owner_gen) {
    // Lock-free ring write (teardown context: no locks, no IPC, no
    // dmesg — the drop count is reported from task context in
    // sync_srv_rpc via the +22 row).
    uint64_t count =
        __atomic_load_n(&g_tombstone_count, __ATOMIC_RELAXED);
    if (count >= CONFIG_SYNC_SRV_MAX_GROUPS) {
        __atomic_fetch_add(&g_tombstone_drops_total, 1ULL,
                           __ATOMIC_RELAXED);
        return;
    }
    g_tombstones[count].owner_id = owner_id;
    g_tombstones[count].owner_gen = owner_gen;
    __atomic_store_n(&g_tombstone_count, count + 1, __ATOMIC_RELAXED);
}

uint64_t tombstone_drops_total() {
    return __atomic_load_n(&g_tombstone_drops_total, __ATOMIC_ACQUIRE);
}

uint64_t stale_wake_drops_total() {
    return __atomic_load_n(&g_stale_wake_drops, __ATOMIC_ACQUIRE);
}

/// @brief Generic RPC: version-gated, tombstone-draining, bounded,
///        validated reply. Fail-closed (server down, timeout, or reply
///        mismatch) with the waiter's block never held.
bool sync_srv_rpc(const SyncRpc &req, SyncRpc &reply) {
    if (!ensure_bound()) {
        return false;
    }
    drain_tombstones();
    if (!rpc_once(req, reply)) {
        return false;
    }
    // Fail-noisy tombstone drops (task context only — the funnel that
    // latched them cannot log).
    const uint64_t drops = tombstone_drops_total();
    if (drops !=
        __atomic_load_n(&g_tombstone_drops_reported, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&g_tombstone_drops_reported, drops,
                         __ATOMIC_RELEASE);
        auto *cur = Scheduler::current_task();
        log::dmesg_push_sev(log::ErrorSubsystem::SYNC,
                            log::kDmesgBase_SYNC + 22, log::LogSeverity::WARN,
                            "Sync: sync-srv tombstone dropped (ring full)",
                            cur != nullptr ? cur->id : 0);
    }
    return true;
}

uint64_t sys_event_set_srv(uint64_t target_id, uint64_t bits) {
    // Legacy parity: sys_event_set never validated the id (find_task
    // only) — the proxy keeps the exact refusal shape. The target's
    // generation is captured here so the server keys the group on a
    // live (id, gen); owner_* always names the CALLER (reply target —
    // the M3 rendezvous routes replies by sender+token to the caller).
    auto *target = Scheduler::find_task(target_id);
    if (target == nullptr) {
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
    const uint32_t target_gen = target->generation;
    SyncRpc req{};
    req.op = static_cast<uint8_t>(SyncSrvOp::SET);
    if (!fill_owner(req)) {
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
    req.arg0 = target_id;
    req.arg1 = target_gen;
    req.bits = bits;
    SyncRpc reply{};
    if (!sync_srv_rpc(req, reply)) {
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
    if (reply.status != 0) {
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
    return static_cast<uint64_t>(errors::SYS_ERR_OK);
}

uint64_t sys_event_wait_srv(uint64_t wanted, uint64_t clear_on_exit) {
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
    if (sched_context_forbids_blocking_wait(cur)) {
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
    const bool irq_on_entry = arch::interrupts_enabled();
    // Per-wait token: distinguishes consecutive EVENT_WAIT arms of this
    // task so a stale tagged wake can never satisfy a newer wait. Never
    // zero (Notify treats 0 as empty).
    uint32_t token = ++cur->sync_srv_wait_token;
    if (token == 0) {
        token = ++cur->sync_srv_wait_token;
    }
    SyncRpc req{};
    req.op = static_cast<uint8_t>(SyncSrvOp::WAIT_ARM);
    req.flags = clear_on_exit != 0 ? kSyncFlagClearOnExit : 0;
    if (!fill_owner(req)) {
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
    req.bits = wanted;
    req.arg0 = token;
    req.arg1 = clear_on_exit != 0 ? 1 : 0;
    SyncRpc reply{};
    if (!sync_srv_rpc(req, reply)) {
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
    if ((reply.flags & kSyncFlagSatisfied) != 0) {
        return static_cast<uint64_t>(errors::SYS_ERR_OK);
    }
    if ((reply.flags & kSyncFlagArmed) == 0 ||
        static_cast<uint32_t>(reply.arg0) != token) {
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
    // Park: the caller sleeps on its own TCB notify (tagged wake word)
    // with reply_wait death cover (INV-MK-11). Every lap re-checks the
    // word first (Dekker: a wake stored between the check and the park
    // is consumed, never slept through), then server liveness, then
    // parks. No lap spins without parking: after a consume the word is
    // empty, so the error-returning wait below always parks.
    const uint64_t server_pid = get_sync_srv_pid();
    const uint32_t arm_epoch = sync_srv_epoch();
    auto *arm_server = Scheduler::find_task(server_pid);
    const uint32_t arm_srv_gen =
        arm_server != nullptr ? arm_server->generation : 0;
    bool parked_once = false;
    uint64_t saved_foreign = 0;
    bool have_saved_foreign = false;
    uint32_t mismatch_count = 0;
    for (;;) {
        uint64_t value = 0;
        if (cur->notify.try_wait(&value)) {
            if (is_sync_wake(value) && sync_wake_token(value) == token) {
                if (have_saved_foreign) {
                    cur->notify.notify(saved_foreign);
                }
                clear_wait_state(*cur, irq_on_entry);
                return static_cast<uint64_t>(errors::SYS_ERR_OK);
            }
            if (is_sync_wake(value)) {
                // Stale own-tag wake (a previous token): consume and
                // count — it must never satisfy this wait.
                __atomic_fetch_add(&g_stale_wake_drops, 1ULL,
                                   __ATOMIC_RELAXED);
            } else if (value != 0) {
                // Foreign pulse (IRQ NOTIFY, death/pager pulse, plain
                // NOTIFY): hold aside for re-injection on exit —
                // restoring it to the word now would let the sync wake
                // overwrite it (last-wins), which is exactly the silent
                // consumption I6 forbids. Last-wins on repeats, matching
                // Notify overwrite semantics.
                saved_foreign = value;
                have_saved_foreign = true;
            }
            ++mismatch_count;
            if (mismatch_count > kSyncWakeMismatchLimit) {
                log::dmesg_push_sev(
                    log::ErrorSubsystem::SYNC,
                    log::kDmesgBase_SYNC + 21, log::LogSeverity::WARN,
                    "Sync: stale sync-srv wake rejected", cur->id);
                break;
            }
        }
        // Destination death: the wake will never come (INV-MK-11 waker
        // is armed via reply_wait below; a restart voids the arm via
        // the epoch check).
        auto *dest = Scheduler::find_task(server_pid);
        const bool dest_gone =
            dest == nullptr || dest->state == TaskState::TERMINATED ||
            dest->state == TaskState::REAPED ||
            (parked_once && dest->generation != arm_srv_gen) ||
            sync_srv_epoch() != arm_epoch;
        if (dest_gone) {
            break;
        }
        // Publish the death-wake channel, then park in the audited
        // notify primitive (registers waiter_ + BLOCKED + dequeue under
        // its own lock, immediate wake on notify — no tick wait, no
        // lost-wake window: a value stored between the try_wait above
        // and this call is consumed, never slept through).
        __atomic_store_n(&cur->reply_wait_dest_id, server_pid,
                         __ATOMIC_RELEASE);
        __atomic_store_n(&cur->reply_wait_dest_gen,
                         dest != nullptr ? dest->generation : 0,
                         __ATOMIC_RELAXED);
        __atomic_store_n(&cur->reply_wait, true, __ATOMIC_RELEASE);
        parked_once = true;
        const errors::SyncError wait_err = cur->notify.wait_err(&value);
        if (wait_err == errors::SYNC_ERR_OK) {
            if (is_sync_wake(value) && sync_wake_token(value) == token) {
                if (have_saved_foreign) {
                    cur->notify.notify(saved_foreign);
                }
                clear_wait_state(*cur, irq_on_entry);
                return static_cast<uint64_t>(errors::SYS_ERR_OK);
            }
            if (is_sync_wake(value)) {
                __atomic_fetch_add(&g_stale_wake_drops, 1ULL,
                                   __ATOMIC_RELAXED);
            } else if (value != 0) {
                saved_foreign = value;
                have_saved_foreign = true;
            }
            ++mismatch_count;
            if (mismatch_count > kSyncWakeMismatchLimit) {
                log::dmesg_push_sev(
                    log::ErrorSubsystem::SYNC,
                    log::kDmesgBase_SYNC + 21, log::LogSeverity::WARN,
                    "Sync: stale sync-srv wake rejected", cur->id);
                break;
            }
            continue;
        }
        if (wait_err == errors::SYNC_ERR_ALREADY_WAITING) {
            // Impossible in this flow (waiter_ is always clear at entry:
            // every wait resolves before the lap ends) — detach and
            // re-lap defensively, counted toward the flood ceiling.
            (void)cur->notify.remove_waiter(*cur);
            ++mismatch_count;
            if (mismatch_count > kSyncWakeMismatchLimit) {
                break;
            }
            continue;
        }
        // NO_TASK / INTERRUPTED (IRQs off on entry): cannot park.
        break;
    }
    // Fail path: best-effort disarm (one-way, no reply — the server may
    // be dying; a bounded wait here would burn the guard on the exact
    // path that must stay fast), then shared exit arms. A held-aside
    // foreign pulse is re-injected first so no notify value is ever
    // silently consumed.
    if (sync_srv_alive()) {
        SyncRpc cancel{};
        cancel.op = static_cast<uint8_t>(SyncSrvOp::WAIT_CANCEL);
        if (fill_owner(cancel)) {
            cancel.arg0 = token;
            Message cancel_msg{};
            cancel_msg.type = static_cast<uint64_t>(cancel.op);
            cancel_msg.priority = cur->priority;
            __builtin_memcpy(cancel_msg.data, &cancel, sizeof(cancel));
            cancel_msg.data_size = sizeof(cancel);
            (void)IPC::send(get_sync_srv_pid(), cancel_msg,
                            IpcFlags::NONBLOCK);
        }
    }
    if (have_saved_foreign) {
        cur->notify.notify(saved_foreign);
    }
    clear_wait_state(*cur, irq_on_entry);
    // Yield once so a freshly restarted server is observable without an
    // extra tick (death wake landed us here; the rebind needs a lap).
    kernel::tick_watchdog::checkpoint("sync_srv:wait_cancel");
    return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
}

} // namespace kernel::sync::sync_srv

#endif // CONFIG_SYNC_SRV
