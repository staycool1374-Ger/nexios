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

/// @file sync_srv.hpp
/// @brief Sync externalization proxy (issue #565, F12 strangler step a).
///        Kernel-side contract for the userspace sync-srv PD: 48 B wire
///        RPC, PID cell, epoch/liveness, tombstone drain, and the sys_*
///        proxy entry points used by the 29/30 handlers when
///        `CONFIG_SYNC_SRV=1`. Everything here is declaration-only;
///        definitions live in sync_srv.cpp inside `#if CONFIG_SYNC_SRV`,
///        so the OFF build (`CONFIG_SYNC_SRV=0`, shipped default) is
///        byte-identical to the pre-#565 tree.

#pragma once

#include <types.hpp>
#include <kernel/nexios_config.h>

#if CONFIG_SYNC_SRV

namespace kernel::sync::sync_srv {

/// @brief Wire ops carried in SyncRpc::op (server dispatch switch).
enum class SyncSrvOp : uint8_t {
    BIND = 0,       ///< server announce / version handshake
    SET = 1,        ///< apply bits to the target owner's group
    WAIT_ARM = 2,   ///< arm a wait (reply SATISFIED or ARMED)
    WAIT_CANCEL = 3,///< disarm a wait (one-way, best-effort)
    OWNER_DEAD = 4, ///< piggybacked tombstone drain (one-way, no reply)
};

/// @brief Reply flag bits (SyncRpc::flags).
inline constexpr uint8_t kSyncFlagClearOnExit = 1U << 0;
inline constexpr uint8_t kSyncFlagArmed = 1U << 1;
inline constexpr uint8_t kSyncFlagSatisfied = 1U << 2;

/// @brief Wake-word namespace (issue #565, INV-S2): the server wakes a
///        waiter with NOTIFY(27) carrying tag | token. High 32 bits are
///        the tag ("SYNC" ASCII), low 32 the client's per-wait token.
///        Non-zero by construction (Notify treats 0 as empty) and
///        collision-free against IRQ vectors (small) and existing pulses
///        (0xDEAD0001, 0x50414752, 0x5458, 0xDE8B6001).
inline constexpr uint64_t kSyncSrvWakeTag = 0x53594E4300000000ULL;

/// @brief True when the notify value is a sync-srv wake word.
inline bool is_sync_wake(uint64_t value) noexcept {
    return (value & 0xFFFFFFFF00000000ULL) == kSyncSrvWakeTag;
}

/// @brief Extract the per-wait token from a sync wake word.
inline uint32_t sync_wake_token(uint64_t value) noexcept {
    return static_cast<uint32_t>(value & 0xFFFFFFFFULL);
}

/// @brief Wire version (issue #565): kernel stamps BIND, the server
///        rejects a mismatched version with a typed error instead of
///        guessing.
inline constexpr uint64_t kSyncSrvWireVersion = 1;

/// @brief Foreign/stale-wake mismatch ceiling (issue #565, I6): a
///        non-matching wake word is held aside and the caller re-parks;
///        past this many mismatches the proxy cancels and fails typed.
///        One per live task bounds the retry.
inline constexpr uint32_t kSyncWakeMismatchLimit = CONFIG_MAX_TASKS;

/// @brief 48 B wire struct (fits CONFIG_IPC_FAST_PAYLOAD_BYTES).
struct SyncRpc {
    uint8_t op;         ///< SyncSrvOp
    uint8_t flags;      ///< request: kSyncFlagClearOnExit; reply: ARMED/SATISFIED
    uint16_t rsvd;      ///< reserved (zero)
    uint32_t epoch;     ///< proxy epoch (server purges on increase)
    uint32_t owner_id;  ///< calling task id (kernel-stamped; reply target)
    uint32_t owner_gen; ///< calling task generation (kernel-stamped)
    uint64_t bits;      ///< SET: bits to apply; WAIT_ARM: wanted bits
    uint64_t arg0;      ///< SET: target id; WAIT_ARM: client token (low 32);
                        ///< BIND: wire version
    uint64_t arg1;      ///< SET: target generation (low 32); WAIT_ARM:
                        ///< clear_on_exit (0/1)
    int16_t status;     ///< reply: negated errno (0 = ok)
    uint16_t rsvd2;     ///< reserved (zero)
};

static_assert(sizeof(SyncRpc) <= 48,
              "SyncRpc must fit the 48 B fast IPC payload");

/// @brief Record the PID of the sync-srv daemon task.
void set_sync_srv_pid(uint64_t pid);
/// @brief Get the recorded sync-srv PID (0 when unset).
uint64_t get_sync_srv_pid();
/// @brief True when the server task is live (present, not TERMINATED/REAPED).
bool sync_srv_alive();
/// @brief Proxy epoch (bumped on restart / snapshot reset).
uint32_t sync_srv_epoch();
/// @brief Bump the epoch and purge tombstones (server restart path).
void sync_srv_bump_epoch();
/// @brief Supervisor hook: record a restart (store pid, bump epoch).
void on_restart(uint64_t pid);
/// @brief Teardown hook: latch a dead owner's id+generation (lock-free,
///        no IPC — runs inside TCB cleanup).
void note_dead_owner(uint32_t owner_id, uint32_t owner_gen);
/// @brief sys_event_set proxy (called under CONFIG_SYNC_SRV only).
/// @return SYS_ERR_* ABI word (SYS_ERR_OK on applied).
uint64_t sys_event_set_srv(uint64_t target_id, uint64_t bits);
/// @brief sys_event_wait proxy (called under CONFIG_SYNC_SRV only).
///        Parks the caller on its own TCB notify (tagged wake word) with
///        reply_wait death cover; bounded server RPC (INV-MK-3).
/// @return SYS_ERR_* ABI word (SYS_ERR_OK on satisfied).
uint64_t sys_event_wait_srv(uint64_t wanted, uint64_t clear_on_exit);
/// @brief Lifetime tombstone drops past the ring (evidence getter).
uint64_t tombstone_drops_total();
/// @brief Lifetime stale-wake consumptions (evidence getter).
uint64_t stale_wake_drops_total();

} // namespace kernel::sync::sync_srv

#endif // CONFIG_SYNC_SRV
