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

/// @file vfs_srv.hpp
/// @brief VFS server proxy (issue #47, strangler step a → step b3; #517
///        Option C microkernel completion: serialized staging control
///        plane, lock-free-wake REMOTE/LOCAL channels, PD-mediated
///        namespace authorization, revoke cascade, bounded lifecycle).
///        Kernel-side contract for the userspace vfs-srv PD: 48 B wire
///        RPC, PID/epoch identity, tombstone drain, per-open channel ABI,
///        and the sys_* proxy entry points. Everything here is
///        declaration-only; definitions live in vfs_srv.cpp inside
///        `#if CONFIG_VFS_SRV`, so the OFF build (`CONFIG_VFS_SRV=0`,
///        shipped default) is byte-identical to the pre-#47 tree.

#include <types.hpp>
#include <kernel/nexios_config.h>

namespace kernel::vfs_srv {

#if CONFIG_VFS_SRV

/// @brief Wire ops carried in VfsRpc::op (server dispatch switch).
///        Ops 0..8 are the frozen step-a ABI; 9..19 are step b3; 20..24
///        are the #517 Option C control plane / channel ops.
enum class VfsSrvOp : uint8_t {
    BIND = 0,          ///< server announce / capability handshake
    INITRD = 1,        ///< initrd backend probe (diagnostic pre-b3)
    FAT32 = 2,         ///< fat32 backend probe (diagnostic pre-b3)
    TMPFS = 3,         ///< tmpfs backend probe (diagnostic pre-b3)
    DEVFS = 4,         ///< devfs backend probe (diagnostic pre-b3)
    PIPE = 5,          ///< pipe backend probe (diagnostic pre-b3)
    RAMDISK = 6,       ///< ramdisk_fs backend probe (diagnostic pre-b3)
    PROCFS_RENDER = 7, ///< procfs render probe (renders stay in-kernel)
    INJECT_CORRUPT = 8,///< one-shot corrupt-backend drill (diagnostic)
    CAP_GET = 9,       ///< convey one row cap (index order, BIND goes last)
    OPEN = 10,         ///< open path in backend → handle (ino = handle)
    CLOSE = 11,        ///< close handle (double-close is a typed error)
    READ = 12,         ///< read staged bytes via handle (offset/size)
    WRITE = 13,        ///< write PD-owned store via handle (offset/size)
    STAT = 14,         ///< stat path → size/mode in offset/size fields
    READDIR = 15,      ///< readdir path → one name per call (ino = next)
    CREATE = 16,       ///< create file in PD-owned store
    UNLINK = 17,       ///< unlink path in PD-owned store (typed errors)
    BACKEND_STATUS = 18, ///< publish magic/version/ops/bytes/faults
    INJECT_BACKEND_FAULT = 19, ///< one-shot -EIO on next op of a backend
    MKDIR = 20,        ///< mkdir path (PD-owned stores)
    RMDIR = 21,        ///< rmdir path (PD-owned stores)
    CHANNEL_BIND = 22, ///< bind a REMOTE shared-ring channel to the PD
    CHANNEL_SERVICE = 23, ///< wake/empty-wake pulse (no reply, no window)
    RESOLVE = 24,      ///< PD-mediated namespace resolution (ino/preconds)
    TEST_WINDOW_DROP = 25, ///< test seam: emulate fresh PD with g_win_va=0
};

/// @brief Backends served by vfs-srv (step b3).
enum class VfsBackend : uint8_t {
    INITRD = 0,
    FAT32 = 1,
    TMPFS = 2,
    DEVFS = 3,
    PIPE = 4,
    RAMDISK = 5,
    PROCFS = 6,
    COUNT = 7,
};

/// @brief Shared-window layout (single DMA_REGION SDF row cap, 4 pages).
///        Legacy/proxy control-plane staging: 12 KiB data (staged raw
///        bytes in / PD bytes out), 64 B name slot, header echo, stats.
///        The per-open channel frame uses the channel layout below.
constexpr uint64_t kVfsRegionPages = 4;
constexpr uint64_t kVfsDataOffset = 0x000;
constexpr uint64_t kVfsDataSize = 0x3000;
constexpr uint64_t kVfsNameOffset = 0x3000;
constexpr uint64_t kVfsMaxName = 64;
constexpr uint64_t kVfsHdrOffset = 0x3080;
constexpr uint64_t kVfsStatsOffset = 0x30C0;

/// @brief Backend status block published by the PD (≤ 48 B, magic-gated).
struct VfsBackendStatus {
    uint64_t magic;    ///< kVfsBackendStatusMagic
    uint32_t version;  ///< kVfsBackendStatusVersion
    uint32_t ops;      ///< served ops since bind/epoch
    uint64_t bytes;    ///< served bytes since bind/epoch
    uint32_t faults;   ///< injected faults served since bind/epoch
    uint32_t rsvd;     ///< reserved (zero)
};

constexpr uint64_t kVfsBackendStatusMagic = 0x5646535354415453ULL;
constexpr uint32_t kVfsBackendStatusVersion = 1;

/// @brief Op-scoped wire flags (never a global capability toggle).
constexpr uint8_t kVfsRpcFlagDegraded = 0x01; ///< backend unavailable (legacy)
constexpr uint8_t kVfsFlagOpenCreate = 0x40;  ///< OPEN only: create-intent
constexpr uint8_t kVfsFlagNoReply = 0x80;     ///< CLOSE/CHANNEL_SERVICE only

/// @brief Wire errno table (negated int16 in VfsRpc::status / VfsChanCpl).
constexpr int32_t kVfsErrnoENOENT = 2;
constexpr int32_t kVfsErrnoEIO = 5;
constexpr int32_t kVfsErrnoEAGAIN = 11;
constexpr int32_t kVfsErrnoEACCES = 13;
constexpr int32_t kVfsErrnoEBUSY = 16;
constexpr int32_t kVfsErrnoEEXIST = 17;
constexpr int32_t kVfsErrnoENOTDIR = 20;
constexpr int32_t kVfsErrnoEISDIR = 21;
constexpr int32_t kVfsErrnoEINVAL = 22;
constexpr int32_t kVfsErrnoENFILE = 23;
constexpr int32_t kVfsErrnoENOSPC = 28;
constexpr int32_t kVfsErrnoEROFS = 30;
constexpr int32_t kVfsErrnoENAMETOOLONG = 36;
constexpr int32_t kVfsErrnoENOSYS = 38;
constexpr int32_t kVfsErrnoENOTEMPTY = 39;

/// @brief 48 B wire struct (fits CONFIG_IPC_FAST_PAYLOAD_BYTES).
struct VfsRpc {
    uint8_t op;         ///< VfsSrvOp
    uint8_t flags;      ///< op-scoped flags (see kVfs*Flag*)
    uint16_t rsvd;      ///< reserved (zero)
    uint32_t epoch;     ///< proxy epoch (server purges on increase)
    uint32_t owner_id;  ///< requesting task id
    uint32_t owner_gen; ///< requesting task generation
    uint64_t ino;       ///< vnode/handle/phys (probe-scoped)
    uint64_t offset;    ///< byte offset / backend (op-scoped)
    uint64_t size;      ///< byte count / flags / handle (op-scoped)
    uint16_t status_op; ///< echoed op for mismatch detection
    uint16_t status;    ///< reply: negated errno (0 = ok)
    uint32_t rsvd2;     ///< CHANNEL_BIND gen / inode / flags (op-scoped)
};

static_assert(sizeof(VfsRpc) == 48,
              "VfsRpc must stay 48 B (fast IPC payload)");
static_assert(__builtin_offsetof(VfsRpc, op) == 0 &&
                  __builtin_offsetof(VfsRpc, flags) == 1 &&
                  __builtin_offsetof(VfsRpc, rsvd) == 2 &&
                  __builtin_offsetof(VfsRpc, epoch) == 4 &&
                  __builtin_offsetof(VfsRpc, owner_id) == 8 &&
                  __builtin_offsetof(VfsRpc, owner_gen) == 12 &&
                  __builtin_offsetof(VfsRpc, ino) == 16 &&
                  __builtin_offsetof(VfsRpc, offset) == 24 &&
                  __builtin_offsetof(VfsRpc, size) == 32 &&
                  __builtin_offsetof(VfsRpc, status_op) == 40 &&
                  __builtin_offsetof(VfsRpc, status) == 42 &&
                  __builtin_offsetof(VfsRpc, rsvd2) == 44,
              "VfsRpc wire offsets are ABI");

/// @brief Per-op reply.status_op table: CAP_GET echoes the caller's
///        status_op (row index); every other replying op echoes req.op
///        (OPEN request carries status_op=0 → reply 10; CHANNEL_BIND
///        request 0 → reply 22). CHANNEL_SERVICE never replies.
constexpr uint16_t vfs_reply_status_op(uint8_t op,
                                       uint16_t req_status_op) noexcept {
    return op == static_cast<uint8_t>(VfsSrvOp::CAP_GET) ? req_status_op
                                                          : static_cast<uint16_t>(op);
}

/// @brief Per-open channel geometry (pinned literal 4 on both sides).
constexpr uint64_t kVfsMaxChannels = 4;
constexpr uint64_t kVfsChanWaitTicks = 1000;
constexpr uint64_t kVfsChanSize = 0x4000;       ///< 4 pages
constexpr uint64_t kVfsChanReqHdrOffset = 0x000; ///< SharedRingHeader (256 B)
constexpr uint64_t kVfsChanCplHdrOffset = 0x100; ///< SharedRingHeader (256 B)
constexpr uint64_t kVfsChanHdrOffset = 0x200;    ///< VfsChannelHeader (64 B)
constexpr uint64_t kVfsChanDataOffset = 0x1000;  ///< request/response data
constexpr uint64_t kVfsChanDataSize = 4096;
constexpr uint64_t kVfsChanReqDataOffset = 0x2000; ///< 128 × 32 B req ring
constexpr uint64_t kVfsChanCplDataOffset = 0x3000; ///< 128 × 32 B cpl ring
constexpr uint64_t kVfsChanRingCapacity = 4096;

/// @brief Shared per-open channel header at frame offset 0x200 (kernel
///        owned — PD reads, never writes). state is kernel-only:
///        0 = FREE/UNUSED, 1 = OPEN, 2 = REVOKED, 3 = CLOSING.
struct VfsChannelHeader {
    uint64_t magic;      ///< kVfsChannelMagic
    uint32_t version;    ///< kVfsChannelVersion
    uint32_t epoch;      ///< proxy epoch
    uint64_t pd_handle;  ///< OPEN reply PD handle (TMPFS open table)
    uint64_t file_size;  ///< current file size (PD updates)
    uint32_t mode;       ///< perms
    uint8_t backend;     ///< VfsBackend (REMOTE = TMPFS only)
    uint8_t state;       ///< 0 FREE, 1 OPEN, 2 REVOKED, 3 CLOSING
    uint16_t rsvd0;      ///< reserved (zero)
    uint32_t chan_gen;   ///< channel generation
    uint32_t seq_next;   ///< next request seq
    uint32_t pd_ack;     ///< PD diagnostic (ignored by kernel)
    uint32_t rsvd1;      ///< reserved (zero)
    uint64_t pad;        ///< padding to the 64 B slot end
};

constexpr uint64_t kVfsChannelMagic = 0x56464348414E4E31ULL;
constexpr uint32_t kVfsChannelVersion = 1;
constexpr uint8_t kVfsChanStateFree = 0;
constexpr uint8_t kVfsChanStateOpen = 1;
constexpr uint8_t kVfsChanStateRevoked = 2;
constexpr uint8_t kVfsChanStateClosing = 3;

static_assert(sizeof(VfsChannelHeader) == 64,
              "VfsChannelHeader must occupy the full 64 B slot");
static_assert(__builtin_offsetof(VfsChannelHeader, magic) == 0 &&
                  __builtin_offsetof(VfsChannelHeader, version) == 8 &&
                  __builtin_offsetof(VfsChannelHeader, epoch) == 12 &&
                  __builtin_offsetof(VfsChannelHeader, pd_handle) == 16 &&
                  __builtin_offsetof(VfsChannelHeader, file_size) == 24 &&
                  __builtin_offsetof(VfsChannelHeader, mode) == 32 &&
                  __builtin_offsetof(VfsChannelHeader, backend) == 36 &&
                  __builtin_offsetof(VfsChannelHeader, state) == 37 &&
                  __builtin_offsetof(VfsChannelHeader, rsvd0) == 38 &&
                  __builtin_offsetof(VfsChannelHeader, chan_gen) == 40 &&
                  __builtin_offsetof(VfsChannelHeader, seq_next) == 44 &&
                  __builtin_offsetof(VfsChannelHeader, pd_ack) == 48 &&
                  __builtin_offsetof(VfsChannelHeader, rsvd1) == 52,
              "VfsChannelHeader offsets are ABI");

/// @brief 32 B channel request element (kernel → PD via req ring).
struct VfsChanReq {
    uint32_t seq;    ///< request sequence
    uint8_t op;      ///< 1 = READ, 2 = WRITE
    uint8_t flags;   ///< 0
    uint16_t rsvd;   ///< reserved (zero)
    uint64_t offset; ///< file offset
    uint32_t len;    ///< byte length (≤ 4096)
    uint32_t rsvd2;  ///< reserved (zero)
    uint64_t rsvd3;  ///< reserved (zero)
};

constexpr uint8_t kVfsChanOpRead = 1;
constexpr uint8_t kVfsChanOpWrite = 2;

static_assert(sizeof(VfsChanReq) == 32, "VfsChanReq must stay 32 B");
static_assert(__builtin_offsetof(VfsChanReq, seq) == 0 &&
                  __builtin_offsetof(VfsChanReq, op) == 4 &&
                  __builtin_offsetof(VfsChanReq, flags) == 5 &&
                  __builtin_offsetof(VfsChanReq, rsvd) == 6 &&
                  __builtin_offsetof(VfsChanReq, offset) == 8 &&
                  __builtin_offsetof(VfsChanReq, len) == 16 &&
                  __builtin_offsetof(VfsChanReq, rsvd2) == 20 &&
                  __builtin_offsetof(VfsChanReq, rsvd3) == 24,
              "VfsChanReq offsets are ABI");

/// @brief 32 B channel completion element (PD → kernel via cpl ring).
struct VfsChanCpl {
    uint32_t seq;     ///< completed request sequence
    int16_t status;   ///< 0 or negated errno
    uint16_t flags;   ///< must be 0
    uint32_t len;     ///< bytes transferred
    uint32_t rsvd;    ///< reserved (zero)
    uint64_t file_size; ///< resulting file size
    uint64_t rsvd2;   ///< reserved (zero)
};

static_assert(sizeof(VfsChanCpl) == 32, "VfsChanCpl must stay 32 B");
static_assert(__builtin_offsetof(VfsChanCpl, seq) == 0 &&
                  __builtin_offsetof(VfsChanCpl, status) == 4 &&
                  __builtin_offsetof(VfsChanCpl, flags) == 6 &&
                  __builtin_offsetof(VfsChanCpl, len) == 8 &&
                  __builtin_offsetof(VfsChanCpl, rsvd) == 12 &&
                  __builtin_offsetof(VfsChanCpl, file_size) == 16 &&
                  __builtin_offsetof(VfsChanCpl, rsvd2) == 24,
              "VfsChanCpl offsets are ABI");

/// @brief Authenticated wake tag (64-bit): bits 63..48 magic 0xA5C3,
///        47..44 slot, 43..12 seq, 11..0 chan_gen low 12 bits.
constexpr uint64_t kVfsWakeMagic = 0xA5C3ULL;

constexpr uint64_t vfs_wake_tag(uint32_t slot, uint32_t seq,
                                uint32_t chan_gen) noexcept {
    return (kVfsWakeMagic << 48) |
           ((static_cast<uint64_t>(slot) & 0xFULL) << 44) |
           ((static_cast<uint64_t>(seq) & 0xFFFFFFFFULL) << 12) |
           (static_cast<uint64_t>(chan_gen) & 0xFFFULL);
}

constexpr bool vfs_wake_is_chan(uint64_t value) noexcept {
    return ((value >> 48) & 0xFFFFULL) == kVfsWakeMagic;
}

constexpr uint32_t vfs_wake_slot(uint64_t value) noexcept {
    return static_cast<uint32_t>((value >> 44) & 0xFULL);
}

constexpr uint32_t vfs_wake_seq(uint64_t value) noexcept {
    return static_cast<uint32_t>((value >> 12) & 0xFFFFFFFFULL);
}

constexpr uint32_t vfs_wake_gen(uint64_t value) noexcept {
    return static_cast<uint32_t>(value & 0xFFFULL);
}

/// @brief Route/channel counters (namespace/scope split, overhead gate).
struct VfsRouteStats {
    uint64_t opens;
    uint64_t opens_local;
    uint64_t opens_remote;
    uint64_t opens_create;
    uint64_t open_failures;
    uint64_t rollbacks;
    uint64_t stats;
    uint64_t readdirs;
    uint64_t mkdirs;
    uint64_t rmdirs;
    uint64_t unlinks;
    uint64_t reads;
    uint64_t writes;
    uint64_t lseeks;
    uint64_t fstats;
    uint64_t closes;
    uint64_t dup_shares;
    uint64_t auth_calls;
    uint64_t vfs_rpcs;
    uint64_t channel_waits;
    uint64_t notifies;
    uint64_t block_calls;
    uint64_t claim_busy;
    uint64_t invalid_args;
    uint64_t close_drops;
    uint64_t close_drain_sends;
};

struct VfsChanStats {
    uint64_t minted;
    uint64_t mint_failures;
    uint64_t binds;
    uint64_t bind_failures;
    uint64_t opens;
    uint64_t closes;
    uint64_t revoked;
    uint64_t reclaimed;
    uint64_t deferred_reclaims;
    uint64_t task_died;
    uint64_t wait_timeouts;
    uint64_t wait_errors;
    uint64_t wake_sends;
    uint64_t wake_send_failures;
    uint64_t pending_wakes;
    uint64_t service_calls;
    uint64_t notify_pulses;
    uint64_t ops_read;
    uint64_t ops_write;
    uint64_t stale_cpl_discards;
    uint64_t forged_pulses_dropped;
    uint64_t malformed_cpl;
    uint64_t future_cpl;
    uint64_t snapshot_resets;
    uint64_t pd_deaths;
    uint64_t rpc_claim_busy;
};

/// @brief PD identity cell (pid, task generation, epoch).
struct VfsSrvIdentity {
    uint64_t pid;
    uint32_t gen;
    uint32_t epoch;
};

/// @brief PD namespace resolution result (RESOLVE op).
struct VfsResolveResult {
    uint32_t object_ino;
    uint32_t parent_ino;
    uint64_t size;
    uint16_t mode;
    uint8_t backend;
    uint8_t rsvd;
};

/// @brief OPEN meta result (handle + verified object identity).
struct VfsOpenMeta {
    uint64_t handle;
    uint32_t object_ino;
    uint32_t perms;
    uint64_t size;
    uint8_t backend;
    uint8_t rsvd[3];
};

/// @brief STAT meta result.
struct VfsStatMeta {
    uint64_t size;
    uint32_t mode;
    uint32_t ino;
    uint8_t backend;
    uint8_t rsvd[3];
};

/// @brief Mutator result (CREATE/MKDIR/UNLINK/RMDIR).
struct VfsMutateResult {
    uint32_t ino;
    uint32_t observed_parent_ino;
};

/// @brief Record the PID of the vfs-srv daemon task.
void set_vfs_srv_pid(uint64_t pid);
/// @brief Get the recorded vfs-srv PID (0 when unset).
uint64_t get_vfs_srv_pid();
/// @brief True when the server task is live (present, not TERMINATED/REAPED)
///        and the recorded identity generation matches.
bool vfs_srv_alive();
/// @brief Proxy epoch (bumped on restart / snapshot reset / boot table).
uint32_t vfs_srv_epoch();
/// @brief Bump the epoch (skip 0) and purge tombstones (server restart path).
void vfs_srv_bump_epoch();
/// @brief Supervisor hook: record a restart (store pid, bump epoch, revoke).
void vfs_srv_on_restart(uint64_t pid);
/// @brief Teardown hook: latch a dead owner's id+generation (lock-free).
void vfs_srv_note_dead_owner(uint32_t owner_id, uint32_t owner_gen);
/// @brief Generic RPC: validate server, bounded wait, validated reply.
[[nodiscard]] bool vfs_srv_rpc(const VfsRpc &req, VfsRpc &reply);
/// @brief One-shot claim (staging/serialized control plane).
/// @return true with rc=0 on success, false with rc=-EAGAIN when busy.
[[nodiscard]] bool vfs_srv_claim_or_busy(int64_t &rc);
/// @brief Release the control-plane claim.
void vfs_srv_release_claim();

/// @brief One-shot corrupt-backend drill (INJECT_CORRUPT probe).
int64_t vfs_srv_fault_corrupt();

/// @brief Bind the server: CAP_GET rounds (index order) then BIND last.
bool vfs_srv_bind();

/// @brief Backend availability mask from the last bind (bit per VfsBackend).
uint8_t vfs_srv_backend_mask();
/// @brief True when the backend bit is set in the bound mask.
bool vfs_srv_backend_available(VfsBackend backend);

// ---- Legacy proxy entry points (parity / diagnostics, #47 step-b3) ----
int64_t vfs_srv_open(VfsBackend backend, const char *path, uint64_t flags,
                     uint64_t &handle);
int64_t vfs_srv_close(uint64_t handle);
int64_t vfs_srv_read(uint64_t handle, uint64_t offset, uint8_t *out,
                     uint64_t size);
int64_t vfs_srv_write(uint64_t handle, uint64_t offset, const uint8_t *in,
                      uint64_t size);
int64_t vfs_srv_stat(VfsBackend backend, const char *path,
                     uint64_t &st_size, uint64_t &st_mode);
int64_t vfs_srv_readdir(VfsBackend backend, const char *path,
                        uint64_t &next_ino, char *name_out);
int64_t vfs_srv_create(VfsBackend backend, const char *path, uint64_t mode);
int64_t vfs_srv_unlink(VfsBackend backend, const char *path);
bool vfs_srv_backend_status(VfsBackend backend, VfsBackendStatus &out);
int64_t vfs_srv_fault_backend(VfsBackend backend);

// ---- #517 Option C control-plane wrappers (claim-serialized) ----
/// @brief PD namespace resolve (canonical path ≤ 63 B).
int64_t vfs_srv_resolve(VfsBackend backend, const char *path,
                        VfsResolveResult &out);
/// @brief OPEN with metadata/preconditions (expected inos 0 = none).
int64_t vfs_srv_open_meta(VfsBackend backend, const char *path,
                          uint64_t flags, bool create,
                          uint32_t expected_parent_ino,
                          uint32_t expected_object_ino, VfsOpenMeta &out);
/// @brief STAT with ino equality precondition.
int64_t vfs_srv_stat_meta(VfsBackend backend, const char *path,
                          uint32_t expected_ino, VfsStatMeta &out);
/// @brief READDIR one entry (0 entry / 1 end).
int64_t vfs_srv_readdir_meta(VfsBackend backend, const char *path,
                             uint64_t &next_ino, char *name_out);
/// @brief MKDIR with parent/object preconditions.
int64_t vfs_srv_mkdir(VfsBackend backend, const char *path, uint32_t mode,
                      uint32_t expected_parent_ino,
                      uint32_t expected_object_ino,
                      VfsMutateResult &out);
/// @brief RMDIR with preconditions.
int64_t vfs_srv_rmdir(VfsBackend backend, const char *path,
                      uint32_t expected_parent_ino,
                      uint32_t expected_object_ino,
                      VfsMutateResult &out);
/// @brief UNLINK with preconditions.
int64_t vfs_srv_unlink_meta(VfsBackend backend, const char *path,
                            uint32_t expected_parent_ino,
                            uint32_t expected_object_ino,
                            VfsMutateResult &out);

/// @brief CHANNEL_BIND (gen in rsvd2, frame handle in size).
int64_t vfs_srv_channel_bind(uint32_t slot, uint64_t phys,
                             uint64_t frame_handle, uint32_t chan_gen);

/// @brief Task-context async close (NONBLOCK send, ring fallback, bounded).
int64_t vfs_srv_close_async_task(uint64_t pd_handle);
/// @brief Teardown enqueue-only close (no IPC, no blocking).
void vfs_srv_close_enqueue_teardown(uint64_t pd_handle);
/// @brief Drain the pending-close ring (called under the claim).
void vfs_srv_drain_pending_close();

/// @brief PD identity/death hooks (generation-checked).
void vfs_srv_record_pd_identity(uint64_t pid, uint32_t gen, uint32_t epoch);
void vfs_srv_on_pd_death(uint64_t pid, uint32_t gen);
/// @brief Snapshot save/restore of (pid, gen, epoch).
VfsSrvIdentity vfs_srv_capture_identity();
void vfs_srv_restore_identity(const VfsSrvIdentity &identity);
/// @brief Test isolation reset (channels/routes/close ring/counters).
void vfs_srv_snapshot_reset();
/// @brief Route stats (see vfs_route.hpp getter semantics).
VfsRouteStats vfs_srv_route_stats();
void vfs_srv_route_stats_reset();

/// @brief Test seam (issue #517 QE): ask the live PD to clear its staging
///        window (g_win_va=0) so window-gated ops reply -ENOSYS and the
///        CHANNEL_SERVICE path is exercised without dereferencing it.
///        The next vfs_srv_bind() (CAP_GET) remaps the window.
bool vfs_srv_test_drop_pd_window();

#endif // CONFIG_VFS_SRV

} // namespace kernel::vfs_srv
