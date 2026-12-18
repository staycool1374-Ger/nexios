#include <kernel/cap/cap_broker.hpp>

#if CONFIG_CAP_BROKER

/*
 * NexIOS RTOS — Capability-broker policy proxy (issue #240).
 * Whole TU is `#if CONFIG_CAP_BROKER`-guarded: the OFF build (`0`,
 * shipped default) yields an empty TU (no symbols), so the link is
 * byte-identical to the pre-#240 tree. Broker-allows/kernel-enforces:
 * the broker owns per-task policy words, the kernel enforces the cached
 * word on the delegation path. Step-a: BIND+LOOPBACK live, policy ops
 * typed -ENOSYS pre-flip (no default-deny flip until the §7 gate).
 */

#include <kernel/ipc/ipc.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/sync/spinlock.hpp>
#include <kernel/sync/spinlock_guard.hpp>
#if CONFIG_SUPERVISOR
#include <kernel/daemon/supervisor.hpp>
#endif
#include <kernel/log/dmesg_catalog.hpp>
#include <logger.hpp>

namespace kernel {
namespace cap_broker {
namespace {

uint64_t g_cap_broker_pid = 0;
uint32_t g_cap_broker_epoch = 1;

struct Tombstone {
    uint32_t owner_id;
    uint32_t owner_gen;
};

Tombstone g_tombstones[16] = {};
uint64_t g_tombstone_count = 0;

/// @brief Bounded wait for one server RPC (coarse ticks).
/// Fail-closed `-EAGAIN` past this; never parks a kernel task forever.
constexpr uint64_t kRpcGuardTicks = 5000;

// ---- Policy cache (issue #191, INV-S6) ----
// Read-only for every caller (consult is lock-free via the valid flag);
// filled only by the supervisor through policy_refresh under fill_lock.
// A torn read is impossible: fill publishes data before valid=1
// (release), consult reads valid first (acquire); invalidation clears
// valid. Either the consult sees fully-written data or it denies.
struct PolicyWord {
    uint64_t target_id = 0;
    uint32_t target_gen = 0;
    uint32_t mask = 0;
    uint32_t broker_epoch = 0;
    uint32_t sup_epoch = 0;
    uint8_t valid = 0;
};

constexpr uint64_t kPolicyCacheSlots = 16;
PolicyWord g_policy_cache[kPolicyCacheSlots] = {};
sync::SpinLock g_policy_fill_lock{sync::LockRank::Leaf};
uint64_t g_policy_miss_count = 0;

// ---- Consult telemetry (issue #515, diagnostics only) ----
uint64_t g_consult_count = 0;
uint64_t g_hit_count = 0;
uint64_t g_miss_count = 0;
uint64_t g_refresh_ok_count = 0;
uint64_t g_refresh_fail_count = 0;
uint64_t g_deny_count = 0;
// #656 DENY-1: unreachable-broker consults that denied (delegation bits
// only; the FALLBACK-3 VFS advisory allow is not counted).
uint64_t g_unreachable_deny_count = 0;
// #656 SELF-1: self-call consults where self-RPC is skipped (deny-closed).
uint64_t g_self_skip_count = 0;

/// @brief One-in-64 rate limiter for consult WARN rows (shared counter).
bool rate_limit_hit(uint64_t &counter) noexcept {
    return (__atomic_fetch_add(&counter, 1ULL, __ATOMIC_RELAXED) % 64) == 0;
}
uint64_t g_consult_warn_count = 0;

} // namespace

void set_cap_broker_pid(uint64_t pid) {
    g_cap_broker_pid = pid;
}

uint64_t get_cap_broker_pid() {
    return __atomic_load_n(&g_cap_broker_pid, __ATOMIC_RELAXED);
}

bool cap_broker_alive() {
    const uint64_t pid = get_cap_broker_pid();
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

uint32_t cap_broker_epoch() {
    return __atomic_load_n(&g_cap_broker_epoch, __ATOMIC_RELAXED);
}

void cap_broker_bump_epoch() {
    __atomic_fetch_add(&g_cap_broker_epoch, 1U, __ATOMIC_RELAXED);
    __atomic_store_n(&g_tombstone_count, 0, __ATOMIC_RELAXED);
    policy_invalidate_all();
}

void cap_broker_on_restart(uint64_t pid) {
    set_cap_broker_pid(pid);
    cap_broker_bump_epoch();
}

void note_dead_owner(uint32_t owner_id, uint32_t owner_gen) {
    // Lock-free ring write (teardown context: no locks, no IPC).
    uint64_t count =
        __atomic_load_n(&g_tombstone_count, __ATOMIC_RELAXED);
    if (count >= 16) {
        return; // bounded residual drop (documented, ≤ table size)
    }
    __atomic_store_n(&g_tombstones[count].owner_id, owner_id,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&g_tombstones[count].owner_gen, owner_gen,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&g_tombstone_count, count + 1, __ATOMIC_RELAXED);
    // Issue #191 (INV-S7): purge cached words naming the dead owner so
    // a recycled id with a new generation never inherits the mask.
    // Clearing valid is safe against lock-free consults (they deny).
    // Lock-free by design (teardown-safe: no locks, no IPC); every shared
    // field below uses atomic access so consult/fill/purge never race as
    // plain accesses (F-S2-2). A fill racing this purge re-checks the
    // tombstone ring under the publish lock before valid=1 and fails
    // closed on a hit.
    for (uint64_t i = 0; i < kPolicyCacheSlots; ++i) {
        if (__atomic_load_n(&g_policy_cache[i].valid,
                            __ATOMIC_ACQUIRE) != 0 &&
            __atomic_load_n(&g_policy_cache[i].target_id,
                            __ATOMIC_RELAXED) == owner_id &&
            __atomic_load_n(&g_policy_cache[i].target_gen,
                            __ATOMIC_RELAXED) == owner_gen) {
            __atomic_store_n(&g_policy_cache[i].valid, 0,
                             __ATOMIC_RELEASE);
        }
    }
}

bool policy_allows(uint64_t target_id, uint32_t target_gen, uint32_t bit) {
    // Read-only fast path (INV-S6): never IPC, never blocks. Valid only
    // while the entry epoch matches both epochs and the generation
    // matches; otherwise deny (fail closed) and latch a miss for the
    // supervisor refresh.
    // Every shared field is read atomically: the valid flag (acquire)
    // pairs with the publisher's release so the relaxed data reads below
    // never observe a torn word (F-S2-2).
    for (uint64_t i = 0; i < kPolicyCacheSlots; ++i) {
        if (__atomic_load_n(&g_policy_cache[i].valid,
                            __ATOMIC_ACQUIRE) == 0) {
            continue;
        }
        if (__atomic_load_n(&g_policy_cache[i].target_id,
                            __ATOMIC_RELAXED) != target_id ||
            __atomic_load_n(&g_policy_cache[i].target_gen,
                            __ATOMIC_RELAXED) != target_gen) {
            continue;
        }
        if (__atomic_load_n(&g_policy_cache[i].broker_epoch,
                            __ATOMIC_RELAXED) != cap_broker_epoch()) {
            continue;
        }
#if CONFIG_SUPERVISOR
        if (__atomic_load_n(&g_policy_cache[i].sup_epoch,
                            __ATOMIC_RELAXED) != supervisor::epoch()) {
            continue;
        }
#endif
        return (__atomic_load_n(&g_policy_cache[i].mask,
                                __ATOMIC_RELAXED) &
                bit) != 0;
    }
    __atomic_fetch_add(&g_policy_miss_count, 1ULL, __ATOMIC_RELAXED);
    return false;
}

void policy_invalidate_all() {
    for (uint64_t i = 0; i < kPolicyCacheSlots; ++i) {
        __atomic_store_n(&g_policy_cache[i].valid, 0, __ATOMIC_RELEASE);
    }
}

void policy_forget(uint64_t target_id, uint32_t target_gen) noexcept {
    for (uint64_t i = 0; i < kPolicyCacheSlots; ++i) {
        if (__atomic_load_n(&g_policy_cache[i].valid,
                            __ATOMIC_ACQUIRE) == 0) {
            continue;
        }
        if (__atomic_load_n(&g_policy_cache[i].target_id,
                            __ATOMIC_RELAXED) == target_id &&
            __atomic_load_n(&g_policy_cache[i].target_gen,
                            __ATOMIC_RELAXED) == target_gen) {
            __atomic_store_n(&g_policy_cache[i].valid, 0,
                             __ATOMIC_RELEASE);
        }
    }
}

bool policy_gate(uint64_t target_id, uint32_t target_gen,
                 uint32_t bit) noexcept {
    __atomic_fetch_add(&g_consult_count, 1ULL, __ATOMIC_RELAXED);
    if (bit == 0 || (bit & ~kCapBrokerMaskKnown) != 0) {
        __atomic_fetch_add(&g_deny_count, 1ULL, __ATOMIC_RELAXED);
        return false;
    }
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        __atomic_fetch_add(&g_deny_count, 1ULL, __ATOMIC_RELAXED);
        return false;
    }
    if (policy_allows(target_id, target_gen, bit)) {
        __atomic_fetch_add(&g_hit_count, 1ULL, __ATOMIC_RELAXED);
        return true;
    }
    const uint64_t broker_pid = get_cap_broker_pid();
    const bool self_call = broker_pid != 0 && cur->id == broker_pid;
    const bool broker_unreachable = !cap_broker_alive();
    // DENY-1 / no-self-RPC (#656): an unreachable broker or a self-call
    // obtains no answer - never allow, and never attempt an RPC (a
    // self-RPC would enqueue on the broker's own queue and stall).
    if (!broker_unreachable && !self_call &&
        policy_refresh(target_id, target_gen)) {
        if (policy_allows(target_id, target_gen, bit)) {
            __atomic_fetch_add(&g_hit_count, 1ULL, __ATOMIC_RELAXED);
            return true;
        }
    }
    __atomic_fetch_add(&g_miss_count, 1ULL, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_deny_count, 1ULL, __ATOMIC_RELAXED);
    if (self_call) {
        __atomic_fetch_add(&g_self_skip_count, 1ULL, __ATOMIC_RELAXED);
    }
    if (rate_limit_hit(g_consult_warn_count)) {
        log::dmesg_push_sev(log::ErrorSubsystem::DAEMON,
                            log::kDmesgBase_DAEMON + 24,
                            log::LogSeverity::WARN,
                            "cap-broker consult deny/timeout", target_id);
    }
    if (bit == kCapBrokerAllowVfs) {
        return true; // FALLBACK-3 advisory tail: not counted as a deny.
    }
    if (broker_unreachable) {
        // Counts actual delegation denials only - never the VFS
        // advisory allow above.
        __atomic_fetch_add(&g_unreachable_deny_count, 1ULL,
                           __ATOMIC_RELAXED);
    }
    return false;
}

PolicyStats policy_stats() noexcept {
    PolicyStats out{};
    out.consult =
        __atomic_load_n(&g_consult_count, __ATOMIC_RELAXED);
    out.hit = __atomic_load_n(&g_hit_count, __ATOMIC_RELAXED);
    out.miss = __atomic_load_n(&g_miss_count, __ATOMIC_RELAXED);
    out.refresh_ok =
        __atomic_load_n(&g_refresh_ok_count, __ATOMIC_RELAXED);
    out.refresh_fail =
        __atomic_load_n(&g_refresh_fail_count, __ATOMIC_RELAXED);
    out.deny = __atomic_load_n(&g_deny_count, __ATOMIC_RELAXED);
    out.unreachable_deny =
        __atomic_load_n(&g_unreachable_deny_count, __ATOMIC_RELAXED);
    out.self_rpc_skip =
        __atomic_load_n(&g_self_skip_count, __ATOMIC_RELAXED);
    return out;
}

void policy_stats_reset() noexcept {
    __atomic_store_n(&g_consult_count, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_hit_count, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_miss_count, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_refresh_ok_count, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_refresh_fail_count, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_deny_count, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_unreachable_deny_count, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_self_skip_count, 0ULL, __ATOMIC_RELAXED);
}

bool policy_refresh(uint64_t target_id, uint32_t target_gen) {
    // Supervisor context only (documented): resolve + RPC first WITHOUT
    // the fill lock (INV-S8: never hold a spinlock across IPC — the RPC
    // below is bounded by kRpcGuardTicks and may reschedule, F-S1-2).
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        __atomic_fetch_add(&g_refresh_fail_count, 1ULL, __ATOMIC_RELAXED);
        return false;
    }
    CapBrokerRpc req{};
    req.op = static_cast<uint8_t>(CapBrokerOp::GET_POLICY);
    req.target_id = target_id;
    req.target_gen = target_gen;
    req.owner_id = static_cast<uint32_t>(cur->id);
    req.owner_gen = cur->generation;
    req.epoch = cap_broker_epoch();
    CapBrokerRpc reply{};
    if (!cap_broker_rpc(req, reply)) {
        log::dmesg_push_sev(log::ErrorSubsystem::DAEMON,
                            log::kDmesgBase_DAEMON + 22,
                            log::LogSeverity::WARN,
                            "cap-broker policy refresh", target_id);
        __atomic_fetch_add(&g_refresh_fail_count, 1ULL, __ATOMIC_RELAXED);
        return false;
    }
    if (reply.status != 0) {
        // FALLBACK-4 (issue #515): an absent or erroneous answer is not an
        // answer — never publish a word for it (a mask = 0 word would be a
        // final deny). Fail closed with nothing published.
        __atomic_fetch_add(&g_refresh_fail_count, 1ULL, __ATOMIC_RELAXED);
        return false;
    }
    if (reply.target_id != target_id || reply.target_gen != target_gen) {
        __atomic_fetch_add(&g_refresh_fail_count, 1ULL, __ATOMIC_RELAXED);
        return false;
    }
    // Publish under the fill lock: slot select + data + valid=1
    // (release). No IPC while held. Re-check the tombstone ring first: a
    // death that landed during the RPC above must not be resurrected by
    // this fill — fail closed on a hit (F-S2-2).
    SpinLockGuard<sync::SpinLock> guard(g_policy_fill_lock);
    {
        const uint64_t dead =
            __atomic_load_n(&g_tombstone_count, __ATOMIC_RELAXED);
        for (uint64_t j = 0; j < dead && j < 16; ++j) {
            if (__atomic_load_n(&g_tombstones[j].owner_id,
                                __ATOMIC_RELAXED) == target_id &&
                __atomic_load_n(&g_tombstones[j].owner_gen,
                                __ATOMIC_RELAXED) == target_gen) {
                __atomic_fetch_add(&g_refresh_fail_count, 1ULL,
                                   __ATOMIC_RELAXED);
                return false;
            }
        }
    }
    uint64_t slot = kPolicyCacheSlots;
    for (uint64_t i = 0; i < kPolicyCacheSlots; ++i) {
        if (__atomic_load_n(&g_policy_cache[i].valid,
                            __ATOMIC_ACQUIRE) == 0) {
            slot = i;
            break;
        }
    }
    if (slot == kPolicyCacheSlots) {
        slot = 0;
    }
    __atomic_store_n(&g_policy_cache[slot].target_id, target_id,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&g_policy_cache[slot].target_gen, target_gen,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&g_policy_cache[slot].mask, reply.mask,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&g_policy_cache[slot].broker_epoch,
                     cap_broker_epoch(), __ATOMIC_RELAXED);
#if CONFIG_SUPERVISOR
    __atomic_store_n(&g_policy_cache[slot].sup_epoch,
                     supervisor::epoch(), __ATOMIC_RELAXED);
#else
    __atomic_store_n(&g_policy_cache[slot].sup_epoch, 0,
                     __ATOMIC_RELAXED);
#endif
    __atomic_store_n(&g_policy_cache[slot].valid, 1, __ATOMIC_RELEASE);
    __atomic_fetch_add(&g_refresh_ok_count, 1ULL, __ATOMIC_RELAXED);
    return true;
}

bool enforce_available() {
#if CONFIG_CAP_BROKER_ENFORCE
    return cap_broker_alive();
#else
    return false;
#endif
}

bool cap_broker_rpc(const CapBrokerRpc &req, CapBrokerRpc &reply) {
    const uint64_t pid = get_cap_broker_pid();
    if (pid == 0 || !cap_broker_alive()) {
        return false;
    }
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return false;
    }
    Message msg{};
    msg.type = static_cast<uint64_t>(req.op);
    msg.priority = cur->priority;
    __builtin_memcpy(msg.data, &req, sizeof(req));
    msg.data_size = sizeof(req);
    Message raw{};
    if (!IPC::send_sync_bounded(pid, msg, raw, kRpcGuardTicks)) {
        return false;
    }
    if (raw.data_size != sizeof(reply)) {
        return false;
    }
    __builtin_memcpy(&reply, raw.data, sizeof(reply));
    // Reply identity: server, epoch, owner (id+gen). A mismatch is
    // dropped by the caller (bounded re-wait), never consumed.
    if (raw.sender_id != pid || reply.epoch != cap_broker_epoch() ||
        reply.owner_id != req.owner_id ||
        reply.owner_gen != req.owner_gen) {
        return false;
    }
    return true;
}

namespace {

bool cap_broker_bind_op(CapBrokerOp op, uint64_t arg0, uint64_t *echo_out,
                        int64_t *status_out) {
    CapBrokerRpc req{};
    req.op = static_cast<uint8_t>(op);
    req.arg0 = arg0;
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        return false;
    }
    req.owner_id = static_cast<uint32_t>(cur->id);
    req.owner_gen = cur->generation;
    req.epoch = cap_broker_epoch();
    CapBrokerRpc reply{};
    if (!cap_broker_rpc(req, reply)) {
        return false;
    }
    if (echo_out != nullptr) {
        *echo_out = reply.arg0;
    }
    if (status_out != nullptr) {
        *status_out = static_cast<int64_t>(static_cast<int16_t>(reply.status));
    }
    return true;
}

} // namespace

/// @brief Probe authority (issue #515): self or the supervisor may SET/
/// GET/CLEAR any target; anyone else gets -EPERM. Teardown paths never
/// call this (no locks, no IPC there — this gate RPCs).
static bool policy_admin_allowed(const TaskControlBlock &cur,
                                 uint64_t target_id) noexcept {
    if (cur.id == target_id) {
        return true;
    }
#if CONFIG_SUPERVISOR
    auto *sup = supervisor::task();
    if (sup != nullptr && sup == &cur) {
        return true;
    }
#endif
    return false;
}

int64_t cap_broker_probe_bind() {
    int64_t status = -38;
    if (!cap_broker_bind_op(CapBrokerOp::BIND, 0, nullptr, &status)) {
        return -38; // -ENOSYS: server unavailable pre-flip
    }
    return status;
}

int64_t cap_broker_probe_loopback(uint64_t payload, uint64_t *echo) {
    int64_t status = -38;
    uint64_t got = 0;
    if (!cap_broker_bind_op(CapBrokerOp::LOOPBACK, payload, &got,
                             &status)) {
        return -38; // -ENOSYS: server unavailable pre-flip
    }
    if (status != 0) {
        return status;
    }
    if (echo != nullptr) {
        *echo = got;
    }
    return 0;
}

int64_t cap_broker_probe_set_policy(uint64_t target_id, uint32_t mask) {
    // Authority first (issue #515): self or supervisor only.
    auto *cur = Scheduler::current_task();
    if (cur == nullptr || !policy_admin_allowed(*cur, target_id)) {
        return -1; // -EPERM
    }
    // Resolve the live generation kernel-side: the userspace store binds
    // (id, gen) but cannot observe TCB generations itself.
    auto *target = Scheduler::find_task(target_id);
    if (target == nullptr ||
        target->magic != TaskControlBlock::TCB_MAGIC ||
        target->state == TaskState::TERMINATED ||
        target->state == TaskState::REAPED) {
        return -2; // -ENOENT: no live target
    }
    CapBrokerRpc req{};
    req.op = static_cast<uint8_t>(CapBrokerOp::SET_POLICY);
    req.target_id = target_id;
    req.target_gen = target->generation;
    req.mask = mask;
    req.owner_id = static_cast<uint32_t>(cur->id);
    req.owner_gen = cur->generation;
    req.epoch = cap_broker_epoch();
    CapBrokerRpc reply{};
    if (!cap_broker_rpc(req, reply)) {
        return -38; // -ENOSYS: server unavailable pre-flip
    }
    if (reply.status == 0) {
        // Freshness (I6): the kernel must never enforce a replaced word.
        policy_forget(target_id, target->generation);
    }
    return static_cast<int64_t>(static_cast<int16_t>(reply.status));
}

int64_t cap_broker_probe_get_policy(uint64_t target_id, uint64_t *mask) {
    auto *cur = Scheduler::current_task();
    if (cur == nullptr || !policy_admin_allowed(*cur, target_id)) {
        return -1; // -EPERM
    }
    auto *target = Scheduler::find_task(target_id);
    if (target == nullptr ||
        target->magic != TaskControlBlock::TCB_MAGIC ||
        target->state == TaskState::TERMINATED ||
        target->state == TaskState::REAPED) {
        return -2; // -ENOENT: no live target
    }
    CapBrokerRpc req{};
    req.op = static_cast<uint8_t>(CapBrokerOp::GET_POLICY);
    req.target_id = target_id;
    req.target_gen = target->generation;
    req.owner_id = static_cast<uint32_t>(cur->id);
    req.owner_gen = cur->generation;
    req.epoch = cap_broker_epoch();
    CapBrokerRpc reply{};
    if (!cap_broker_rpc(req, reply)) {
        return -38; // -ENOSYS: server unavailable pre-flip
    }
    if (reply.status != 0) {
        return static_cast<int64_t>(static_cast<int16_t>(reply.status));
    }
    if (mask != nullptr) {
        *mask = reply.mask;
    }
    return 0;
}

int64_t cap_broker_probe_clear_policy(uint64_t target_id) {
    auto *cur = Scheduler::current_task();
    if (cur == nullptr || !policy_admin_allowed(*cur, target_id)) {
        return -1; // -EPERM
    }
    auto *target = Scheduler::find_task(target_id);
    if (target == nullptr ||
        target->magic != TaskControlBlock::TCB_MAGIC ||
        target->state == TaskState::TERMINATED ||
        target->state == TaskState::REAPED) {
        return -2; // -ENOENT: no live target
    }
    CapBrokerRpc req{};
    req.op = static_cast<uint8_t>(CapBrokerOp::CLEAR_POLICY);
    req.target_id = target_id;
    req.target_gen = target->generation;
    req.owner_id = static_cast<uint32_t>(cur->id);
    req.owner_gen = cur->generation;
    req.epoch = cap_broker_epoch();
    CapBrokerRpc reply{};
    if (!cap_broker_rpc(req, reply)) {
        return -38; // -ENOSYS: server unavailable pre-flip
    }
    if (reply.status == 0) {
        policy_forget(target_id, target->generation);
    }
    return static_cast<int64_t>(static_cast<int16_t>(reply.status));
}

} // namespace cap_broker
} // namespace kernel

#endif // CONFIG_CAP_BROKER
