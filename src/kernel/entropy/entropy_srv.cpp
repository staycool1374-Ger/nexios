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

/// @file entropy_srv.cpp
/// @brief Entropy externalization proxy (issue #566, F13 strangler step a).
///        Whole TU is `#if CONFIG_ENTROPY_SRV`: the OFF build has no
///        symbols here at all (empty TU), so the shipped kernel path is
///        untouched by construction. State is file-owned (no
///        global_state.cpp entry), mirroring sync_srv/shm_mgr.
///
///        Concurrency: every index and counter is `__atomic_*` on every
///        side (release/acquire on publish). The teardown latch
///        (`note_dead_owner`) runs inside TaskControlBlock::cleanup():
///        atomic slot reservation + payload store + counter, no lock, no
///        IPC, no dmesg. The drain happens later, in task context, on the
///        next draw.

#include <kernel/entropy/entropy_srv.hpp>

#if CONFIG_ENTROPY_SRV

#include <chacha.hpp>
#include <kernel/ipc/ipc.hpp>
#include <kernel/log/dmesg.hpp>
#include <kernel/random.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <string.hpp>

namespace kernel::entropy::entropy_srv {
namespace {

/// @brief PID of the entropy-srv daemon task (0 = unset).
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

/// @brief Pending dead owners (F10 sizing: one slot per task, so a burst
///        of kills can never overflow the ring - the drain, not the ring,
///        is the bound).
Tombstone g_tombstones[CONFIG_ENTROPY_SRV_MAX_OWNERS] = {};
/// @brief Reserved tombstone slots (fetch_add; drained by exchange).
uint64_t g_tombstone_count = 0;
/// @brief Lifetime tombstone drops past the ring (evidence counter).
uint64_t g_tombstone_drops = 0;
/// @brief Tombstone drops already reported via dmesg (report-once seam).
uint64_t g_tombstone_drops_reported = 0;
/// @brief Lifetime OWNER_DEAD messages drained (evidence counter).
uint64_t g_owner_dead_sent = 0;

/// @brief Evidence counters.
EntropyStats g_stats = {};
/// @brief Shared one-in-64 rate limiter for the WARN rows.
uint64_t g_warn_count = 0;

/// @brief One-in-64 rate limiter for WARN rows (shared counter).
bool rate_limit_hit(uint64_t &counter) noexcept {
    return (__atomic_fetch_add(&counter, 1ULL, __ATOMIC_RELAXED) % 64) == 0;
}

/// @brief Fill the invariant RPC fields from the calling task.
/// @return false when no current task (no owner identity available).
bool fill_owner(EntropyRpc &req) {
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return false;
    }
    req.epoch = epoch();
    req.owner_id = static_cast<uint32_t>(cur->id);
    req.owner_gen = cur->generation;
    return true;
}

/// @brief Validated-reply core: epoch + owner (id+gen) + op echo.
///        A mismatch is dropped by the caller, never consumed as a grant.
bool check_reply(const EntropyRpc &req, const EntropyRpc &reply) {
    return reply.epoch == epoch() && reply.owner_id == req.owner_id &&
           reply.owner_gen == req.owner_gen && reply.op == req.op;
}

/// @brief Single validated RPC round (bounded, INV-MK-3).
bool rpc(const EntropyRpc &req, EntropyRpc &reply) {
    const uint64_t pid = get_pid();
    if (pid == 0 || !alive()) {
        return false;
    }
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return false;
    }
    // The server must never call its own proxy: it would spend the full
    // CONFIG_ENTROPY_SRV_RPC_TIMEOUT_TICKS waiting on itself.
    if (cur->id == pid) {
        return false;
    }
    Message msg{};
    msg.type = static_cast<uint32_t>(req.op);
    __builtin_memcpy(msg.data, &req, sizeof(req));
    msg.data_size = sizeof(req);
    Message raw{};
    const auto err =
        IPC::send_sync_bounded_err(pid, msg, raw,
                                   CONFIG_ENTROPY_SRV_RPC_TIMEOUT_TICKS);
    if (err != errors::IPC_ERR_OK) {
        if (err == errors::IPC_ERR_TIMEOUT) {
            __atomic_fetch_add(&g_stats.rpc_timeout, 1ULL, __ATOMIC_RELAXED);
            if (rate_limit_hit(g_warn_count)) {
                log::dmesg_push_sev(log::ErrorSubsystem::DAEMON,
                                    log::kDmesgBase_DAEMON + 28,
                                    log::LogSeverity::WARN,
                                    "entropy-srv: draw RPC bound expired", 0);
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
void drain_tombstones() {
    const uint64_t pid = get_pid();
    if (pid == 0 || !alive()) {
        // Without a live server the records cannot be delivered; keep
        // them for the next live drain rather than dropping silently.
        return;
    }
    uint64_t pending =
        __atomic_exchange_n(&g_tombstone_count, 0ULL, __ATOMIC_ACQ_REL);
    if (pending > CONFIG_ENTROPY_SRV_MAX_OWNERS) {
        pending = CONFIG_ENTROPY_SRV_MAX_OWNERS;
    }
    for (uint64_t i = 0; i < pending; ++i) {
        EntropyRpc req{};
        req.op = static_cast<uint8_t>(EntropySrvOp::OWNER_DEAD);
        req.owner_id = __atomic_load_n(&g_tombstones[i].owner_id,
                                       __ATOMIC_RELAXED);
        req.owner_gen = __atomic_load_n(&g_tombstones[i].owner_gen,
                                        __ATOMIC_RELAXED);
        Message msg{};
        msg.type = static_cast<uint32_t>(req.op);
        __builtin_memcpy(msg.data, &req, sizeof(req));
        msg.data_size = sizeof(req);
        (void)IPC::send(pid, msg, IpcFlags::NONBLOCK);
        __atomic_fetch_add(&g_owner_dead_sent, 1ULL, __ATOMIC_RELAXED);
    }
}

} // namespace

void set_pid(uint64_t pid) {
    uint32_t gen = 0;
    if (pid != 0) {
        auto *t = Scheduler::find_task(pid);
        if (t != nullptr) {
            gen = t->generation;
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
    auto *t = Scheduler::find_task(pid);
    if (t == nullptr) {
        return false;
    }
    if (t->state == TaskState::TERMINATED || t->state == TaskState::REAPED) {
        return false;
    }
    return t->generation == get_generation();
}

uint32_t epoch() {
    return __atomic_load_n(&g_epoch, __ATOMIC_ACQUIRE);
}

bool is_self() {
    auto *cur = Scheduler::current_task();
    if (cur == nullptr || get_pid() == 0) {
        return false;
    }
    // Generation-tagged (audit S3-1): a recycled id in the death->restart
    // window must not be mistaken for the PD.
    return cur->id == get_pid() && cur->generation == get_generation();
}

void note_dead_owner(uint32_t owner_id, uint32_t owner_gen) {
    // Slot reservation first (audit S3-2): a load-then-store would race
    // two concurrent cleanups into one slot (lost tombstone -> stale
    // budget row). The drainer exchanges the count to 0, so a writer that
    // reserved before the exchange may still be filling its payload when
    // the drainer reads it - the record is best-effort and the PD
    // validates (id, gen), so a torn record is discarded, never acted on.
    const uint64_t slot =
        __atomic_fetch_add(&g_tombstone_count, 1ULL, __ATOMIC_ACQ_REL);
    if (slot >= CONFIG_ENTROPY_SRV_MAX_OWNERS) {
        __atomic_fetch_add(&g_tombstone_drops, 1ULL, __ATOMIC_RELAXED);
        return;
    }
    __atomic_store_n(&g_tombstones[slot].owner_id, owner_id,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&g_tombstones[slot].owner_gen, owner_gen,
                     __ATOMIC_RELAXED);
}

void on_restart(uint64_t pid) {
    set_pid(pid);
    __atomic_fetch_add(&g_epoch, 1U, __ATOMIC_ACQ_REL);
    __atomic_store_n(&g_tombstone_count, 0ULL, __ATOMIC_RELEASE);
}

EntropyVerdict draw(uint64_t length, EntropyKey &out) {
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return EntropyVerdict::KERNEL;
    }
    const uint64_t pid = get_pid();
    if (pid == 0 || !alive()) {
        __atomic_fetch_add(&g_stats.fallback, 1ULL, __ATOMIC_RELAXED);
        if (rate_limit_hit(g_warn_count)) {
            log::dmesg_push_sev(log::ErrorSubsystem::DAEMON,
                                log::kDmesgBase_DAEMON + 29,
                                log::LogSeverity::WARN,
                                "entropy-srv: draw fallback (kernel CSPRNG)",
                                0);
        }
        return EntropyVerdict::KERNEL;
    }
    if (cur->id == pid) {
        // Self leg: the PD's own seed draw is served by the kernel CSPRNG
        // directly - never an RPC to itself.
        __atomic_fetch_add(&g_stats.self_leg, 1ULL, __ATOMIC_RELAXED);
        return EntropyVerdict::KERNEL;
    }
    EntropyRpc req{};
    req.op = static_cast<uint8_t>(EntropySrvOp::DRAW);
    if (!fill_owner(req)) {
        return EntropyVerdict::KERNEL;
    }
    req.arg0 = length > 0xFFFFFFFFULL ? 0xFFFFFFFFU
                                     : static_cast<uint32_t>(length);
    drain_tombstones();
    __atomic_fetch_add(&g_stats.draw_rpc, 1ULL, __ATOMIC_RELAXED);
    EntropyRpc reply{};
    if (!rpc(req, reply)) {
        __atomic_fetch_add(&g_stats.fallback, 1ULL, __ATOMIC_RELAXED);
        if (rate_limit_hit(g_warn_count)) {
            log::dmesg_push_sev(log::ErrorSubsystem::DAEMON,
                                log::kDmesgBase_DAEMON + 29,
                                log::LogSeverity::WARN,
                                "entropy-srv: draw fallback (kernel CSPRNG)",
                                0);
        }
        return EntropyVerdict::KERNEL;
    }
    if (reply.status != 0 || reply.arg0 == 0) {
        __atomic_fetch_add(&g_stats.deny, 1ULL, __ATOMIC_RELAXED);
        if (rate_limit_hit(g_warn_count)) {
            log::dmesg_push_sev(log::ErrorSubsystem::DAEMON,
                                log::kDmesgBase_DAEMON + 30,
                                log::LogSeverity::WARN,
                                "entropy-srv: draw denied (budget)", 0);
        }
#if CONFIG_ENTROPY_SRV_ENFORCE
        return EntropyVerdict::DENY;
#else
        return EntropyVerdict::KERNEL;
#endif
    }
    // Key mix (D3): fresh kernel key K, XOR the PD seed S into it. K is
    // uniformly random and unknown to the PD, so any S (zeroed, stale,
    // hostile) leaves at least a fresh kernel stream.
    random_fill(out.key, sizeof(out.key));
    for (size_t i = 0; i < sizeof(out.key); ++i) {
        out.key[i] ^= reply.seed[i];
    }
    random_fill(out.nonce, sizeof(out.nonce));
    __atomic_fetch_add(&g_stats.keyed, 1ULL, __ATOMIC_RELAXED);
    return EntropyVerdict::KEYED;
}

void expand(const EntropyKey &key, uint8_t *dst, size_t length) {
    if (dst == nullptr || length == 0) {
        return;
    }
    uint8_t block[crypto::CHACHA_BLOCK_SIZE] = {};
    uint32_t counter = 0;
    size_t done = 0;
    while (done < length) {
        crypto::chacha20_block(key.key, counter, key.nonce, block);
        ++counter;
        size_t chunk = length - done;
        if (chunk > sizeof(block)) {
            chunk = sizeof(block);
        }
        memcpy(dst + done, block, chunk);
        done += chunk;
    }
}

void snapshot_reset() {
    __atomic_store_n(&g_pid, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_generation, 0U, __ATOMIC_RELEASE);
    __atomic_store_n(&g_epoch, 1U, __ATOMIC_RELEASE);
    __atomic_store_n(&g_tombstone_count, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_tombstone_drops, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_tombstone_drops_reported, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_owner_dead_sent, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_warn_count, 0ULL, __ATOMIC_RELEASE);
    stats_reset();
}

EntropyStats stats() {
    EntropyStats out{};
    out.draw_rpc = __atomic_load_n(&g_stats.draw_rpc, __ATOMIC_RELAXED);
    out.keyed = __atomic_load_n(&g_stats.keyed, __ATOMIC_RELAXED);
    out.fallback = __atomic_load_n(&g_stats.fallback, __ATOMIC_RELAXED);
    out.deny = __atomic_load_n(&g_stats.deny, __ATOMIC_RELAXED);
    out.rpc_timeout = __atomic_load_n(&g_stats.rpc_timeout, __ATOMIC_RELAXED);
    out.self_leg = __atomic_load_n(&g_stats.self_leg, __ATOMIC_RELAXED);
    out.tombstone_drops =
        __atomic_load_n(&g_tombstone_drops, __ATOMIC_RELAXED);
    out.owner_dead_sent =
        __atomic_load_n(&g_owner_dead_sent, __ATOMIC_RELAXED);
    return out;
}

void stats_reset() {
    __atomic_store_n(&g_stats.draw_rpc, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_stats.keyed, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_stats.fallback, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_stats.deny, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_stats.rpc_timeout, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_stats.self_leg, 0ULL, __ATOMIC_RELAXED);
}

} // namespace kernel::entropy::entropy_srv

#endif // CONFIG_ENTROPY_SRV
