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

/// @file vfs_types.hpp
/// @brief VFS/VFSD shared ABI types (issue #476 S4): VfsStat, Dirent,
///        OpenChannelDesc, VfsRpc and the per-open channel wire layout.
///        Published outside the legacy kernel/vfs headers so migrated
///        callers and the VFSD/block clients do not depend on kernel/vfs.

#include <types.hpp>
#include <kernel/nexios_config.h>
#include <assert.hpp>

namespace kernel {

namespace vfs_srv {
struct OpenDescRelease;
}

namespace vfs {

enum OpenFlags : uint16_t {
    O_RDONLY = 0,
    O_WRONLY = 1,
    O_RDWR = 2,
    O_NONBLOCK = 0x800,
    O_CREAT = 0x200,
    // Raw tty mode (issue #295): no CR->LF translation, serial bytes
    // only (no keyboard merge). For the GDB RSP transport, where any
    // byte mangling invalidates framing.
    O_RAWTTY = 0x1000,
};

enum SeekWhence : int8_t {
    SEEK_SET = 0,
    SEEK_CUR = 1,
    SEEK_END = 2,
};

enum class VfsSentinel : int8_t {
    INVALID_FD = -4,
};
constexpr int64_t VFS_INVALID = static_cast<int64_t>(VfsSentinel::INVALID_FD);

enum FileMode : uint16_t {
    S_IFREG = 0x8000,
    S_IFDIR = 0x4000,
    S_IFCHR = 0x2000,
};

struct VfsStat {
    uint64_t st_size; ///< File size in bytes.
    uint16_t st_mode; ///< File mode / type flags.
};

struct Dirent {
    char d_name[64]; ///< Entry name (null-terminated).
    uint64_t d_ino;  ///< Inode number.
};

#if CONFIG_VFS_SRV
/// @brief Static .bss PD open-description pool (issue #517 Option C):
///        1-based id, shared refcounted across dup/fork, fixed 128 max
///        with no heap/MemPool.
constexpr size_t OPEN_DESC_MAX = CONFIG_MAX_FDS * 4;

enum class OpenKind : uint8_t {
    NONE = 0,
    LOCAL = 1,
    REMOTE = 2,
};

struct OpenDescription {
    uint32_t refcount;  ///< fd refs + op temp refs
    uint32_t op_pin;    ///< active op temp refs
    uint32_t io_busy;   ///< exclusive op token (0 free / 1 busy)
    uint32_t owner_id;  ///< op owner task id
    uint32_t owner_gen; ///< op owner task generation
    uint32_t object_ino; ///< PD object inode
    uint32_t mode;      ///< perms
    uint32_t chan_slot; ///< channel slot 0..3
    uint32_t chan_gen;  ///< channel generation
    uint32_t pd_ino;    ///< PD handle high/ino metadata
    uint64_t file_size; ///< file size (updated from PD/cpl)
    uint64_t pd_handle; ///< PD open handle (0 = none)
    uint64_t offset;    ///< shared atomic file offset
    uint64_t flags;     ///< open flags
    char path[64];      ///< canonical path (≤ 63 B + NUL)
    uint8_t backend;    ///< VfsBackend value
    uint8_t kind;       ///< OpenKind
    uint8_t live;       ///< slot in use
    uint8_t rsvd;
};

using OpenDescRelease = vfs_srv::OpenDescRelease;

OpenDescription *open_desc_get(uint32_t open_id);
uint32_t open_desc_alloc(uint8_t kind, uint8_t backend, uint32_t object_ino,
                         uint64_t file_size, uint32_t mode, uint64_t flags,
                         uint64_t pd_handle, uint32_t chan_slot,
                         uint32_t chan_gen, const char *path);
bool open_desc_op_enter(uint32_t open_id, uint64_t id, uint32_t gen);
OpenDescRelease open_desc_op_exit(uint32_t open_id, uint64_t id,
                                  uint32_t gen);
OpenDescRelease open_desc_fd_unref(uint32_t open_id);
bool open_desc_task_died(uint64_t id, uint32_t gen, OpenDescRelease &out);
bool open_desc_has_ref(uint32_t open_id);
size_t open_desc_live_count();
void open_desc_snapshot_reset();
void open_desc_add_ref(uint32_t open_id);

#endif // CONFIG_VFS_SRV

} // namespace vfs

namespace vfsd {

static constexpr uint64_t VFS_OPEN = 100;
static constexpr uint64_t VFS_CLOSE = 101;
static constexpr uint64_t VFS_READ = 102;
static constexpr uint64_t VFS_WRITE = 103;
static constexpr uint64_t VFS_STAT = 104;
static constexpr uint64_t VFS_FSTAT = 105;
static constexpr uint64_t VFS_MOUNT = 106;
static constexpr uint64_t VFS_CHDIR = 107;
static constexpr uint64_t VFS_GETCWD = 108;
static constexpr uint64_t VFS_READDIR = 109;
static constexpr uint64_t VFS_MKDIR = 110;
static constexpr uint64_t VFS_UNLINK = 111;
static constexpr uint64_t VFS_RMDIR = 112;
// Issue #341: create-intent open. The kernel's sys_open O_CREAT branch is
// the ONLY caller that authorizes a not-yet-existing path; it uses this
// op (never VFS_OPEN) so the daemon can tell creation apart from plain
// open. Any future VFS_OPEN caller on a missing path must use this op.
static constexpr uint64_t VFS_OPEN_CREATE = 113;

struct Msg {
    uint64_t sender_id; ///< Task ID of the sender.
    uint64_t type;      ///< Request type (VFS_OPEN, VFS_READ, etc.).
    uint64_t arg0;      ///< First argument (varies by type).
    uint64_t arg1;      ///< Second argument (varies by type).
    char path[32];      ///< Path buffer for path-based requests.
};

struct Reply {
    int64_t result; ///< Return code (0 on success, negative on error).
    uint64_t data0; ///< Response data field 0.
    uint64_t data1; ///< Response data field 1.
    uint64_t data2; ///< Response data field 2.
    uint64_t data3; ///< Response data field 3.
};
} // namespace vfsd

namespace vfs_srv {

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

/// @brief VFSD control header (#476 S5-A), exact 64 B at kVfsHdrOffset.
///        Published by the kernel under claim before every send with a
///        release fence; the VFSD validates it on every VfsRpc op after
///        an acquire fence.  Mirrored byte-for-byte in userspace/vfsd.c.
constexpr uint64_t kVfsControlHeaderMagic = 0x56464354484C4431ULL;
constexpr uint32_t kVfsControlHeaderVersion = 1;
struct VfsControlHeader {
    uint64_t magic;
    uint32_t version;
    uint32_t vfs_epoch;
    uint64_t block_srv_pid;
    uint32_t block_srv_gen;
    uint32_t block_srv_epoch;
    uint32_t block_backend;
    uint32_t block_shared_pages;
    uint64_t block_shared_phys;
    uint64_t block_sectors;
    uint64_t ramdiskd_pid;
};
static_assert(sizeof(VfsControlHeader) == 64,
              "VfsControlHeader must be exactly 64 B");
static_assert(__builtin_offsetof(VfsControlHeader, magic) == 0, "hdr magic");
static_assert(__builtin_offsetof(VfsControlHeader, version) == 8,
              "hdr version");
static_assert(__builtin_offsetof(VfsControlHeader, vfs_epoch) == 12,
              "hdr vfs_epoch");
static_assert(__builtin_offsetof(VfsControlHeader, block_srv_pid) == 16,
              "hdr block_srv_pid");
static_assert(__builtin_offsetof(VfsControlHeader, block_srv_gen) == 24,
              "hdr block_srv_gen");
static_assert(__builtin_offsetof(VfsControlHeader, block_srv_epoch) == 28,
              "hdr block_srv_epoch");
static_assert(__builtin_offsetof(VfsControlHeader, block_backend) == 32,
              "hdr block_backend");
static_assert(__builtin_offsetof(VfsControlHeader, block_shared_pages) == 36,
              "hdr block_shared_pages");
static_assert(__builtin_offsetof(VfsControlHeader, block_shared_phys) == 40,
              "hdr block_shared_phys");
static_assert(__builtin_offsetof(VfsControlHeader, block_sectors) == 48,
              "hdr block_sectors");
static_assert(__builtin_offsetof(VfsControlHeader, ramdiskd_pid) == 56,
              "hdr ramdiskd_pid");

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
constexpr uint64_t kVfsMaxChannels = CONFIG_VFS_MAX_CHANNELS;
static_assert(kVfsMaxChannels >= 1 && kVfsMaxChannels <= 16,
              "VFS_MAX_CHANNELS must fit the 4-bit wake-tag slot field");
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

/// @brief Public per-open channel descriptor (S4 ABI view of the #517
///        kernel open-description record): channel cap/generation/epoch,
///        owner identity, shared offset/refcount and revoke generation.
struct OpenChannelDesc {
    uint64_t pd_handle = 0;   ///< VFSD open handle
    uint64_t file_size = 0;   ///< current file size
    uint64_t offset = 0;      ///< shared atomic file offset
    uint32_t object_ino = 0;  ///< PD object inode
    uint32_t mode = 0;        ///< permissions
    uint32_t chan_slot = 0;   ///< 0..VFS_MAX_CHANNELS-1
    uint32_t chan_gen = 0;    ///< channel generation
    uint32_t pd_ino = 0;      ///< PD handle high/ino metadata
    uint32_t epoch = 0;       ///< proxy epoch at open
    uint32_t owner_id = 0;    ///< channel owner task id
    uint32_t owner_gen = 0;   ///< channel owner task generation
    uint32_t revoke_gen = 0;  ///< revoke/generation counter
    uint8_t backend = 0;      ///< VfsBackend value
    uint8_t kind = 0;         ///< OpenKind value
    uint8_t state = 0;        ///< 0 free, 1 open, 2 revoked, 3 closing
    uint8_t live = 0;         ///< slot in use
    char path[64] = {};       ///< cached canonical path (VFSD owns policy)
};

/// @brief Release snapshot for async close/revoke (last-reference close).
struct OpenDescRelease {
    bool last = false;        ///< true when this was the final reference
    uint8_t kind = 0;         ///< OpenKind snapshot
    uint8_t backend = 0;      ///< backend snapshot
    uint32_t chan_slot = 0;   ///< channel slot snapshot
    uint32_t chan_gen = 0;    ///< channel generation snapshot
    uint64_t pd_handle = 0;   ///< PD open handle snapshot
    uint64_t offset = 0;      ///< shared offset snapshot
    uint64_t file_size = 0;   ///< file size snapshot
    uint32_t object_ino = 0;  ///< PD object inode snapshot
    uint32_t mode = 0;        ///< perms snapshot
    char path[64] = {};       ///< canonical path snapshot
};

} // namespace vfs_srv

namespace errors {

#define VFS_ERROR_CODES                                                        \
    X(OK, 0, "OK")                                                             \
    X(INVALID_FD, 1, "Invalid file descriptor")                                \
    X(FD_TABLE_FULL, 2, "File descriptor table full")                          \
    X(NOT_FOUND, 3, "Path or vnode not found")                                 \
    X(NOT_DIR, 4, "Not a directory")                                           \
    X(IS_DIR, 5, "Is a directory")                                             \
    X(EXISTS, 6, "File or directory already exists")                           \
    X(NOT_EMPTY, 7, "Directory not empty")                                     \
    X(NO_DEVICE, 8, "No such device or mount point")                           \
    X(NO_SPACE, 9, "No space left on device")                                  \
    X(PERMISSION, 10, "Permission denied")                                     \
    X(INVALID_ARGS, 11, "Invalid arguments")                                   \
    X(IO_ERROR, 12, "I/O error")                                               \
    X(NOT_SUPPORTED, 13, "Operation not supported")                            \
    X(MOUNT_POINT_BUSY, 14, "Mount point busy")                                \
    X(NO_SUCH_FS, 15, "Filesystem type not found")

// NOLINTNEXTLINE(performance-enum-size)
enum VfsError : uint64_t {
#define X(name, num, msg) VFS_ERR_##name = (num),
    VFS_ERROR_CODES
#undef X
};

/// @brief Return a human-readable string for a VFS error code.
template <> inline const char *error_string(VfsError e) {
    switch (e) {
#define X(name, num, msg)                                                      \
    case VFS_ERR_##name:                                                       \
        return msg;
        VFS_ERROR_CODES
#undef X
    }
    return "Unknown VFS error";
}

} // namespace kernel::errors
} // namespace kernel
