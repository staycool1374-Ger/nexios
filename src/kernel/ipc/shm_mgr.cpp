#include <kernel/ipc/shm_mgr.hpp>

#if CONFIG_SHM_MGR

/*
 * NexIOS RTOS — SHM-manager policy proxy (issue #567, F14 strangler a).
 * Whole TU is `#if CONFIG_SHM_MGR`-guarded: the OFF build (`0`, shipped
 * default) yields an empty TU (no symbols), so the link is byte-identical
 * to the pre-F14 tree. Manager-allows/kernel-enforces: the manager owns
 * SHM bind authority + ring epochs, the kernel enforces the cached grant
 * on the alloc/free/map/unmap path and performs the page-table/PMM work.
 */

#include <kernel/ipc/ipc.hpp>
#include <kernel/ipc/shm_ring.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/sync/spinlock.hpp>
#include <kernel/sync/spinlock_guard.hpp>
#include <kernel/memory/address.hpp>
#include <kernel/log/dmesg_catalog.hpp>

namespace kernel {
namespace shm {
namespace shm_mgr {
namespace {

uint64_t g_shm_mgr_pid = 0;
uint32_t g_shm_mgr_epoch = 1;

// ---- Ring registry (D5 peer rebind) ----
// Written only by register_ring/note_ring_disposed/bump_epoch (all under
// no lock by construction: single-threaded compose/teardown paths plus
// teardown-safe lock-free readers). Readers use acquire loads.
struct RingRec {
    uint64_t phys = 0;
    uint64_t pages = 0;
    uint8_t occupied = 0;
};

constexpr uint64_t kMaxRings = CONFIG_SHM_MGR_MAX_RINGS;
static_assert(kMaxRings >= 1, "SHM ring table must hold at least one ring");
static_assert(kMaxRings <= 64, "SHM ring budget ceiling is 64 (#476 S4)");
RingRec g_rings[kMaxRings] = {};
uint64_t g_ring_count = 0;

// ---- Grant cache (INV-S6) ----
// Read-only for every consult (lock-free via the valid flag); filled only
// by gate() after a validated GRANT RPC under the fill lock. A torn read
// is impossible: fill publishes data before valid=1 (release), consult
// reads valid first (acquire).
struct Grant {
    uint32_t owner_id = 0;
    uint32_t owner_gen = 0;
    uint32_t mgr_epoch = 0;
    uint8_t mask = 0;
    uint8_t valid = 0;
};

constexpr uint64_t kGrantCacheSlots = 16;
Grant g_grants[kGrantCacheSlots] = {};
sync::SpinLock g_grant_fill_lock{sync::LockRank::Leaf};

// ---- Consult telemetry (diagnostics only) ----
uint64_t g_consult_count = 0;
uint64_t g_grant_rpc_count = 0;
uint64_t g_hit_count = 0;
uint64_t g_deny_count = 0;
uint64_t g_fallback_count = 0;
uint64_t g_self_skip_count = 0;
uint64_t g_epoch_bump_count = 0;
uint64_t g_epoch_reject_count = 0;
uint64_t g_ring_register_fail_count = 0;

/// @brief One-in-64 rate limiter for consult WARN rows (shared counter).
bool rate_limit_hit(uint64_t &counter) noexcept {
    return (__atomic_fetch_add(&counter, 1ULL, __ATOMIC_RELAXED) % 64) == 0;
}
uint64_t g_consult_warn_count = 0;

SharedRingHeader *ring_header_at(uint64_t phys) noexcept {
    return reinterpret_cast<SharedRingHeader *>(kernel::HHDM_OFFSET + phys);
}

} // namespace

void set_pid(uint64_t pid) {
    g_shm_mgr_pid = pid;
}

uint64_t get_pid() {
    return __atomic_load_n(&g_shm_mgr_pid, __ATOMIC_RELAXED);
}

bool alive() {
    const uint64_t pid = get_pid();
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

uint32_t epoch() {
    return __atomic_load_n(&g_shm_mgr_epoch, __ATOMIC_RELAXED);
}

void bump_epoch() {
    const uint32_t next =
        __atomic_fetch_add(&g_shm_mgr_epoch, 1U, __ATOMIC_RELAXED) + 1;
    for (uint64_t idx = 0; idx < kMaxRings; ++idx) {
        if (__atomic_load_n(&g_rings[idx].occupied, __ATOMIC_ACQUIRE) == 0) {
            continue;
        }
        const uint64_t phys =
            __atomic_load_n(&g_rings[idx].phys, __ATOMIC_RELAXED);
        shm_ring_set_epoch(ring_header_at(phys), next);
    }
    __atomic_fetch_add(&g_epoch_bump_count, 1ULL, __ATOMIC_RELAXED);
}

void on_restart(uint64_t pid) {
    // I14: the manager restart bumps the proxy epoch and clears the grant
    // cache; ring epochs are NOT bumped (rings are kernel resources and
    // live data must not be invalidated). The manager re-adopts the table
    // via EPOCH on BIND.
    set_pid(pid);
    __atomic_fetch_add(&g_shm_mgr_epoch, 1U, __ATOMIC_RELAXED);
    for (uint64_t idx = 0; idx < kGrantCacheSlots; ++idx) {
        __atomic_store_n(&g_grants[idx].valid, 0, __ATOMIC_RELEASE);
    }
}

void note_dead_owner(uint32_t owner_id, uint32_t owner_gen) {
    // Lock-free (teardown context: no locks, no IPC). Purge cached grants
    // naming the dead owner so a recycled id with a new generation never
    // inherits a mask, then advance the ring epoch (D5).
    for (uint64_t idx = 0; idx < kGrantCacheSlots; ++idx) {
        if (__atomic_load_n(&g_grants[idx].valid, __ATOMIC_ACQUIRE) != 0 &&
            __atomic_load_n(&g_grants[idx].owner_id, __ATOMIC_RELAXED) ==
                owner_id &&
            __atomic_load_n(&g_grants[idx].owner_gen, __ATOMIC_RELAXED) ==
                owner_gen) {
            __atomic_store_n(&g_grants[idx].valid, 0, __ATOMIC_RELEASE);
        }
    }
    bump_epoch();
}

bool register_ring(uint64_t phys, uint64_t pages) {
    if (phys == 0 || pages < 2) {
        return false;
    }
    for (uint64_t idx = 0; idx < kMaxRings; ++idx) {
        if (__atomic_load_n(&g_rings[idx].occupied, __ATOMIC_ACQUIRE) !=
                0 &&
            __atomic_load_n(&g_rings[idx].phys, __ATOMIC_RELAXED) == phys) {
            return true; // idempotent re-register of a live ring
        }
    }
    for (uint64_t idx = 0; idx < kMaxRings; ++idx) {
        if (__atomic_load_n(&g_rings[idx].occupied, __ATOMIC_ACQUIRE) !=
            0) {
            continue;
        }
        __atomic_store_n(&g_rings[idx].phys, phys, __ATOMIC_RELAXED);
        __atomic_store_n(&g_rings[idx].pages, pages, __ATOMIC_RELAXED);
        __atomic_store_n(&g_rings[idx].occupied, 1, __ATOMIC_RELEASE);
        __atomic_fetch_add(&g_ring_count, 1ULL, __ATOMIC_RELAXED);
        shm_ring_set_epoch(ring_header_at(phys), epoch());
        return true;
    }
    __atomic_fetch_add(&g_ring_register_fail_count, 1ULL,
                       __ATOMIC_RELAXED);
    if (rate_limit_hit(g_consult_warn_count)) {
        log::dmesg_push_sev(log::ErrorSubsystem::DAEMON,
                            log::kDmesgBase_DAEMON + 27,
                            log::LogSeverity::ERROR,
                            "shm-manager: ring table full", phys);
    }
    return false;
}

void note_ring_disposed(uint64_t phys) {
    for (uint64_t idx = 0; idx < kMaxRings; ++idx) {
        if (__atomic_load_n(&g_rings[idx].occupied, __ATOMIC_ACQUIRE) ==
                0 ||
            __atomic_load_n(&g_rings[idx].phys, __ATOMIC_RELAXED) != phys) {
            continue;
        }
        __atomic_store_n(&g_rings[idx].occupied, 0, __ATOMIC_RELEASE);
        __atomic_fetch_sub(&g_ring_count, 1ULL, __ATOMIC_RELAXED);
        break;
    }
    // Unregister first, then bump: a peer racing the dispose sees either
    // the old ring (still valid) or the new epoch (rebind), never a
    // half-removed entry with the old epoch.
    bump_epoch();
}

uint64_t ring_count() {
    return __atomic_load_n(&g_ring_count, __ATOMIC_RELAXED);
}

// File-local consult helper (INV-S6): read-only fast path over the
// grant cache. Only called from the ENFORCE leg of gate(); marked
// used to keep the SHM_MGR=1/ENFORCE=0 build warning-free.
[[maybe_unused]] static bool gate_allows(uint64_t target_id,
                                         uint32_t target_gen,
                         uint32_t bit) {
    // Read-only fast path (INV-S6): never IPC, never blocks.
    for (uint64_t idx = 0; idx < kGrantCacheSlots; ++idx) {
        if (__atomic_load_n(&g_grants[idx].valid, __ATOMIC_ACQUIRE) == 0) {
            continue;
        }
        if (__atomic_load_n(&g_grants[idx].owner_id, __ATOMIC_RELAXED) !=
                target_id ||
            __atomic_load_n(&g_grants[idx].owner_gen, __ATOMIC_RELAXED) !=
                target_gen) {
            continue;
        }
        if (__atomic_load_n(&g_grants[idx].mgr_epoch, __ATOMIC_RELAXED) !=
            epoch()) {
            continue;
        }
        return (__atomic_load_n(&g_grants[idx].mask, __ATOMIC_RELAXED) &
                bit) != 0;
    }
    return false;
}

bool rpc(const ShmRpc &req, ShmRpc &reply) {
    const uint64_t pid = get_pid();
    if (pid == 0 || !alive()) {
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
    if (!IPC::send_sync_bounded(
            pid, msg, raw,
            static_cast<uint64_t>(CONFIG_SHM_MGR_RPC_TIMEOUT_TICKS))) {
        return false;
    }
    if (raw.data_size != sizeof(reply)) {
        return false;
    }
    __builtin_memcpy(&reply, raw.data, sizeof(reply));
    // Reply identity: server, epoch, owner (id+gen). A mismatch is
    // dropped by the caller, never consumed.
    if (raw.sender_id != pid || reply.epoch != epoch() ||
        reply.owner_id != req.owner_id ||
        reply.owner_gen != req.owner_gen) {
        return false;
    }
    return true;
}

bool gate(uint32_t bit) {
#if CONFIG_SHM_MGR_ENFORCE
    __atomic_fetch_add(&g_consult_count, 1ULL, __ATOMIC_RELAXED);
    if (bit == 0 || (bit & ~kShmMaskKnown) != 0) {
        __atomic_fetch_add(&g_deny_count, 1ULL, __ATOMIC_RELAXED);
        return false;
    }
    auto *cur = Scheduler::current_task();
    if (cur == nullptr) {
        __atomic_fetch_add(&g_deny_count, 1ULL, __ATOMIC_RELAXED);
        return false;
    }
    const uint64_t mgr_pid = get_pid();
    if (mgr_pid != 0 && cur->id == mgr_pid) {
        // I4 self-skip: the manager never consults on its own path.
        // The pid != 0 conjunct keeps an unbound manager on FALLBACK-2
        // instead of misclassifying it as self.
        __atomic_fetch_add(&g_self_skip_count, 1ULL, __ATOMIC_RELAXED);
        return true;
    }
    if (gate_allows(cur->id, cur->generation, bit)) {
        __atomic_fetch_add(&g_hit_count, 1ULL, __ATOMIC_RELAXED);
        return true;
    }
    if (!alive()) {
        // FALLBACK-2 (issue #567): manager unreachable → allow,
        // counted + rate-limited DAEMON+26. Deleted one milestone after
        // the M15 flip; acceptable only with this tracked removal.
        __atomic_fetch_add(&g_fallback_count, 1ULL, __ATOMIC_RELAXED);
        if (rate_limit_hit(g_consult_warn_count)) {
            log::dmesg_push_sev(log::ErrorSubsystem::DAEMON,
                                log::kDmesgBase_DAEMON + 26,
                                log::LogSeverity::WARN,
                                "shm-manager: gate fallback", cur->id);
        }
        return true;
    }
    ShmRpc req{};
    req.op = static_cast<uint8_t>(ShmMgrOp::GRANT);
    req.owner_id = static_cast<uint32_t>(cur->id);
    req.owner_gen = cur->generation;
    req.epoch = epoch();
    req.arg0 = cur->id;
    req.arg1 = cur->generation;
    req.bitmask = bit;
    ShmRpc reply{};
    __atomic_fetch_add(&g_grant_rpc_count, 1ULL, __ATOMIC_RELAXED);
    if (!rpc(req, reply)) {
        __atomic_fetch_add(&g_fallback_count, 1ULL, __ATOMIC_RELAXED);
        if (rate_limit_hit(g_consult_warn_count)) {
            log::dmesg_push_sev(log::ErrorSubsystem::DAEMON,
                                log::kDmesgBase_DAEMON + 26,
                                log::LogSeverity::WARN,
                                "shm-manager: gate fallback", cur->id);
        }
        return true;
    }
    const int64_t status =
        static_cast<int64_t>(static_cast<int16_t>(reply.status));
    if (status != 0) {
        // A valid cached word that denies is final (FALLBACK-3 analogue):
        // never publish an answer word for a refusal.
        __atomic_fetch_add(&g_deny_count, 1ULL, __ATOMIC_RELAXED);
        return false;
    }
    {
        SpinLockGuard<sync::SpinLock> guard(g_grant_fill_lock);
        uint64_t slot = kGrantCacheSlots;
        for (uint64_t idx = 0; idx < kGrantCacheSlots; ++idx) {
            if (__atomic_load_n(&g_grants[idx].valid, __ATOMIC_ACQUIRE) ==
                0) {
                slot = idx;
                break;
            }
        }
        if (slot == kGrantCacheSlots) {
            slot = 0;
        }
        __atomic_store_n(&g_grants[slot].owner_id, req.owner_id,
                         __ATOMIC_RELAXED);
        __atomic_store_n(&g_grants[slot].owner_gen, req.owner_gen,
                         __ATOMIC_RELAXED);
        __atomic_store_n(&g_grants[slot].mask, reply.bitmask & kShmMaskKnown,
                         __ATOMIC_RELAXED);
        __atomic_store_n(&g_grants[slot].mgr_epoch, epoch(),
                         __ATOMIC_RELAXED);
        __atomic_store_n(&g_grants[slot].valid, 1, __ATOMIC_RELEASE);
    }
    __atomic_fetch_add(&g_hit_count, 1ULL, __ATOMIC_RELAXED);
    const uint32_t granted = reply.bitmask & kShmMaskKnown;
    if ((granted & bit) == 0) {
        __atomic_fetch_add(&g_deny_count, 1ULL, __ATOMIC_RELAXED);
        return false;
    }
    return true;
#else
    (void)bit;
    return true;
#endif
}

bool enforce_available() {
#if CONFIG_SHM_MGR_ENFORCE
    return alive();
#else
    return false;
#endif
}

void snapshot_reset() {
    set_pid(0);
    __atomic_store_n(&g_shm_mgr_epoch, 1U, __ATOMIC_RELAXED);
    for (uint64_t idx = 0; idx < kMaxRings; ++idx) {
        __atomic_store_n(&g_rings[idx].occupied, 0, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&g_ring_count, 0, __ATOMIC_RELAXED);
    for (uint64_t idx = 0; idx < kGrantCacheSlots; ++idx) {
        __atomic_store_n(&g_grants[idx].valid, 0, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&g_consult_count, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_grant_rpc_count, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_hit_count, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_deny_count, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_fallback_count, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_self_skip_count, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_epoch_bump_count, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_epoch_reject_count, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_ring_register_fail_count, 0ULL, __ATOMIC_RELAXED);
}

ShmStats stats() noexcept {
    ShmStats out{};
    out.consult = __atomic_load_n(&g_consult_count, __ATOMIC_RELAXED);
    out.grant_rpc = __atomic_load_n(&g_grant_rpc_count, __ATOMIC_RELAXED);
    out.hit = __atomic_load_n(&g_hit_count, __ATOMIC_RELAXED);
    out.deny = __atomic_load_n(&g_deny_count, __ATOMIC_RELAXED);
    out.fallback = __atomic_load_n(&g_fallback_count, __ATOMIC_RELAXED);
    out.self_rpc_skip =
        __atomic_load_n(&g_self_skip_count, __ATOMIC_RELAXED);
    out.epoch_bumps = __atomic_load_n(&g_epoch_bump_count, __ATOMIC_RELAXED);
    out.epoch_rejects =
        __atomic_load_n(&g_epoch_reject_count, __ATOMIC_RELAXED);
    out.ring_register_fail =
        __atomic_load_n(&g_ring_register_fail_count, __ATOMIC_RELAXED);
    return out;
}

void stats_reset() noexcept {
    __atomic_store_n(&g_consult_count, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_grant_rpc_count, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_hit_count, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_deny_count, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_fallback_count, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_self_skip_count, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_epoch_bump_count, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_epoch_reject_count, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_ring_register_fail_count, 0ULL, __ATOMIC_RELAXED);
}

} // namespace shm_mgr
} // namespace shm
} // namespace kernel

#endif // CONFIG_SHM_MGR
