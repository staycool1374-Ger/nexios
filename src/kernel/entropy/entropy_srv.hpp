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

/// @file entropy_srv.hpp
/// @brief Entropy externalization proxy (issue #566, F13 strangler step a).
///        Kernel-side contract for the userspace entropy-srv PD: 56 B wire
///        RPC, generation-tagged PID cell, epoch/liveness, tombstone drain,
///        and the draw/expand entry points used by the GETRANDOM handler
///        when `CONFIG_ENTROPY_SRV=1`. Everything here is declaration-only;
///        definitions live in entropy_srv.cpp inside `#if CONFIG_ENTROPY_SRV`,
///        so the OFF build (`CONFIG_ENTROPY_SRV=0`, shipped default) is
///        byte-identical to the pre-#566 tree.
///
///        Split (D1/D3): the PD owns draw authority + per-request seed
///        material; the kernel keeps the CSPRNG (`random_fill`) and the
///        SMAP-guarded user copy. Per call the kernel draws a fresh key K
///        and nonce, mixes `key = K ^ S` with the PD seed S, and expands a
///        ChaCha20 stream into the caller buffer. A zeroed/hostile/stale
///        seed therefore degrades to a plain fresh kernel stream - never
///        weaker than the kernel path.
///
///        Fail contract (FALLBACK):
///        1. ENFORCE=0: a deny/timeout/unreachable PD still serves from the
///           kernel CSPRNG, counted (DAEMON+29).
///        2. ENFORCE=1 with the PD live: a non-zero reply status denies with
///           the frozen SYS_ERR_GENERIC_FAIL, counted (DAEMON+30).
///        3. ENFORCE=1 with the PD unreachable still falls back to the
///           kernel CSPRNG - GETRANDOM may never brick boot (/dev/urandom
///           users, ASLR, TLS).

#pragma once

#include <types.hpp>
#include <kernel/nexios_config.h>

#if CONFIG_ENTROPY_SRV

namespace kernel::entropy::entropy_srv {

/// @brief Wire ops carried in EntropyRpc::op (server dispatch switch).
enum class EntropySrvOp : uint8_t {
    BIND = 0,       ///< server announce / version handshake
    DRAW = 1,       ///< request a seed for `arg0` bytes
    OWNER_DEAD = 2, ///< piggybacked tombstone drain (one-way, no reply)
    LOOPBACK = 3,   ///< echo probe (wire/liveness self test)
};

/// @brief Seed bytes a DRAW reply carries (one ChaCha20 key half).
inline constexpr uint32_t kEntropySeedBytes = 32;

/// @brief Wire version (kernel stamps BIND, the server rejects a
///        mismatched version with a typed error instead of guessing).
inline constexpr uint32_t kEntropyWireVersion = 1;

/// @brief ChaCha20 block size used by the expansion.
inline constexpr uint32_t kEntropyBlockSize = 64;

/// @brief 56 B wire struct (fits CONFIG_IPC_MAX_MSG_SIZE = 64; the queue
///        path is used - SEND_FAST/RECV_FAST are not).
///
///        arg0 semantics per op (pinned contract):
///        - BIND request: wire version; reply: wire version echo.
///        - DRAW request: saturating 32-bit byte count of the caller
///          request; reply: the granted byte count (0 = deny).
///        - LOOPBACK request: opaque echo value; reply: the same value.
///        - OWNER_DEAD: no reply (one-way).
struct EntropyRpc {
    uint8_t op;           ///< EntropySrvOp
    uint8_t flags;        ///< reserved (zero)
    uint16_t rsvd;        ///< reserved (zero)
    uint32_t epoch;       ///< proxy epoch (server purges on increase)
    uint32_t owner_id;    ///< calling task id (kernel-stamped; reply target)
    uint32_t owner_gen;   ///< calling task generation (kernel-stamped)
    uint32_t arg0;        ///< per-op value (see the contract above)
    int16_t status;       ///< reply: negated errno (0 = ok)
    uint16_t rsvd2;       ///< reserved (zero)
    uint8_t seed[kEntropySeedBytes]; ///< reply: fresh seed material
};

static_assert(sizeof(EntropyRpc) == 56,
              "EntropyRpc layout is pinned by the wire contract");
static_assert(__builtin_offsetof(EntropyRpc, seed) == 24,
              "EntropyRpc::seed offset is pinned by the wire contract");
static_assert(sizeof(EntropyRpc) <= CONFIG_IPC_MAX_MSG_SIZE,
              "EntropyRpc must fit the IPC payload ceiling");

/// @brief Draw verdict from the proxy.
enum class EntropyVerdict : uint8_t {
    KEYED = 0,  ///< PD granted: expand with the PD-seeded key
    KERNEL = 1, ///< kernel path: plain random_fill
    DENY = 2,   ///< ENFORCE=1 and the PD refused: frozen generic failure
};

/// @brief Per-call key material (stack-local in the caller frame).
struct EntropyKey {
    uint8_t key[32];  ///< K ^ S (fresh kernel key mixed with the PD seed)
    uint8_t nonce[12]; ///< fresh kernel nonce
};

/// @brief Proxy evidence counters (snapshot-safe).
struct EntropyStats {
    uint64_t draw_rpc;       ///< DRAW RPCs attempted
    uint64_t keyed;          ///< draws served with PD seed material
    uint64_t fallback;       ///< draws served by the kernel CSPRNG
    uint64_t deny;           ///< draws denied by the PD
    uint64_t rpc_timeout;    ///< RPCs that hit the tick bound
    uint64_t self_leg;       ///< draws made by the PD itself
    uint64_t tombstone_drops;///< dead-owner records lost past the ring
    uint64_t owner_dead_sent;///< OWNER_DEAD messages drained
};

/// @brief Record the PID of the entropy-srv daemon task (captures the
///        TCB generation; a recycled id can never be addressed).
void set_pid(uint64_t pid);
/// @brief Get the recorded entropy-srv PID (0 when unset).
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
/// @brief True when the caller is the entropy-srv PD itself (self leg:
///        its own seed draw must never RPC itself).
bool is_self();
/// @brief Obtain per-request key material (PD draw + kernel mix).
/// @param length Caller-requested byte count.
/// @param out Filled on KEYED only.
EntropyVerdict draw(uint64_t length, EntropyKey &out);
/// @brief Expand the key into @p dst with a ChaCha20 stream.
///        Pure compute: no IPC, no locks, no scheduler, no statics.
void expand(const EntropyKey &key, uint8_t *dst, size_t length);
/// @brief Reset all proxy state (test isolation).
void snapshot_reset();
/// @brief Read the evidence counters.
EntropyStats stats();
/// @brief Zero the evidence counters.
void stats_reset();

} // namespace kernel::entropy::entropy_srv

#endif // CONFIG_ENTROPY_SRV
