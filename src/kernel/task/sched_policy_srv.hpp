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

/// @file sched_policy_srv.hpp
/// @brief Scheduler-policy externalization proxy (issue #568, F15 strangler
///        step a). Kernel-side contract for the userspace sched-policy PD:
///        48 B wire RPC, generation-tagged PID cell, epoch/liveness,
///        tombstone drain and the placement-verdict entry point used by the
///        SET_AFFINITY handler when `CONFIG_SCHED_POLICY_SRV=1`.
///        Everything here is declaration-only; definitions live in
///        sched_policy_srv.cpp inside `#if CONFIG_SCHED_POLICY_SRV`, so the
///        OFF build (`CONFIG_SCHED_POLICY_SRV=0`, shipped default) is
///        byte-identical to the pre-#568 tree.
///
///        Split (D1/D2): the PD owns the placement *verdict* - cross-family
///        placement authority, the per-class envelope and the per-owner
///        churn budget. The kernel keeps the clamp chain, the Liu-Leyland
///        admission arithmetic, the lock/quiesce windows and the mutation;
///        §3.5 keeps SET_AFFINITY a KEEP mechanism. The verdict is a prefix
///        to `Scheduler::set_affinity_err`, never a replacement.
///
///        Fail contract (FALLBACK, D6):
///        1. ENFORCE=0: a deny, an empty intersection, an RPC bound expiry,
///           an unreachable PD or a reply that fails identity validation
///           all fall back to the kernel leg verbatim, counted (DAEMON+32).
///        2. ENFORCE=1 with the PD live: a deny fails the call with the
///           frozen SYS_ERR_GENERIC_FAIL, counted (DAEMON+33).
///        3. ENFORCE=1 with the PD unreachable still falls back to the
///           kernel leg - SET_AFFINITY may never brick.
///        A reply that fails identity validation is fail-open to the kernel
///        mechanism even at ENFORCE=1 (it is never consumed as a verdict).

#pragma once

#include <types.hpp>
#include <kernel/nexios_config.h>

#if CONFIG_SCHED_POLICY_SRV

namespace kernel {
struct TaskControlBlock;
}

namespace kernel::sched::sched_policy_srv {

/// @brief Wire ops carried in SchedPolicyRpc::op (server dispatch switch).
enum class SchedPolicyOp : uint8_t {
    BIND = 0,       ///< server announce / version handshake
    LOOPBACK = 1,   ///< echo probe (wire/liveness self test)
    PLACE = 2,      ///< placement verdict for a requested affinity mask
    OWNER_DEAD = 3, ///< piggybacked tombstone drain (one-way, no reply)
    QUERY = 4,      ///< envelope probe (per class)
};

/// @brief Wire version (kernel stamps BIND, the server rejects a
///        mismatched version with a typed error instead of guessing).
inline constexpr uint32_t kSchedPolicyWireVersion = 1;

/// @brief Target class the kernel derives (pointer-free) before the RPC.
enum class SchedPolicyClass : uint8_t {
    USER = 0,     ///< user task
    KERNEL_RT = 1,///< kernel task with a period (RT)
    KERNEL = 2,   ///< kernel task without a period
    PD = 3,       ///< reserved: PD role refinement (unused for now)
};

/// @brief Typed deny reason carried in the reply.
enum class SchedPolicyReason : uint8_t {
    NONE = 0,
    CROSS_FAMILY = 1,
    BUDGET = 2,
    ENVELOPE = 3,
    WIRE = 4,
};

/// @brief 48 B wire struct (fits CONFIG_IPC_MAX_MSG_SIZE = 64; the queue
///        path is used - SEND_FAST/RECV_FAST are not).
///
///        Field reuse per op (pinned contract):
///        - PLACE request: owner/target id+gen, target_parent,
///          target_class, requested_mask; reply: status, deny_reason,
///          granted_mask.
///        - OWNER_DEAD: owner_id/owner_gen only (one-way).
///        - BIND request/reply: requested_mask/granted_mask carry the
///          wire version (the struct has no separate argument word).
///        - LOOPBACK request/reply: requested_mask/granted_mask echo.
///        - QUERY request: target_class; reply: granted_mask envelope.
///        Every reply echoes op, epoch, owner id+gen and target id+gen.
struct SchedPolicyRpc {
    uint8_t op;            ///< SchedPolicyOp
    uint8_t flags;         ///< reserved (zero)
    uint16_t rsvd;         ///< reserved (zero)
    uint32_t epoch;        ///< proxy epoch (server purges on increase)
    uint32_t owner_id;     ///< calling task id (kernel-stamped; reply target)
    uint32_t owner_gen;    ///< calling task generation (kernel-stamped)
    uint32_t target_id;    ///< target task id (kernel-stamped)
    uint32_t target_gen;   ///< target task generation (kernel-stamped)
    uint32_t target_parent;///< target parent id (0 when unknown/wide)
    uint8_t target_class;  ///< SchedPolicyClass (kernel-derived)
    uint8_t deny_reason;   ///< reply: SchedPolicyReason
    int16_t status;        ///< reply: negated errno (0 = ok)
    uint64_t requested_mask; ///< caller-requested affinity mask
    uint64_t granted_mask;   ///< reply: envelope the PD grants
};

static_assert(sizeof(SchedPolicyRpc) == 48,
              "SchedPolicyRpc layout is pinned by the wire contract");
static_assert(__builtin_offsetof(SchedPolicyRpc, requested_mask) == 32,
              "SchedPolicyRpc::requested_mask offset is pinned by the wire");
static_assert(__builtin_offsetof(SchedPolicyRpc, granted_mask) == 40,
              "SchedPolicyRpc::granted_mask offset is pinned by the wire");
static_assert(sizeof(SchedPolicyRpc) <= CONFIG_IPC_MAX_MSG_SIZE,
              "SchedPolicyRpc must fit the IPC payload ceiling");

/// @brief Placement verdict from the proxy.
enum class PlaceVerdict : uint8_t {
    ADMIT = 0, ///< PD admitted: run the mechanism with mask_out
    KERNEL = 1,///< kernel leg: run the mechanism with the requested mask
    DENY = 2,  ///< ENFORCE=1 and the PD refused: frozen generic failure
};

/// @brief Proxy evidence counters (snapshot-safe).
struct PlaceStats {
    uint64_t place_rpc;        ///< PLACE RPCs attempted
    uint64_t admitted;         ///< verdicts granting the full request
    uint64_t narrowed;         ///< verdicts granting a strict subset
    uint64_t deny;             ///< verdicts refusing the placement
    uint64_t fallback;         ///< placements served by the kernel leg
    uint64_t rpc_timeout;      ///< RPCs that hit the tick bound
    uint64_t self_leg;         ///< placements requested by the PD itself
    uint64_t stale_target;     ///< post-RPC target liveness failures
    uint64_t owner_dead_sent;  ///< OWNER_DEAD messages drained
    uint64_t owner_dead_refused; ///< OWNER_DEAD sends refused (retained)
    uint64_t tombstone_drops;  ///< dead-owner records lost past the ring
};

/// @brief Record the PID of the sched-policy daemon task (captures the TCB
///        generation; a recycled id can never be addressed).
void set_pid(uint64_t pid);
/// @brief Get the recorded sched-policy PID (0 when unset).
uint64_t get_pid();
/// @brief Get the recorded TCB generation (0 when unset).
uint32_t get_generation();
/// @brief True when the server task is live (present, not
///        TERMINATED/REAPED, generation match).
bool alive();
/// @brief Proxy epoch (bumped on restart / snapshot reset).
uint32_t epoch();
/// @brief Supervisor hook: record a restart (store pid, bump epoch).
void on_restart(uint64_t pid);
/// @brief Teardown hook: latch a dead owner's id+generation (lock-free,
///        no IPC - runs inside TCB cleanup).
void note_dead_owner(uint32_t owner_id, uint32_t owner_gen);
/// @brief True when the caller is the sched-policy PD itself (self leg:
///        its own placement request must never RPC itself).
bool is_self();
/// @brief Ask the PD for a placement verdict.
/// @param target Target task (already resolved by the caller).
/// @param requested_mask Caller-requested affinity mask.
/// @param mask_out Effective mask on ADMIT (requested & granted).
PlaceVerdict place(TaskControlBlock &target, uint64_t requested_mask,
                   uint64_t &mask_out);
/// @brief Post-RPC target liveness (S5/S7): present, not
///        TERMINATED/REAPED, generation match. Counts stale_target on a
///        failure (the one predicate, second call site).
bool target_live(const TaskControlBlock *target, uint32_t generation);
/// @brief Reset all proxy state (test isolation).
void snapshot_reset();
/// @brief Read the evidence counters.
PlaceStats stats();
/// @brief Zero the evidence counters.
void stats_reset();

#if CONFIG_SCHED_POLICY_SRV_FAULT_INJECT
/// @brief TEST-ONLY seam: make the next target-liveness check fail on the
///        generation conjunct (drives sps_stale_target_forced).
void force_stale_target(bool on);
/// @brief TEST-ONLY seam: make the next target-liveness check fail on the
///        state conjunct (drives sps_dead_target_zombie).
void force_dead_target(bool on);
/// @brief Read back the forced generation-conjunct seam.
bool stale_target_forced();
/// @brief Read back the forced state-conjunct seam.
bool dead_target_forced();
#endif

} // namespace kernel::sched::sched_policy_srv

#endif // CONFIG_SCHED_POLICY_SRV
