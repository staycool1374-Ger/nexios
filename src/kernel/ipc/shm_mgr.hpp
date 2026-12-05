#pragma once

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

/// @file shm_mgr.hpp
/// @brief SHM-manager policy proxy (issue #567, F14 strangler step a).
///        Kernel-side contract for the userspace shm-mgr PD: 48 B wire
///        RPC, PID cell, epoch/liveness, ring registry, and the gate
///        consulted by the BUF_* syscall shims. Everything here is
///        declaration-only; definitions live in shm_mgr.cpp inside
///        `#if CONFIG_SHM_MGR`, so the OFF build (`CONFIG_SHM_MGR=0`,
///        shipped default) is byte-identical to the pre-F14 tree.
///        Manager-allows/kernel-enforces: the manager owns SHM bind
///        authority + ring epochs, the kernel enforces on the
///        alloc/free/map/unmap path and performs the page-table/PMM work.

#include <types.hpp>
#include <kernel/nexios_config.h>

namespace kernel::shm::shm_mgr {

/// @brief BUF_ALLOC grant bit (syscall 37).
constexpr uint32_t kShmBitAlloc = 1u << 0;
/// @brief BUF_FREE grant bit (syscall 38).
constexpr uint32_t kShmBitFree = 1u << 1;
/// @brief BUF_MAP grant bit (syscall 39).
constexpr uint32_t kShmBitMap = 1u << 2;
/// @brief BUF_UNMAP grant bit (syscall 40).
constexpr uint32_t kShmBitUnmap = 1u << 3;
/// @brief Bits the kernel consults (ALLOC/FREE/MAP/UNMAP).
constexpr uint32_t kShmMaskKnown = 0x0Fu;

#if CONFIG_SHM_MGR

/// @brief Wire ops carried in ShmRpc::op (server dispatch switch).
enum class ShmMgrOp : uint8_t {
    BIND = 0,      ///< server announce / capability handshake
    GRANT = 1,     ///< grant a BUF_* bitmask to an owner (id + gen keyed)
    RELEASE = 2,   ///< release an owner's grant
    QUERY = 3,     ///< read back an owner's grant (gen-mismatch reads absent)
    EPOCH = 4,     ///< re-adopt the kernel ring table (restart path)
    OWNER_DEAD = 5,///< latch a dead owner's id+generation (lock-free)
    LOOPBACK = 6,  ///< echo probe (parity: kernel vs server path)
};

/// @brief 48 B wire struct (fits CONFIG_IPC_FAST_PAYLOAD_BYTES).
struct ShmRpc {
    uint8_t op;        ///< ShmMgrOp
    uint8_t flags;     ///< reserved (zero)
    uint16_t rsvd;     ///< reserved (zero)
    uint32_t epoch;    ///< proxy epoch (server purges on increase)
    uint32_t owner_id; ///< requesting task id (never PID 1)
    uint32_t owner_gen;///< requesting task generation
    uint64_t arg0;     ///< GRANT/QUERY mask in, LOOPBACK echo payload
    uint64_t arg1;     ///< spare (zero)
    uint32_t ring_id;  ///< ring slot under discussion (EPOCH/QUERY)
    uint32_t bitmask;  ///< grant bits under discussion
    int16_t status;    ///< reply: negated errno in 16-bit two's complement
                       ///< (0 = ok). Every consumer SHALL sign-extend via
                       ///< static_cast<int64_t>(static_cast<int16_t>(reply.status)):
                       ///< a zero-extended read turns -2 into +65534
                       ///< (block_srv.cpp precedent, issue #515).
    uint16_t rsvd2;    ///< reserved (zero)
};

static_assert(sizeof(ShmRpc) == 48,
              "ShmRpc must be exactly 48 B (wire ABI; tail-padded)");

/// @brief Record the PID of the shm-mgr daemon task.
void set_pid(uint64_t pid);
/// @brief Get the recorded shm-mgr PID (0 when unset).
uint64_t get_pid();
/// @brief True when the server task is live (present, not TERMINATED/REAPED).
bool alive();
/// @brief Proxy epoch (bumped on restart / snapshot reset / boot table).
uint32_t epoch();
/// @brief Bump the epoch and purge the grant cache (server restart path).
void bump_epoch();
/// @brief Supervisor hook: record a restart (store pid, bump epoch,
///        clear the grant cache; ring epochs are NOT bumped — I14).
void on_restart(uint64_t pid);
/// @brief Teardown hook: latch a dead owner's id+generation (lock-free)
///        and advance the ring epoch (D5).
void note_dead_owner(uint32_t owner_id, uint32_t owner_gen);
/// @brief Register a composed ring (phys + pages); true when tracked.
///        Same-phys re-register is idempotent; table full fails closed.
bool register_ring(uint64_t phys, uint64_t pages);
/// @brief Unregister a disposed/revoked ring by phys and bump the epoch.
void note_ring_disposed(uint64_t phys);
/// @brief Count of tracked rings (isolation + leak accounting).
uint64_t ring_count();
/// @brief Three-state gate (issue #567, INV-S6): grant cache hit → allow;
///        absent + ENFORCE=0 → allow (advisory); absent + ENFORCE=1 →
///        deny (manager authoritative); unreachable/self → kernel fallback
///        (FALLBACK-2, counted + rate-limited WARN). Valid epoch + gen
///        required; teardown runs no IPC and takes no lock (INV-S8).
/// @return true when @p bit is allowed.
bool gate(uint32_t bit);
/// @brief Generic RPC: validate server, bounded wait, validated reply.
/// @return true with *reply filled on validated reply, false fail-closed
///         (server down, timeout, or reply mismatch) with no block held.
[[nodiscard]] bool rpc(const ShmRpc &req, ShmRpc &reply);
/// @brief Zero the pid/epoch/registry/cache/counters (test isolation;
///        diagnostics only, never an invariant input). Every shm_mgr_live
///        body calls this at entry (registry/cache are .bss).
void snapshot_reset();
/// @brief True when enforcement is compiled in and the manager is live.
bool enforce_available();
/// @brief Consult telemetry (diagnostics only, never an invariant input).
struct ShmStats {
    uint64_t consult = 0;
    uint64_t grant_rpc = 0;
    uint64_t hit = 0;
    uint64_t deny = 0;
    uint64_t fallback = 0;
    uint64_t self_rpc_skip = 0;
    uint64_t epoch_bumps = 0;
    uint64_t epoch_rejects = 0;
    uint64_t ring_register_fail = 0;
};
/// @brief Snapshot the consult counters (all __atomic loads).
ShmStats stats() noexcept;
/// @brief Zero the consult counters (test-isolation hook, diagnostics
/// only, not an invariant input).
void stats_reset() noexcept;

// FALLBACK-1..3 (issue #567, mirrored verbatim in docs/specs §8.9):
// - FALLBACK-1: CONFIG_SHM_MGR=0 → the consult code does not exist;
//   today's BufferPool semantics are the whole story.
// - FALLBACK-2: ENFORCE=1 and the manager unreachable (pid 0, TCB
//   missing/TERMINATED/REAPED, RPC timeout, reply identity/epoch
//   mismatch) or caller == manager → kernel fallback = allow,
//   fallback++, rate-limited DAEMON+26. Deleted one milestone after
//   the flip (tracked: issue #656 pattern; filed for the M15 flip).
// - FALLBACK-3: ENFORCE=1 with the manager live — an absent grant
//   entry denies (the manager is authoritative, this is what makes
//   GRANT meaningful).

#endif // CONFIG_SHM_MGR

} // namespace kernel::shm::shm_mgr
