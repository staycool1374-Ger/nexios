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

/// @file cap_broker.hpp
/// @brief Capability-broker policy proxy (issue #240, strangler step a).
///        Kernel-side contract for the userspace cap-broker PD: 48 B wire
///        RPC, PID cell, epoch/liveness, tombstone drain, and probe
///        entry points. Everything here is declaration-only; definitions
///        live in cap_broker.cpp inside `#if CONFIG_CAP_BROKER`, so the OFF
///        build (`CONFIG_CAP_BROKER=0`, shipped default) is byte-identical
///        to the pre-#240 tree. Broker-allows/kernel-enforces: the broker
///        manages per-task policy words, the kernel enforces the cached
///        word on the grant/copy/mint/retype path. Step-a: BIND+LOOPBACK
///        live, policy ops typed -ENOSYS pre-flip.

#include <types.hpp>
#include <kernel/nexios_config.h>

namespace kernel::cap_broker {

#if CONFIG_CAP_BROKER

/// @brief Wire ops carried in CapBrokerRpc::op (server dispatch switch).
enum class CapBrokerOp : uint8_t {
    BIND = 0,        ///< server announce / capability handshake
    LOOPBACK = 1,    ///< echo probe (parity: kernel vs server path)
    SET_POLICY = 2,  ///< set per-task delegation mask (step-b; -ENOSYS now)
    GET_POLICY = 3,  ///< read back per-task mask (step-b; -ENOSYS now)
    CLEAR_POLICY = 4,///< clear per-task mask bits (step-b; -ENOSYS now)
};

/// @brief 48 B wire struct (fits CONFIG_IPC_FAST_PAYLOAD_BYTES).
struct CapBrokerRpc {
    uint8_t op;         ///< CapBrokerOp
    uint8_t flags;      ///< reserved (zero)
    uint16_t rsvd;      ///< reserved (zero)
    uint32_t epoch;     ///< proxy epoch (server purges on increase)
    uint32_t owner_id;  ///< requesting task id (issue #441: never PID 1)
    uint32_t owner_gen; ///< requesting task generation
    uint64_t target_id; ///< policy target task id (SET/GET/CLEAR)
    uint32_t mask;      ///< delegation mask bits (SET/CLEAR)
    uint32_t target_gen;///< policy target generation (SET/GET/CLEAR;
                        ///< a mismatch reads as absent, issue #191)
    uint64_t arg0;      ///< LOOPBACK echo payload
    uint16_t status_op; ///< echoed op for mismatch detection
    uint16_t status;    ///< reply: negated errno in 16-bit two's complement
                        ///< (0 = ok). Every consumer SHALL sign-extend via
                        ///< static_cast<int64_t>(static_cast<int16_t>(reply.status)):
                        ///< a zero-extended read turns -2 into +65534
                        ///< (block_srv.cpp precedent, issue #515).
    uint32_t rsvd3;     ///< reserved (zero)
};

static_assert(sizeof(CapBrokerRpc) <= 48,
              "CapBrokerRpc must fit the 48 B fast IPC payload");

/// @brief Record the PID of the cap-broker daemon task.
void set_cap_broker_pid(uint64_t pid);
/// @brief Get the recorded cap-broker PID (0 when unset).
uint64_t get_cap_broker_pid();
/// @brief True when the server task is live (present, not TERMINATED/REAPED).
bool cap_broker_alive();
/// @brief Proxy epoch (bumped on restart / snapshot reset / boot table).
uint32_t cap_broker_epoch();
/// @brief Bump the epoch and purge tombstones (server restart path).
void cap_broker_bump_epoch();
/// @brief Supervisor hook: record a restart (store pid, bump epoch).
void cap_broker_on_restart(uint64_t pid);
/// @brief Teardown hook: latch a dead owner's id+generation (lock-free).
void note_dead_owner(uint32_t owner_id, uint32_t owner_gen);
/// @brief Consult the cached policy word (issue #191, INV-S6): read-only
/// fast path — never IPC, never blocks. Valid only while the entry epoch
/// matches both epochs and the generation matches; otherwise deny
/// (fail closed) and latch a miss for supervisor refresh.
/// @return true when @p bit is allowed for (@p target_id, @p target_gen).
bool policy_allows(uint64_t target_id, uint32_t target_gen, uint32_t bit);
/// @brief VFS delegation bit (issue #515): the broker may restrict file
/// ops only when it holds an entry; absent entries allow (advisory
/// pre-flip, FALLBACK-3). Mirrors CBP_BIT_VFS in
/// userspace/cap_broker_policy.h — keep the two in lockstep.
constexpr uint32_t kCapBrokerAllowVfs = 1u << 4;
/// @brief Bits the kernel consults (GRANT/COPY/MINT/RETYPE + VFS).
constexpr uint32_t kCapBrokerMaskKnown = 0x1Fu;
/// @brief Consult telemetry (diagnostics only, never an invariant input).
struct PolicyStats {
    uint64_t consult = 0;
    uint64_t hit = 0;
    uint64_t miss = 0;
    uint64_t refresh_ok = 0;
    uint64_t refresh_fail = 0;
    uint64_t deny = 0;
    /// Unreachable-broker consults that denied (delegation bits; the VFS
    /// advisory allow is not counted) - #656 DENY-1.
    uint64_t unreachable_deny = 0;
    /// Self-call consults where self-RPC is skipped (the broker cannot
    /// answer itself; deny-closed) - #656 SELF-1.
    uint64_t self_rpc_skip = 0;
};
/// @brief Snapshot the consult counters (all __atomic loads).
PolicyStats policy_stats() noexcept;
/// @brief Zero the consult counters (test-isolation hook, diagnostics
/// only, not an invariant input).
void policy_stats_reset() noexcept;
/// @brief Fill one cache entry from the broker (issue #191): supervisor
/// context only (documented). GET_POLICY via cap_broker_rpc bounded by
/// kRpcGuardTicks; stamps both epochs; on RPC failure the entry stays
/// invalid (fail closed) + DAEMON+22 WARN. Publishes only on a validated
/// answer: reply.status == 0 plus a matching target_id/target_gen echo
/// (issue #515: an error answer is never a word, FALLBACK-4).
/// @return true when an entry was filled.
bool policy_refresh(uint64_t target_id, uint32_t target_gen);
/// @brief Invalidate the whole policy cache (epoch bump / owner death).
void policy_invalidate_all();
/// @brief Three-state consult gate (issue #515): hit → enforce cached
/// word; absent + broker live + not self → bounded `policy_refresh` then
/// re-check; unreachable or caller == bound broker → no RPC, deny-closed
/// (delegation bits deny; the VFS bit keeps the FALLBACK-3 advisory
/// tail), counted `unreachable_deny` (delegation denials only) /
/// `self_rpc_skip` + rate-limited `DAEMON+24`. No ambient allow
/// (DENY-1/SELF-1, #656). Valid deny is final (FALLBACK-4).
/// Task context only; the caller SHALL hold no cap/scheduler/spinlock and
/// SHALL NOT be an ISR (INV-S8); may block ≤ kRpcGuardTicks.
/// @return true when @p bit is allowed for (@p target_id, @p target_gen).
[[nodiscard]] bool policy_gate(uint64_t target_id, uint32_t target_gen,
                               uint32_t bit) noexcept;
/// @brief Forget one cached entry (called after every accepted SET/CLEAR
/// so the kernel never enforces a replaced word).
void policy_forget(uint64_t target_id, uint32_t target_gen) noexcept;
/// @brief True when enforcement is compiled in and the broker is live.
bool enforce_available();
/// @brief Generic RPC: validate server, bounded wait, validated reply.
/// @return true with *reply filled on a validated reply, false fail-closed
///         (server down, timeout, or reply mismatch) with no block held.
[[nodiscard]] bool cap_broker_rpc(const CapBrokerRpc &req,
                                  CapBrokerRpc &reply);
/// @brief BIND probe: attach to a live PD, expect ok.
/// @return 0 on bound, -ENOSYS when the server is unavailable.
int64_t cap_broker_probe_bind();
/// @brief LOOPBACK probe: echo arg0 through the live PD.
/// @return 0 with *echo filled on success, -ENOSYS when unavailable.
int64_t cap_broker_probe_loopback(uint64_t payload, uint64_t *echo);
/// @brief SET_POLICY probe (issue #515): live PD required. Self or
/// supervisor may SET any target; anyone else gets -EPERM.
/// @return 0 on stored, -ENOENT (no live target), -EPERM, -ENOSPC,
/// -EINVAL (unknown mask bits), or -38 when the server is unavailable.
int64_t cap_broker_probe_set_policy(uint64_t target_id, uint32_t mask);
/// @brief GET_POLICY probe (issue #515): live PD required, same
/// authority gate as SET.
/// @return 0 with *mask filled on success, -ENOENT on missing/gen
/// mismatch, -EPERM, or -38 when unavailable.
int64_t cap_broker_probe_get_policy(uint64_t target_id, uint64_t *mask);
/// @brief CLEAR_POLICY probe (issue #515): live PD required, same
/// authority gate as SET. Idempotent (clearing an absent id is 0).
/// Forgets the cached entry on success.
/// @return reply status, -ENOENT (no live target), -EPERM, or -38.
int64_t cap_broker_probe_clear_policy(uint64_t target_id);

// FALLBACK-1/3/4 + DENY-1/SELF-1 (issue #515, #656; mirrored in
// docs/specs §8.7):
// - FALLBACK-1: CONFIG_CAP_BROKER_ENFORCE=0 → the consult code does not
//   exist; today's semantics (local CNode word) are the whole story.
// - DENY-1 (replaces the deleted FALLBACK-2): ENFORCE=1 and the broker
//   unreachable (pid 0, TCB missing/TERMINATED/REAPED, RPC timeout,
//   reply identity/epoch mismatch) → deny, never allow;
//   `unreachable_deny++` (delegation bits only; the VFS advisory allow
//   is excluded), rate-limited DAEMON+24. The allow fallback was
//   deleted by #656.
// - SELF-1 (retired allow): caller == bound broker has no answer path -
//   cache-only, no self-RPC; delegation bits deny, `self_rpc_skip++`;
//   never an allow.
// - FALLBACK-3: ENFORCE=1 with the broker live — delegation bits
//   (GRANT/COPY/MINT/RETYPE): an absent entry denies (broker is
//   authoritative, this is what makes SET_POLICY meaningful). VFS bit:
//   an absent entry allows (advisory pre-flip: vfsd authorize stays the
//   VFS authority this milestone; the broker may only restrict when it
//   has an entry). Both legs count miss/deny and emit rate-limited
//   DAEMON+24.
// - FALLBACK-4: a valid cached word that denies is final; unreachability
//   is not an answer and is never substituted for one.

#endif // CONFIG_CAP_BROKER

} // namespace kernel::cap_broker
