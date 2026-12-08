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

/// @file log_srv.hpp
/// @brief Log-sink PD contract (issue #51, strangler step a; completed by
///        issue #569, F16). Kernel-side contract for the userspace log-srv
///        PD: the 64 B wire-v2 RPC, the generation-tagged PID cell, the
///        epoch/liveness predicate, the tombstone drain, the read verdict
///        and the one-way sink forward. Everything here is
///        declaration-only; definitions live in log_srv.cpp inside
///        `#if CONFIG_LOG_SRV`, so the OFF build (`CONFIG_LOG_SRV=0`,
///        shipped default) is byte-identical to the pre-#51 tree. The
///        kernel panic path never leaves the kernel.
///
///        Split (D1, docs/specs/log-srv.md): the PD owns the record
///        *mirror*, the read *verdict* and the meter/drop policy. The
///        kernel keeps DmesgService/KlogService (the authoritative rings),
///        format_dmesg_entry, the for_each walk, the SMAP-guarded user copy,
///        the clear arm and the panic raw path.
///
///        Fail contract (FALLBACK, D6):
///        1. ENFORCE=0: a deny, a zero admitted window, a bound expiry, an
///           unreachable PD or a reply that fails identity validation all
///           fall back to the kernel leg verbatim (walk + copy of the full
///           requested size), counted (DAEMON+35).
///        2. ENFORCE=1 with the PD live: a deny (or an admitted window of 0)
///           fails the call with the frozen SYS_ERR_GENERIC_FAIL - never a
///           silent 0-byte success, because "denied" must be
///           distinguishable from "ring empty", counted (DAEMON+38).
///        3. ENFORCE=1 with the PD unreachable still falls back to the
///           kernel leg - a read may never brick on a Restartable PD's
///           death, counted (DAEMON+35).
///        4. The reply-identity-mismatch leg is fail-open at ENFORCE=1 too:
///           a forged, torn or newer-epoch reply is never a verdict.

#include <types.hpp>
#include <kernel/nexios_config.h>

namespace kernel {
namespace log {
struct LogEntry;
}
} // namespace kernel

namespace kernel::log_srv {

#if CONFIG_LOG_SRV

/// @brief Wire version (kernel stamps BIND, the server rejects a
///        mismatched version with a typed error instead of guessing).
///        v2 is the 64 B structured-record protocol (issue #569): the v1
///        40 B probe struct could not carry a record.
inline constexpr uint32_t kLogSrvWireVersion = 2;

/// @brief Text bytes carried per record chunk (the wire tail).
inline constexpr uint32_t kLogTextChunkBytes = 28;

/// @brief Chunks per record: 4 x 28 B covers the 96 B LogEntry message
///        field, so a record never needs more than one message per chunk.
inline constexpr uint32_t kLogRecordChunks = 4;

/// @brief LogRpc::flags bits.
enum class LogFlags : uint8_t {
    LAST_CHUNK = 1 << 0, ///< final chunk of one record
    TRUNCATED = 1 << 1,  ///< the record exceeded kLogRecordChunks
    DEGRADED = 1 << 2,   ///< the PD served a degraded (metered) reply
};

/// @brief Wire ops carried in LogRpc::op (server dispatch switch).
enum class LogSrvOp : uint8_t {
    BIND = 0,         ///< server announce / version handshake
    SINK_PUSH = 1,    ///< one record chunk into the PD mirror (one-way)
    SINK_DRAIN = 2,   ///< read one mirrored record chunk at a cursor
    METER = 3,        ///< drop/meter counters probe
    INJECT_DROP = 4,  ///< one-shot drop drill (diagnostic)
    KLOG_VERDICT = 5,  ///< read verdict for syscall 48 (policy prefix)
    LOOPBACK = 6,     ///< echo probe (wire/liveness self test)
    OWNER_DEAD = 7,   ///< piggybacked tombstone drain (one-way, no reply)
};

/// @brief 64 B wire struct, exactly the IPC message payload ceiling.
///
///        Field reuse per op (pinned contract):
///        - KLOG_VERDICT request: arg0 = requested bytes; reply: arg0 =
///          admitted bytes (0 = deny), status = negated errno.
///        - SINK_PUSH: seq, tick, arg0 = chunk offset, err_code, subsys,
///          severity, chunk_index, text_len, text[] (one-way).
///        - SINK_DRAIN request: seq = cursor; reply: one record chunk plus
///          arg0 = next cursor.
///        - METER reply: arg0 = records, seq = dropped, tick = partials,
///          err_code = next_seq (compact tuple).
///        - BIND/LOOPBACK: arg0 carries the wire version / the echo value.
///        - OWNER_DEAD: owner_id/owner_gen only (one-way).
///        Every reply echoes op, epoch and owner id+gen.
struct LogRpc {
    uint32_t epoch;      ///< 0: proxy epoch (server purges on increase)
    uint32_t owner_id;   ///< 4: calling task id (kernel-stamped)
    uint32_t owner_gen;  ///< 8: calling task generation (kernel-stamped)
    uint32_t seq;        ///< 12: record seq (push) / drain cursor (drain)
    uint32_t tick;       ///< 16: record tick (saturating u32)
    uint32_t arg0;       ///< 20: per-op u32 (requested/admitted/next cursor)
    uint32_t err_code;   ///< 24: catalog code (kDmesgBase_* + n, u32 safe)
    int16_t status;      ///< 28: reply: negated errno (0 = ok)
    uint8_t op;          ///< 30: LogSrvOp
    uint8_t flags;       ///< 31: LogFlags bits
    uint8_t subsys;      ///< 32: ErrorSubsystem id
    uint8_t severity;    ///< 33: LogSeverity
    uint8_t chunk_index; ///< 34: 0..kLogRecordChunks-1 within one record
    uint8_t text_len;    ///< 35: bytes valid in text[] (<= 28)
    char text[kLogTextChunkBytes]; ///< 36: message chunk
};

static_assert(sizeof(LogRpc) == 64,
              "LogRpc layout is pinned by the wire contract");
static_assert(__builtin_offsetof(LogRpc, arg0) == 20,
              "LogRpc::arg0 offset is pinned by the wire");
static_assert(__builtin_offsetof(LogRpc, err_code) == 24,
              "LogRpc::err_code offset is pinned by the wire");
static_assert(__builtin_offsetof(LogRpc, op) == 30,
              "LogRpc::op offset is pinned by the wire");
static_assert(__builtin_offsetof(LogRpc, text) == 36,
              "LogRpc::text offset is pinned by the wire");
static_assert(sizeof(LogRpc) <= CONFIG_IPC_MAX_MSG_SIZE,
              "LogRpc must fit the IPC payload ceiling");

/// @brief Read verdict from the proxy.
enum class LogVerdict : uint8_t {
    ADMIT = 0, ///< PD admitted: copy min(requested, admitted)
    KERNEL = 1,///< kernel leg: walk + copy the full requested size
    DENY = 2,  ///< ENFORCE=1 and the PD refused: frozen generic failure
};

/// @brief Proxy evidence counters (snapshot-safe).
struct LogStats {
    uint64_t push_sent;        ///< push chunks accepted by the queue
    uint64_t push_refused;     ///< push sends refused (queue full / down)
    uint64_t push_chunks;      ///< push chunks attempted
    uint64_t mirror_gap;       ///< records that could not be fully mirrored
    uint64_t read_rpc;         ///< KLOG_VERDICT RPCs attempted
    uint64_t read_admitted;    ///< verdicts granting the full request
    uint64_t read_narrowed;    ///< verdicts granting a strict subset
    uint64_t read_deny;        ///< verdicts refusing the read
    uint64_t fallback;         ///< reads served by the kernel ring leg
    uint64_t rpc_timeout;      ///< RPCs that hit the tick bound
    uint64_t self_leg;         ///< reads made by the PD itself
    uint64_t owner_dead_sent;  ///< OWNER_DEAD messages drained
    uint64_t owner_dead_refused; ///< OWNER_DEAD sends refused (retained)
    uint64_t tombstone_drops;  ///< dead-owner records lost past the ring
};

/// @brief Record the PID of the log-srv daemon task (captures the TCB
///        generation; a recycled id can never receive kernel log text).
void set_log_srv_pid(uint64_t pid);
/// @brief Get the recorded log-srv PID (0 when unset).
uint64_t get_log_srv_pid();
/// @brief Get the recorded TCB generation (0 when unset).
uint32_t get_log_srv_generation();
/// @brief True when the server task is live (present, not
///        TERMINATED/REAPED, generation match).
bool log_srv_alive();
/// @brief Proxy epoch (bumped on restart / snapshot reset / boot table).
uint32_t log_srv_epoch();
/// @brief Bump the epoch and purge tombstones (server restart path).
void log_srv_bump_epoch();
/// @brief Supervisor hook: record a restart (store pid, bump epoch).
void log_srv_on_restart(uint64_t pid);
/// @brief Teardown hook: latch a dead owner's id+generation (lock-free,
///        no IPC - runs inside TCB cleanup).
void log_srv_note_dead_owner(uint32_t owner_id, uint32_t owner_gen);
/// @brief True when the caller is the log-srv PD itself (self leg: its own
///        read must never RPC itself).  Id-only by design (plan (c)): the
///        handler checks it before any RPC, and rpc()/admit_read() gate on
///        the generation-validated alive() first, so a recycled id can only
///        ever land on the kernel leg - no IPC, no leak.
bool is_self();
/// @brief Ask the PD for a read verdict.
/// @param requested Caller-requested byte count.
/// @param admitted_out PD-admitted byte count on ADMIT.
LogVerdict admit_read(uint64_t requested, uint64_t &admitted_out);
/// @brief One-way, never-blocking record forward into the PD mirror.
/// @return true when the whole record was accepted by the queue.
bool push_record(const kernel::log::LogEntry &entry);
/// @brief Reset all proxy state (test isolation).
void snapshot_reset();
/// @brief Read the evidence counters.
LogStats stats();
/// @brief Zero the evidence counters.
void stats_reset();
/// @brief Generic RPC: validate server, bounded wait, validated reply.
/// @return true with @p reply filled on a validated reply, false
///         fail-closed (server down, timeout, or reply mismatch).
[[nodiscard]] bool log_srv_rpc(const LogRpc &req, LogRpc &reply);
/// @brief BIND probe: attach to a live PD, expect ok.
/// @return 0 on bound, -ENOSYS when the server is unavailable.
int64_t log_srv_probe_bind();
/// @brief LOOPBACK probe: echo @p payload through the PD.
/// @return 0 on an exact echo, -ENOSYS when unavailable.
int64_t probe_loopback(uint32_t payload, uint32_t &echo_out);
/// @brief METER probe: read the PD's compact counter tuple.
/// @param records_out Mirrored records (arg0).
/// @param dropped_out Dropped records (seq).
/// @return 0 on a reply, -ENOSYS when the server is unavailable.
int64_t probe_meter(uint32_t &records_out, uint32_t &dropped_out);
/// @brief Drop drill: one-shot INJECT_DROP.
/// @return 0 posted, -ENOSYS when the server is unavailable.
int64_t log_srv_fault_drop();

#if CONFIG_LOG_SRV_FAULT_INJECT
/// @brief TEST-ONLY seam: force the next reply identity check to fail on
///        the epoch conjunct (drives the fail-open leg deterministically).
void force_epoch_mismatch(bool on);
/// @brief Read back the forced epoch-mismatch seam.
bool epoch_mismatch_forced();
#endif

#endif // CONFIG_LOG_SRV

} // namespace kernel::log_srv
