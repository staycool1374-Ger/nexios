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

/// @file log_srv.cpp
/// @brief Log-sink PD proxy (issue #51; completed by issue #569, F16).
///        Whole TU is `#if CONFIG_LOG_SRV`-guarded: the OFF build (`0`,
///        shipped default) yields an empty TU (no symbols), so the link is
///        byte-identical to the pre-#51 tree. State is file-owned (no
///        global_state.cpp entry), mirroring entropy_srv/sched_policy_srv.
///
///        Concurrency: every index and counter is `__atomic_*` on every
///        side (release on publish / acquire on read, S11). The teardown
///        latch (`log_srv_note_dead_owner`) runs inside
///        TaskControlBlock::cleanup(): atomic ring reservation + payload
///        store + counter, no lock, no IPC, no dmesg (S12). The drain runs
///        later, in task context, on the next push/read. The push path
///        (`push_record`) runs only in `dmesg_task_main` and is one-way
///        NONBLOCK: it can never block a producer (S7) and emits counters
///        only (S8).

#include <kernel/log/log_srv.hpp>

#if CONFIG_LOG_SRV

#include <kernel/ipc/ipc.hpp>
#include <kernel/log/dmesg.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <string.hpp>

namespace kernel::log_srv {
namespace {

/// @brief PID of the log-srv daemon task (0 = unset).
uint64_t g_log_srv_pid = 0;
/// @brief TCB generation captured with the PID (recycled-id guard, S6).
uint32_t g_log_srv_gen = 0;
/// @brief Proxy epoch (bumped on restart; server purges on increase).
uint32_t g_log_srv_epoch = 1;

/// @brief Dead-owner record for the piggyback tombstone drain.
struct Tombstone {
    uint32_t owner_id;
    uint32_t owner_gen;
};

/// @brief Pending dead owners, one slot per task (a kill burst can never
///        overflow the ring - the drain, not the ring, is the bound).
Tombstone g_tombstones[CONFIG_LOG_SRV_MAX_OWNERS] = {};
/// @brief Drain cursor (index of the oldest undelivered record).
uint64_t g_tombstone_head = 0;
/// @brief Reservation counter (index one past the newest record).
uint64_t g_tombstone_tail = 0;
/// @brief Single-drainer claim (a second concurrent drain returns: the
///        active drainer or the next call delivers the records).
bool g_drain_busy = false;
/// @brief Lifetime tombstone drops past the ring (evidence counter).
uint64_t g_tombstone_drops = 0;
/// @brief Lifetime OWNER_DEAD messages drained (evidence counter).
uint64_t g_owner_dead_sent = 0;
/// @brief Lifetime OWNER_DEAD sends refused (notices retained).
uint64_t g_owner_dead_refused = 0;
/// @brief Monotonic record sequence (one seq per record, all its chunks).
uint64_t g_push_seq = 0;

/// @brief Evidence counters.
LogStats g_stats = {};
/// @brief Shared one-in-64 rate limiter for the WARN rows.
uint64_t g_warn_count = 0;

#if CONFIG_LOG_SRV_FAULT_INJECT
/// @brief TEST-ONLY forced epoch-conjunct failure in the reply check.
bool g_force_epoch_mismatch = false;
#endif

/// @brief One-in-64 rate limiter for WARN rows (shared counter).
bool rate_limit_hit(uint64_t &counter) noexcept {
    return (__atomic_fetch_add(&counter, 1ULL, __ATOMIC_RELAXED) % 64) == 0;
}

/// @brief Rate-limited WARN row (never called from the sink forward, S8).
void warn(uint32_t offset, const char *text) {
    if (rate_limit_hit(g_warn_count)) {
        log::dmesg_push_sev(log::ErrorSubsystem::DAEMON,
                            log::kDmesgBase_DAEMON + offset,
                            log::LogSeverity::WARN, text, 0);
    }
}

/// @brief Validated-reply core (S5): op echo + epoch + owner (id+gen).
///        The epoch is compared against the *request's* epoch, so a reply
///        carrying a newer epoch (in-flight PD restart) is rejected too,
///        never consumed as a verdict (D6-4).
bool check_reply(const LogRpc &req, const LogRpc &reply) {
#if CONFIG_LOG_SRV_FAULT_INJECT
    if (__atomic_load_n(&g_force_epoch_mismatch, __ATOMIC_ACQUIRE)) {
        return false;
    }
#endif
    return reply.epoch == req.epoch && reply.owner_id == req.owner_id &&
           reply.owner_gen == req.owner_gen && reply.op == req.op;
}

/// @brief Single validated RPC round (bounded, S5). A false return is
///        mapped by the caller to fallback -> KERNEL.
bool rpc(const LogRpc &req, LogRpc &reply) {
    const uint64_t pid = get_log_srv_pid();
    if (pid == 0 || !log_srv_alive()) {
        return false;
    }
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return false;
    }
    // The server must never call its own proxy: it would spend the full
    // CONFIG_LOG_SRV_RPC_TIMEOUT_TICKS waiting on itself.
    if (cur->id == pid) {
        return false;
    }
    Message msg{};
    msg.type = static_cast<uint64_t>(req.op);
    __builtin_memcpy(msg.data, &req, sizeof(req));
    msg.data_size = sizeof(req);
    Message raw{};
    const auto err = IPC::send_sync_bounded_err(
        pid, msg, raw, CONFIG_LOG_SRV_RPC_TIMEOUT_TICKS);
    if (err != errors::IPC_ERR_OK) {
        if (err == errors::IPC_ERR_TIMEOUT) {
            __atomic_fetch_add(&g_stats.rpc_timeout, 1ULL, __ATOMIC_RELAXED);
            warn(37, "Log-srv: read RPC bound expired");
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
///        the accepted prefix: the remainder stays latched (S12).
/// @param allow_warn False on the sink forward path: a dmesg push there
///        would re-enter the dmesg task's own pop loop (S8).
void drain_tombstones(bool allow_warn) {
    const uint64_t pid = get_log_srv_pid();
    if (pid == 0 || !log_srv_alive()) {
        // Without a live server the records cannot be delivered; keep
        // them for the next live drain rather than dropping silently.
        return;
    }
    // One drainer at a time: two concurrent drains would advance the head
    // twice for the same records and skip notices.
    if (__atomic_exchange_n(&g_drain_busy, true, __ATOMIC_ACQ_REL)) {
        return;
    }
    const uint64_t head =
        __atomic_load_n(&g_tombstone_head, __ATOMIC_ACQUIRE);
    const uint64_t tail =
        __atomic_load_n(&g_tombstone_tail, __ATOMIC_ACQUIRE);
    uint64_t pending = tail - head;
    if (pending > CONFIG_LOG_SRV_MAX_OWNERS) {
        pending = CONFIG_LOG_SRV_MAX_OWNERS;
    }
    uint64_t accepted = 0;
    for (; accepted < pending; ++accepted) {
        const uint64_t slot = (head + accepted) % CONFIG_LOG_SRV_MAX_OWNERS;
        LogRpc req{};
        req.op = static_cast<uint8_t>(LogSrvOp::OWNER_DEAD);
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
        if (allow_warn) {
            warn(36, "Log-srv: owner-death notice refused (retained)");
        }
    }
    __atomic_store_n(&g_drain_busy, false, __ATOMIC_RELEASE);
}

/// @brief Fill the invariant owner fields from the calling task.
/// @return false when the caller's id does not fit the u32 wire field.
bool fill_owner(LogRpc &req) {
    auto *cur = Scheduler::current_task();
    if (cur == nullptr || cur->id > 0xFFFFFFFFULL) {
        return false;
    }
    req.epoch = log_srv_epoch();
    req.owner_id = static_cast<uint32_t>(cur->id);
    req.owner_gen = cur->generation;
    return true;
}

/// @brief Probe helper: fill, send one bounded validated RPC, hand back
///        the validated reply.
bool log_srv_bind_op(LogSrvOp op, uint32_t arg0, LogRpc &reply) {
    LogRpc req{};
    req.op = static_cast<uint8_t>(op);
    req.arg0 = arg0;
    if (!fill_owner(req)) {
        return false;
    }
    return rpc(req, reply);
}

} // namespace

void set_log_srv_pid(uint64_t pid) {
    uint32_t gen = 0;
    if (pid != 0) {
        auto *task = Scheduler::find_task(pid);
        if (task != nullptr) {
            gen = task->generation;
        }
    }
    __atomic_store_n(&g_log_srv_gen, gen, __ATOMIC_RELEASE);
    __atomic_store_n(&g_log_srv_pid, pid, __ATOMIC_RELEASE);
}

uint64_t get_log_srv_pid() {
    return __atomic_load_n(&g_log_srv_pid, __ATOMIC_ACQUIRE);
}

uint32_t get_log_srv_generation() {
    return __atomic_load_n(&g_log_srv_gen, __ATOMIC_ACQUIRE);
}

bool log_srv_alive() {
    const uint64_t pid = get_log_srv_pid();
    if (pid == 0) {
        return false;
    }
    auto *srv = Scheduler::find_task(pid);
    if (srv == nullptr) {
        return false;
    }
    if (srv->state == TaskState::TERMINATED || srv->state == TaskState::REAPED) {
        return false;
    }
    return srv->generation == get_log_srv_generation();
}

uint32_t log_srv_epoch() {
    return __atomic_load_n(&g_log_srv_epoch, __ATOMIC_ACQUIRE);
}

void log_srv_bump_epoch() {
    __atomic_fetch_add(&g_log_srv_epoch, 1U, __ATOMIC_ACQ_REL);
    __atomic_store_n(&g_tombstone_tail, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_tombstone_head, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_drain_busy, false, __ATOMIC_RELEASE);
}

void log_srv_on_restart(uint64_t pid) {
    set_log_srv_pid(pid);
    log_srv_bump_epoch();
}

void log_srv_note_dead_owner(uint32_t owner_id, uint32_t owner_gen) {
    // Reservation first: a load-then-store would race two concurrent
    // cleanups into one slot (lost tombstone -> stale window row). The
    // drainer advances the head, so a reserved-but-unfilled payload is
    // best-effort: the PD validates (id, gen) and discards a torn record.
    const uint64_t slot =
        __atomic_fetch_add(&g_tombstone_tail, 1ULL, __ATOMIC_ACQ_REL);
    const uint64_t head =
        __atomic_load_n(&g_tombstone_head, __ATOMIC_ACQUIRE);
    if (slot - head >= CONFIG_LOG_SRV_MAX_OWNERS) {
        __atomic_fetch_add(&g_tombstone_drops, 1ULL, __ATOMIC_RELAXED);
        return;
    }
    const uint64_t index = slot % CONFIG_LOG_SRV_MAX_OWNERS;
    __atomic_store_n(&g_tombstones[index].owner_id, owner_id,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&g_tombstones[index].owner_gen, owner_gen,
                     __ATOMIC_RELAXED);
}

bool is_self() {
    auto *cur = Scheduler::current_task();
    if (cur == nullptr || get_log_srv_pid() == 0) {
        return false;
    }
    return cur->id == get_log_srv_pid();
}

LogVerdict admit_read(uint64_t requested, uint64_t &admitted_out) {
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return LogVerdict::KERNEL;
    }
    const uint64_t pid = get_log_srv_pid();
    if (pid == 0 || !log_srv_alive()) {
        __atomic_fetch_add(&g_stats.fallback, 1ULL, __ATOMIC_RELAXED);
        warn(35, "Log-srv: read verdict fallback (kernel ring leg)");
        return LogVerdict::KERNEL;
    }
    if (is_self()) {
        // Self leg: the PD's own read is served by the kernel ring
        // directly - never an RPC to itself.
        __atomic_fetch_add(&g_stats.self_leg, 1ULL, __ATOMIC_RELAXED);
        return LogVerdict::KERNEL;
    }
    // S11: the wire carries 32-bit ids and the u32 arg0. A wide value
    // fails closed to the kernel leg instead of truncating into the wire.
    if (requested > 0xFFFFFFFFULL || cur->id > 0xFFFFFFFFULL) {
        __atomic_fetch_add(&g_stats.fallback, 1ULL, __ATOMIC_RELAXED);
        return LogVerdict::KERNEL;
    }
    drain_tombstones(true);
    LogRpc req{};
    req.op = static_cast<uint8_t>(LogSrvOp::KLOG_VERDICT);
    if (!fill_owner(req)) {
        __atomic_fetch_add(&g_stats.fallback, 1ULL, __ATOMIC_RELAXED);
        return LogVerdict::KERNEL;
    }
    req.arg0 = static_cast<uint32_t>(requested);
    __atomic_fetch_add(&g_stats.read_rpc, 1ULL, __ATOMIC_RELAXED);
    LogRpc reply{};
    if (!rpc(req, reply)) {
        // No server, bound expiry or identity mismatch: never a verdict,
        // fail-open to the kernel leg even at ENFORCE=1 (D6-4).
        __atomic_fetch_add(&g_stats.fallback, 1ULL, __ATOMIC_RELAXED);
        warn(35, "Log-srv: read verdict fallback (kernel ring leg)");
        return LogVerdict::KERNEL;
    }
    if (reply.status != 0 || reply.arg0 == 0) {
        // A deny must never look like an empty ring (S1-3).
        __atomic_fetch_add(&g_stats.read_deny, 1ULL, __ATOMIC_RELAXED);
        warn(38, "Log-srv: read denied");
#if CONFIG_LOG_SRV_ENFORCE
        return LogVerdict::DENY;
#else
        return LogVerdict::KERNEL;
#endif
    }
    const uint64_t admitted =
        reply.arg0 > requested ? requested : reply.arg0;
    if (admitted == requested) {
        __atomic_fetch_add(&g_stats.read_admitted, 1ULL, __ATOMIC_RELAXED);
    } else {
        __atomic_fetch_add(&g_stats.read_narrowed, 1ULL, __ATOMIC_RELAXED);
    }
    admitted_out = admitted;
    return LogVerdict::ADMIT;
}

bool push_record(const log::LogEntry &entry) {
    const uint64_t pid = get_log_srv_pid();
    if (pid == 0 || !log_srv_alive()) {
        // No IPC issued at all when the PD is down (S7).
        __atomic_fetch_add(&g_stats.mirror_gap, 1ULL, __ATOMIC_RELAXED);
        return false;
    }
    auto *cur = Scheduler::current_task();
    if (cur != nullptr && cur->id > 0xFFFFFFFFULL) {
        // S11: a wide id fails closed instead of truncating into the wire.
        __atomic_fetch_add(&g_stats.mirror_gap, 1ULL, __ATOMIC_RELAXED);
        return false;
    }
    drain_tombstones(false);
    // Bounded length of the 96 B message field (always NUL-terminated by
    // the ring's owned copy, but never trusted past the cap).
    uint32_t msg_len = 0;
    while (msg_len < log::LogEntry::kMessageCap &&
           entry.message[msg_len] != '\0') {
        ++msg_len;
    }
    uint32_t chunks = (msg_len + kLogTextChunkBytes - 1) / kLogTextChunkBytes;
    if (chunks == 0) {
        chunks = 1;
    }
    const bool truncated = chunks > kLogRecordChunks;
    if (chunks > kLogRecordChunks) {
        chunks = kLogRecordChunks;
    }
    const uint32_t seq = static_cast<uint32_t>(
        __atomic_fetch_add(&g_push_seq, 1ULL, __ATOMIC_RELAXED));
    const uint32_t tick = entry.timestamp > 0xFFFFFFFFULL
                              ? 0xFFFFFFFFU
                              : static_cast<uint32_t>(entry.timestamp);
    for (uint32_t chunk = 0; chunk < chunks; ++chunk) {
        LogRpc req{};
        req.epoch = log_srv_epoch();
        if (cur != nullptr) {
            req.owner_id = static_cast<uint32_t>(cur->id);
            req.owner_gen = cur->generation;
        }
        req.seq = seq;
        req.tick = tick;
        req.arg0 = chunk * kLogTextChunkBytes;
        req.err_code = static_cast<uint32_t>(entry.error_code);
        req.op = static_cast<uint8_t>(LogSrvOp::SINK_PUSH);
        req.subsys = static_cast<uint8_t>(entry.subsystem);
        req.severity = static_cast<uint8_t>(entry.severity);
        req.chunk_index = static_cast<uint8_t>(chunk);
        uint32_t text_len = 0;
        if (msg_len > chunk * kLogTextChunkBytes) {
            text_len = msg_len - chunk * kLogTextChunkBytes;
            if (text_len > kLogTextChunkBytes) {
                text_len = kLogTextChunkBytes;
            }
        }
        req.text_len = static_cast<uint8_t>(text_len);
        for (uint32_t i = 0; i < text_len; ++i) {
            req.text[i] = entry.message[chunk * kLogTextChunkBytes + i];
        }
        uint8_t flags = 0;
        if (chunk + 1 == chunks) {
            flags |= static_cast<uint8_t>(LogFlags::LAST_CHUNK);
            if (truncated) {
                flags |= static_cast<uint8_t>(LogFlags::TRUNCATED);
            }
        }
        req.flags = flags;
        Message msg{};
        msg.type = static_cast<uint64_t>(req.op);
        __builtin_memcpy(msg.data, &req, sizeof(req));
        msg.data_size = sizeof(req);
        __atomic_fetch_add(&g_stats.push_chunks, 1ULL, __ATOMIC_RELAXED);
        if (!IPC::send(pid, msg, IpcFlags::NONBLOCK)) {
            __atomic_fetch_add(&g_stats.push_refused, 1ULL, __ATOMIC_RELAXED);
            __atomic_fetch_add(&g_stats.mirror_gap, 1ULL, __ATOMIC_RELAXED);
            return false;
        }
        __atomic_fetch_add(&g_stats.push_sent, 1ULL, __ATOMIC_RELAXED);
    }
    return true;
}

bool log_srv_rpc(const LogRpc &req, LogRpc &reply) {
    return rpc(req, reply);
}

int64_t log_srv_probe_bind() {
    LogRpc reply{};
    if (!log_srv_bind_op(LogSrvOp::BIND, kLogSrvWireVersion, reply)) {
        return -38; // -ENOSYS: server unavailable pre-flip
    }
    return reply.status;
}

int64_t probe_loopback(uint32_t payload, uint32_t &echo_out) {
    LogRpc reply{};
    if (!log_srv_bind_op(LogSrvOp::LOOPBACK, payload, reply)) {
        return -38; // -ENOSYS: server unavailable pre-flip
    }
    echo_out = reply.arg0;
    return reply.status;
}

int64_t log_srv_fault_drop() {
    LogRpc reply{};
    if (!log_srv_bind_op(LogSrvOp::INJECT_DROP, 0, reply)) {
        return -38; // -ENOSYS: server unavailable pre-flip
    }
    return reply.status;
}

int64_t probe_meter(uint32_t &records_out, uint32_t &dropped_out) {
    LogRpc reply{};
    if (!log_srv_bind_op(LogSrvOp::METER, 0, reply)) {
        return -38; // -ENOSYS: server unavailable pre-flip
    }
    records_out = reply.arg0;
    dropped_out = reply.seq;
    return reply.status;
}

void snapshot_reset() {
    __atomic_store_n(&g_log_srv_pid, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_log_srv_gen, 0U, __ATOMIC_RELEASE);
    __atomic_store_n(&g_log_srv_epoch, 1U, __ATOMIC_RELEASE);
    __atomic_store_n(&g_tombstone_tail, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_tombstone_head, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_drain_busy, false, __ATOMIC_RELEASE);
    __atomic_store_n(&g_tombstone_drops, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_owner_dead_sent, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_owner_dead_refused, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_push_seq, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_warn_count, 0ULL, __ATOMIC_RELEASE);
#if CONFIG_LOG_SRV_FAULT_INJECT
    __atomic_store_n(&g_force_epoch_mismatch, false, __ATOMIC_RELEASE);
#endif
    stats_reset();
}

LogStats stats() {
    LogStats out{};
    out.push_sent = __atomic_load_n(&g_stats.push_sent, __ATOMIC_RELAXED);
    out.push_refused =
        __atomic_load_n(&g_stats.push_refused, __ATOMIC_RELAXED);
    out.push_chunks =
        __atomic_load_n(&g_stats.push_chunks, __ATOMIC_RELAXED);
    out.mirror_gap = __atomic_load_n(&g_stats.mirror_gap, __ATOMIC_RELAXED);
    out.read_rpc = __atomic_load_n(&g_stats.read_rpc, __ATOMIC_RELAXED);
    out.read_admitted =
        __atomic_load_n(&g_stats.read_admitted, __ATOMIC_RELAXED);
    out.read_narrowed =
        __atomic_load_n(&g_stats.read_narrowed, __ATOMIC_RELAXED);
    out.read_deny = __atomic_load_n(&g_stats.read_deny, __ATOMIC_RELAXED);
    out.fallback = __atomic_load_n(&g_stats.fallback, __ATOMIC_RELAXED);
    out.rpc_timeout =
        __atomic_load_n(&g_stats.rpc_timeout, __ATOMIC_RELAXED);
    out.self_leg = __atomic_load_n(&g_stats.self_leg, __ATOMIC_RELAXED);
    out.owner_dead_sent =
        __atomic_load_n(&g_owner_dead_sent, __ATOMIC_RELAXED);
    out.owner_dead_refused =
        __atomic_load_n(&g_owner_dead_refused, __ATOMIC_RELAXED);
    out.tombstone_drops =
        __atomic_load_n(&g_tombstone_drops, __ATOMIC_RELAXED);
    return out;
}

void stats_reset() {
    __atomic_store_n(&g_stats.push_sent, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_stats.push_refused, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_stats.push_chunks, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_stats.mirror_gap, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_stats.read_rpc, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_stats.read_admitted, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_stats.read_narrowed, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_stats.read_deny, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_stats.fallback, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_stats.rpc_timeout, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_stats.self_leg, 0ULL, __ATOMIC_RELAXED);
    // Drain evidence lives outside g_stats (lock-free teardown counters);
    // stats() reports them, so stats_reset() must zero them too - a stale
    // count would break phase attribution for the S5/S12 oracle.
    __atomic_store_n(&g_owner_dead_sent, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_owner_dead_refused, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_tombstone_drops, 0ULL, __ATOMIC_RELAXED);
}

#if CONFIG_LOG_SRV_FAULT_INJECT
void force_epoch_mismatch(bool on) {
    __atomic_store_n(&g_force_epoch_mismatch, on, __ATOMIC_RELEASE);
}

bool epoch_mismatch_forced() {
    return __atomic_load_n(&g_force_epoch_mismatch, __ATOMIC_ACQUIRE);
}
#endif

} // namespace kernel::log_srv

#endif // CONFIG_LOG_SRV
