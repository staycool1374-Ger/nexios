#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
#include <string.h>
#include <syscall.h>
#include <ipc.h>
#include <sys/stat.h>

/*
 * Nexios RTOS — vfsd PD (issue #476 S4, authoritative; supersedes the
 * legacy userspace/vfsd.c daemon shadow and userspace/vfs-srv.c).
 *
 * Owns VFS namespace/backends/procfs/open/policy, per-open SPSC channels
 * (VFS_MAX_CHANNELS=16), bounded 48 B VfsRpc control, close/revoke/epoch
 * restart, initrd chunk caps (control cap index 0; initrd chunks index
 * 1..3 each <= 2 MiB), special-fd/stdio policy, and #470-#475 semantics.
 * Also answers the legacy VfsdMsg authorization ABI (100..113) for the
 * S4 compatibility accessor / pre-migration QE tests.
 *
 * Mirrored self-contained 48 B VfsRpc + 4-page channel ABI/layout with
 * static asserts; status_op global echo (CAP_GET-only override); path/
 * root per-backend semantics; REMOTE-only TMPFS CHANNEL_BIND; ordered
 * CHANNEL_SERVICE (empty wake is a no-op); op-scoped NO_REPLY; window
 * gate on ops 10..17,20,21,22,24 (never 23); epoch/bind-failure cleanup.
 */

#define MSG_DAEMON_READY 0xF0000001
#define MSG_TYPE_REPLY 0xF0000002

typedef enum {
    VFS_OP_BIND = 0,
    VFS_OP_INITRD = 1,
    VFS_OP_FAT32 = 2,
    VFS_OP_TMPFS = 3,
    VFS_OP_DEVFS = 4,
    VFS_OP_PIPE = 5,
    VFS_OP_RAMDISK = 6,
    VFS_OP_PROCFS_RENDER = 7,
    VFS_OP_INJECT_CORRUPT = 8,
    VFS_OP_CAP_GET = 9,
    VFS_OP_OPEN = 10,
    VFS_OP_CLOSE = 11,
    VFS_OP_READ = 12,
    VFS_OP_WRITE = 13,
    VFS_OP_STAT = 14,
    VFS_OP_READDIR = 15,
    VFS_OP_CREATE = 16,
    VFS_OP_UNLINK = 17,
    VFS_OP_BACKEND_STATUS = 18,
    VFS_OP_INJECT_BACKEND_FAULT = 19,
    VFS_OP_MKDIR = 20,
    VFS_OP_RMDIR = 21,
    VFS_OP_CHANNEL_BIND = 22,
    VFS_OP_CHANNEL_SERVICE = 23,
    VFS_OP_RESOLVE = 24,
    VFS_OP_TEST_WINDOW_DROP = 25,
} vfs_srv_op_t;

typedef enum {
    VFS_BACKEND_INITRD = 0,
    VFS_BACKEND_FAT32 = 1,
    VFS_BACKEND_TMPFS = 2,
    VFS_BACKEND_DEVFS = 3,
    VFS_BACKEND_PIPE = 4,
    VFS_BACKEND_RAMDISK = 5,
    VFS_BACKEND_PROCFS = 6,
} vfs_backend_t;

struct VfsRpc {
    uint8_t op;
    uint8_t flags;
    uint16_t rsvd;
    uint32_t epoch;
    uint32_t owner_id;
    uint32_t owner_gen;
    uint64_t ino;
    uint64_t offset;
    uint64_t size;
    uint16_t status_op;
    uint16_t status;
    uint32_t rsvd2;
};

#define VFS_FLAG_DEGRADED 0x01U
#define VFS_FLAG_OPEN_CREATE 0x40U
#define VFS_FLAG_NO_REPLY 0x80U

/* Shared-window layout (mirror kernel kVfs*Offset). */
#define VFS_REGION_PAGES 4
#define VFS_DATA_OFF 0x000
#define VFS_DATA_SIZE 0x3000
#define VFS_NAME_OFF 0x3000
#define VFS_MAX_NAME 64
#define VFS_HDR_OFF 0x3080
#define VFS_STATS_OFF 0x30C0

#define VFS_MAX_CAPS 8
#define VFS_MAX_CHANNELS 16
#define VFS_CHANNEL_SIZE 0x4000U

/* Channel frame layout (4 pages, mirror kernel constants). */
#define VFS_CH_REQ_HDR_OFF 0x000U
#define VFS_CH_CPL_HDR_OFF 0x100U
#define VFS_CH_HDR_OFF 0x200U
#define VFS_CH_DATA_OFF 0x1000U
#define VFS_CH_REQ_DATA_OFF 0x2000U
#define VFS_CH_CPL_DATA_OFF 0x3000U
#define VFS_CH_RING_CAP 4096U
#define VFS_CH_ELEM_SIZE 32U
#define VFS_CH_DATA_SIZE 4096U

/* Errno shapes (negated in status). */
#define VFS_ENOSYS 38
#define VFS_EINVAL 22
#define VFS_ENOENT 2
#define VFS_EIO 5
#define VFS_EAGAIN 11
#define VFS_EACCES 13
#define VFS_EBUSY 16
#define VFS_EEXIST 17
#define VFS_ENOTDIR 20
#define VFS_EISDIR 21
#define VFS_ENFILE 23
#define VFS_ENOSPC 28
#define VFS_EROFS 30
#define VFS_ENAMETOOLONG 36
#define VFS_ENOTEMPTY 39

struct VfsChannelHeader {
    uint64_t magic;
    uint32_t version;
    uint32_t epoch;
    uint64_t pd_handle;
    uint64_t file_size;
    uint32_t mode;
    uint8_t backend;
    uint8_t state;
    uint16_t rsvd0;
    uint32_t chan_gen;
    uint32_t seq_next;
    uint32_t pd_ack;
    uint32_t rsvd1;
    uint64_t pad;
};

struct VfsChanReq {
    uint32_t seq;
    uint8_t op;
    uint8_t flags;
    uint16_t rsvd;
    uint64_t offset;
    uint32_t len;
    uint32_t rsvd2;
    uint64_t rsvd3;
};

struct VfsChanCpl {
    uint32_t seq;
    int16_t status;
    uint16_t flags;
    uint32_t len;
    uint32_t rsvd;
    uint64_t file_size;
    uint64_t rsvd2;
};

struct VfsRingHeader {
    uint64_t magic;
    uint64_t version;
    uint64_t capacity;
    uint64_t element_size;
    uint64_t epoch;
    uint64_t pad0[3];
    uint64_t head;
    uint64_t pad1[7];
    uint64_t tail;
    uint64_t pad2[7];
    uint64_t drain_hold;
    uint64_t pad3[7];
};

typedef char vfs_assert_rpc_size[sizeof(struct VfsRpc) == 48 ? 1 : -1];
typedef char vfs_assert_rpc_op[offsetof(struct VfsRpc, op) == 0 ? 1 : -1];
typedef char vfs_assert_rpc_epoch[offsetof(struct VfsRpc, epoch) == 4 ? 1 : -1];
typedef char vfs_assert_rpc_ino[offsetof(struct VfsRpc, ino) == 16 ? 1 : -1];
typedef char vfs_assert_rpc_offset[offsetof(struct VfsRpc, offset) == 24 ? 1 : -1];
typedef char vfs_assert_rpc_sizeoff[offsetof(struct VfsRpc, size) == 32 ? 1 : -1];
typedef char vfs_assert_rpc_statusop[offsetof(struct VfsRpc, status_op) == 40 ? 1 : -1];
typedef char vfs_assert_rpc_rsvd2[offsetof(struct VfsRpc, rsvd2) == 44 ? 1 : -1];
typedef char vfs_assert_chanhdr_size[sizeof(struct VfsChannelHeader) == 64 ? 1 : -1];
typedef char vfs_assert_chanhdr_magic[offsetof(struct VfsChannelHeader, magic) == 0 ? 1 : -1];
typedef char vfs_assert_chanhdr_epoch[offsetof(struct VfsChannelHeader, epoch) == 12 ? 1 : -1];
typedef char vfs_assert_chanhdr_handle[offsetof(struct VfsChannelHeader, pd_handle) == 16 ? 1 : -1];
typedef char vfs_assert_chanhdr_filesize[offsetof(struct VfsChannelHeader, file_size) == 24 ? 1 : -1];
typedef char vfs_assert_chanhdr_gen[offsetof(struct VfsChannelHeader, chan_gen) == 40 ? 1 : -1];
typedef char vfs_assert_req_size[sizeof(struct VfsChanReq) == 32 ? 1 : -1];
typedef char vfs_assert_cpl_size[sizeof(struct VfsChanCpl) == 32 ? 1 : -1];
typedef char vfs_assert_ring_size[sizeof(struct VfsRingHeader) == 256 ? 1 : -1];
typedef char vfs_assert_ring_epoch[offsetof(struct VfsRingHeader, epoch) == 32 ? 1 : -1];
typedef char vfs_assert_ring_head[offsetof(struct VfsRingHeader, head) == 64 ? 1 : -1];
typedef char vfs_assert_ring_tail[offsetof(struct VfsRingHeader, tail) == 128 ? 1 : -1];
typedef char vfs_assert_ring_drain[offsetof(struct VfsRingHeader, drain_hold) == 192 ? 1 : -1];

#define VFS_CHANNEL_MAGIC 0x56464348414E4E31ULL
#define VFS_CHANNEL_VERSION 1U
#define VFS_CHAN_STATE_FREE 0U
#define VFS_CHAN_STATE_OPEN 1U
#define VFS_CHAN_STATE_REVOKED 2U
#define VFS_CHAN_STATE_CLOSING 3U
#define VFS_RING_MAGIC 0x4E455852494E47ULL
#define VFS_RING_VERSION 3U
#define VFS_WAKE_MAGIC 0xA5C3ULL

static uint16_t vfs_neg(unsigned v) {
    return (uint16_t)(uint16_t)(-(int)v);
}

/* Cap table + shared window. */
static struct {
    int mapped;
    unsigned kind;
    unsigned long handle;
    unsigned long phys;
    unsigned long size;
    unsigned long va;
} g_caps[VFS_MAX_CAPS];

static unsigned long g_win_va;
static unsigned long g_win_phys;
static uint32_t g_epoch;
static uint8_t g_backend_mask = 0x7F; /* all seven backends live */

/* One-shot fault drill per backend + PD-wide stats. */
static int g_fault_once[7];
static int g_corrupt_once;
static struct {
    uint64_t magic;
    uint32_t version;
    uint32_t ops;
    uint64_t bytes;
    uint32_t faults;
    uint32_t rsvd;
} g_stats;

#define VFS_STATS_MAGIC 0x5646535354415453ULL

static void stats_publish(void) {
    if (g_win_va == 0)
        return;
    volatile unsigned char *slot =
        (volatile unsigned char *)(g_win_va + VFS_STATS_OFF);
    slot[8] = 0;
    volatile uint32_t *m32 = (volatile uint32_t *)(slot + 8);
    m32[0] = 1; /* version */
    m32[1] = g_stats.ops;
    volatile uint64_t *m64b = (volatile uint64_t *)(slot + 16);
    m64b[0] = g_stats.bytes;
    m32[4] = g_stats.faults;
    m32[5] = 0;
    ((volatile uint64_t *)slot)[0] = VFS_STATS_MAGIC;
}

/* PD open-handle table (owned stores + validated image handles). */
#define VFS_MAX_OPEN 16
static struct {
    int used;
    uint32_t gen;
    uint8_t backend;
    uint8_t is_dir;
    uint64_t base; /* image locator or store slot */
    uint64_t size;
    uint64_t ino;
} g_open[VFS_MAX_OPEN];
static uint32_t g_open_gen;

/* TMPFS arena: 12 entries x 64 KiB (covers station-built ~50 KiB ring3
 * libc images and multi-file ELF staging; flat paths). */
#define VFS_TMPFS_ENTRIES 12
#define VFS_TMPFS_SIZE 65536
static struct {
    int used;
    int is_dir;
    char name[VFS_MAX_NAME];
    uint64_t size;
    uint32_t mode;
    unsigned char data[VFS_TMPFS_SIZE];
} g_tmpfs[VFS_TMPFS_ENTRIES];

/* PIPE rings: 4 x 1 KiB. */
#define VFS_PIPES 4
#define VFS_PIPE_SIZE 1024
static struct {
    int used;
    char name[VFS_MAX_NAME];
    unsigned head;
    unsigned count;
    unsigned char data[VFS_PIPE_SIZE];
} g_pipes[VFS_PIPES];

/* DEVFS static nodes (metadata-only, D3). */
static const struct {
    const char *name;
    uint32_t mode;
} g_devfs[] = {
    {"null", 0666},
    {"zero", 0666},
    {"tty", 0600},
    {"serial", 0600},
};

/* PROCFS shared index table (must match kernel kProcFiles). */
static const char *g_proc_files[] = {"meminfo", "stat"};

/* Cpio index record (kernel-staged, PD-parsed). */
struct vfs_cpio_idx {
    char name[48];
    uint32_t data_off;
    uint32_t size;
    uint32_t mode;
};

/* Ramdisk dir entry (kernel-staged blocks 0..10, PD-parsed). */
struct vfs_rd_entry {
    char name[64];
    uint64_t size;
    uint64_t start_block;
    uint64_t block_count;
    uint32_t crc32;
    uint32_t flags;
};

#define RDSB_MAGIC 0x52445331464C4154ULL
#define RDSB_VERSION 2
#define RD_ENTRY_VALID 1U

/* Per-open channel table (REMOTE TMPFS ring bindings). */
static struct {
    int used;
    uint32_t gen;
    uint32_t epoch;
    unsigned long va;
    unsigned long phys;
    uint64_t pd_handle;
} g_chan[VFS_MAX_CHANNELS];

static unsigned char *win_data(void) {
    if (g_win_va == 0)
        return (unsigned char *)0;
    return (unsigned char *)(g_win_va + VFS_DATA_OFF);
}

static char *win_name(void) {
    if (g_win_va == 0)
        return (char *)0;
    return (char *)(g_win_va + VFS_NAME_OFF);
}

static int fault_gate(unsigned backend) {
    if (backend < 7 && g_fault_once[backend]) {
        g_fault_once[backend] = 0;
        g_stats.faults++;
        stats_publish();
        return -VFS_EIO;
    }
    return 0;
}

static int alloc_handle(unsigned backend, uint64_t base, uint64_t size,
                        uint64_t ino, int is_dir) {
    for (int i = 0; i < VFS_MAX_OPEN; ++i) {
        if (!g_open[i].used) {
            g_open[i].used = 1;
            g_open[i].gen = ++g_open_gen;
            g_open[i].backend = (uint8_t)backend;
            g_open[i].base = base;
            g_open[i].size = size;
            g_open[i].ino = ino;
            g_open[i].is_dir = (uint8_t)(is_dir != 0);
            return i;
        }
    }
    return -1;
}

static int find_handle(uint64_t packed, unsigned *backend, uint64_t *base,
                       uint64_t *size, int *is_dir, uint64_t *ino) {
    unsigned b = (unsigned)(packed >> 56);
    uint64_t lo = packed & 0x00FFFFFFFFFFFFFFULL;
    *backend = b > 6 ? 7 : b;
    *base = lo;
    *size = 0;
    if (is_dir != 0)
        *is_dir = 0;
    if (ino != 0)
        *ino = 0;
    if (b > 6)
        return -1;
    if (b == VFS_BACKEND_TMPFS || b == VFS_BACKEND_PIPE) {
        if (lo >= (uint64_t)VFS_MAX_OPEN || !g_open[lo].used ||
            g_open[lo].backend != b)
            return -1;
        *backend = b;
        *base = g_open[lo].base;
        *size = g_open[lo].size;
        if (is_dir != 0)
            *is_dir = g_open[lo].is_dir;
        if (ino != 0)
            *ino = g_open[lo].ino;
        return (int)lo;
    }
    return -2;
}

/* ---- path / namespace helpers ---- */

static const char *skip_lead(const char *p) {
    for (;;) {
        if (p[0] == '/') {
            ++p;
            continue;
        }
        if (p[0] == '.' && p[1] == '/') {
            p += 2;
            continue;
        }
        return p;
    }
}

static int match_name(const char *a, const char *b) {
    while (*a && *b && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static int match_path(const char *indexed, const char *req) {
    return match_name(skip_lead(indexed), skip_lead(req));
}

static int copy_cstr(char *dst, size_t cap, const char *src) {
    size_t i = 0;
    while (src[i] != '\0') {
        if (i + 1 >= cap)
            return -1;
        dst[i] = src[i];
        ++i;
    }
    dst[i] = '\0';
    return 0;
}

static const char *backend_prefix(unsigned backend) {
    switch (backend) {
    case VFS_BACKEND_FAT32:
        return "mnt";
    case VFS_BACKEND_TMPFS:
        return "tmp";
    case VFS_BACKEND_DEVFS:
        return "dev";
    case VFS_BACKEND_PIPE:
        return "pipe";
    case VFS_BACKEND_RAMDISK:
        return "mnt/ramdisk";
    case VFS_BACKEND_PROCFS:
        return "proc";
    default:
        return "";
    }
}

/* Normalise a request path to a backend-relative path (no leading '/'). */
static int normalize_rel(unsigned backend, const char *path, char *rel,
                         size_t rel_cap) {
    if (path == 0)
        return -VFS_EINVAL;
    const char *p = skip_lead(path);
    char stripped[128];
    if (copy_cstr(stripped, sizeof(stripped), p) != 0)
        return -VFS_ENAMETOOLONG;
    p = stripped;
    /* Backend root prefix stripping (component-bounded). */
    const char *prefix = backend_prefix(backend);
    size_t plen = strlen(prefix);
    if (plen > 0 && strncmp(p, prefix, plen) == 0 &&
        (p[plen] == '\0' || p[plen] == '/')) {
        p += plen;
        while (*p == '/')
            ++p;
    } else if (backend == VFS_BACKEND_FAT32 && strncmp(p, "mnt/", 4) == 0) {
        p += 4;
    }
    size_t len = strlen(p);
    while (len > 0 && p[len - 1] == '/')
        --len;
    if (len >= rel_cap)
        return -VFS_ENAMETOOLONG;
    for (size_t i = 0; i < len; ++i)
        rel[i] = p[i];
    rel[len] = '\0';
    return 0;
}

static uint32_t root_ino(unsigned backend) {
    switch (backend) {
    case VFS_BACKEND_FAT32:
        return 2;
    case VFS_BACKEND_RAMDISK:
        return 3;
    case VFS_BACKEND_PROCFS:
        return 4;
    case VFS_BACKEND_DEVFS:
        return 5;
    case VFS_BACKEND_TMPFS:
        return 6;
    case VFS_BACKEND_PIPE:
        return 7;
    default:
        return 1;
    }
}

static uint32_t root_parent_ino(unsigned backend) {
    if (backend == VFS_BACKEND_RAMDISK)
        return 2;
    return 1;
}

struct vfs_resolved {
    uint32_t ino;
    uint32_t parent_ino;
    uint64_t size;
    uint32_t perms;
    uint32_t type_bits;
    uint32_t mode_type;
    uint64_t locator;
    int slot;
    int is_dir;
};

/* ---- #476 S5-A VFSD LOCAL backend support --------------------------- */

/* Control header mirror (exact 64 B at VFS_HDR_OFF). */
#define VFS_CTRL_MAGIC 0x56464354484C4431ULL
#define VFS_CTRL_VERSION 1U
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
typedef char vfs_assert_ctrl_size[sizeof(struct VfsControlHeader) == 64 ? 1 : -1];
typedef char vfs_assert_ctrl_magic[offsetof(struct VfsControlHeader, magic) == 0 ? 1 : -1];
typedef char vfs_assert_ctrl_ver[offsetof(struct VfsControlHeader, version) == 8 ? 1 : -1];
typedef char vfs_assert_ctrl_vfs[offsetof(struct VfsControlHeader, vfs_epoch) == 12 ? 1 : -1];
typedef char vfs_assert_ctrl_bpid[offsetof(struct VfsControlHeader, block_srv_pid) == 16 ? 1 : -1];
typedef char vfs_assert_ctrl_bgen[offsetof(struct VfsControlHeader, block_srv_gen) == 24 ? 1 : -1];
typedef char vfs_assert_ctrl_bep[offsetof(struct VfsControlHeader, block_srv_epoch) == 28 ? 1 : -1];
typedef char vfs_assert_ctrl_bb[offsetof(struct VfsControlHeader, block_backend) == 32 ? 1 : -1];
typedef char vfs_assert_ctrl_bpages[offsetof(struct VfsControlHeader, block_shared_pages) == 36 ? 1 : -1];
typedef char vfs_assert_ctrl_bphys[offsetof(struct VfsControlHeader, block_shared_phys) == 40 ? 1 : -1];
typedef char vfs_assert_ctrl_bsect[offsetof(struct VfsControlHeader, block_sectors) == 48 ? 1 : -1];
typedef char vfs_assert_ctrl_rpid[offsetof(struct VfsControlHeader, ramdiskd_pid) == 56 ? 1 : -1];

#define VFS_INITRD_CHUNK_SIZE 0x200000ULL
#define VFS_INITRD_MAX_CHUNKS 3
#define VFS_INITRD_MAX_ENTRIES 128
#define VFS_INITRD_MAX_BYTES (3ULL * VFS_INITRD_CHUNK_SIZE)

/* Block-srv wire mirror (48 B BlockRpc; BlockRpc selected READ_BLOCK). */
#define BLK_OP_READ_BLOCK 2
#define BLK_CAP_FRAME 4
#define BLK_CAP_DMA_REGION 6
#define BLK_BACKEND_NONE 0
#define BLK_DATA_OFF 0x1000UL
#define BLK_REGION_PAGES 4
#define BLK_SECTOR 512UL
struct BlockRpc {
    uint8_t op;
    uint8_t flags;
    uint16_t rsvd;
    uint32_t epoch;
    uint32_t owner_id;
    uint32_t owner_gen;
    uint64_t lba;
    uint64_t arg;
    uint32_t handle;
    uint16_t status_op;
    uint16_t status;
    uint64_t aux;
};
typedef char vfs_assert_blockrpc[sizeof(struct BlockRpc) == 48 ? 1 : -1];

/* Ramdisk wire mirror (56 B request / 40 B reply). */
#define RAMDISK_READ_BLOCK 400
#define RAMDISK_BLOCK_SIZE 512UL
#define RAMDISK_CHUNK_DATA 32UL
#define RAMDISK_CHUNKS_PER_BLOCK 16UL
#define RAMDISK_BLOCKS 32768ULL
#define RAMDISK_OK 0
#define RAMDISK_ERR_RANGE -1
#define RAMDISK_ERR_NOGRANT -2
#define RAMDISK_ERR_NOMEM -3
#define RAMDISK_ERR_UNKNOWN_OP -4
struct RamdiskdMsg {
    uint64_t sender_pid;
    uint64_t block_no;
    uint64_t chunk_idx;
    char data[RAMDISK_CHUNK_DATA];
};
struct RamdiskdReply {
    int64_t result;
    char data[RAMDISK_CHUNK_DATA];
};
typedef char vfs_assert_rdmsg[sizeof(struct RamdiskdMsg) == 56 ? 1 : -1];
typedef char vfs_assert_rdrep[sizeof(struct RamdiskdReply) == 40 ? 1 : -1];

#define VFS_PEER_REPLY_TYPE 0xF0000002U
#define VFS_PEER_TIMEOUT_TICKS 1000UL
#define VFS_PEER_INBOX_CAP 8

struct VfsPendingMsg {
    int used;
    int type;
    unsigned char data[64];
};
static struct VfsPendingMsg g_pending[VFS_PEER_INBOX_CAP];
static unsigned g_pending_count = 0;
static unsigned g_pending_head = 0;
static unsigned g_pending_tail = 0;

static int pending_push(int type, const unsigned char *buf, unsigned len) {
    if (g_pending_count >= VFS_PEER_INBOX_CAP)
        return 0;
    struct VfsPendingMsg *p = &g_pending[g_pending_tail];
    p->used = 1;
    p->type = type;
    memset(p->data, 0, sizeof(p->data));
    unsigned n = len > sizeof(p->data) ? sizeof(p->data) : len;
    memcpy(p->data, buf, n);
    g_pending_tail = (g_pending_tail + 1) % VFS_PEER_INBOX_CAP;
    ++g_pending_count;
    return 1;
}

static int pending_pop(int *type, unsigned char *buf) {
    if (g_pending_count == 0)
        return 0;
    struct VfsPendingMsg *p = &g_pending[g_pending_head];
    if (!p->used)
        return 0;
    *type = p->type;
    memcpy(buf, p->data, sizeof(p->data));
    p->used = 0;
    g_pending_head = (g_pending_head + 1) % VFS_PEER_INBOX_CAP;
    --g_pending_count;
    return 1;
}

static void pending_reset(void) {
    memset(g_pending, 0, sizeof(g_pending));
    g_pending_count = 0;
    g_pending_head = 0;
    g_pending_tail = 0;
}

static struct VfsControlHeader *win_hdr(void) {
    if (g_win_va == 0)
        return (struct VfsControlHeader *)0;
    return (struct VfsControlHeader *)(g_win_va + VFS_HDR_OFF);
}

/* ---- INITRD cpio-newc index over mapped chunks (PD-owned) ---- */
struct vfs_cpio_entry {
    char name[64];
    uint32_t data_off;
    uint32_t size;
    uint32_t mode;
};
static struct vfs_cpio_entry g_cpio[VFS_INITRD_MAX_ENTRIES];
static int g_cpio_count = 0;
static int g_cpio_valid = 0;
static uint32_t g_cpio_epoch = 0;

static unsigned long g_initrd_va[VFS_INITRD_MAX_CHUNKS];
static unsigned long g_initrd_size[VFS_INITRD_MAX_CHUNKS];
static int g_initrd_mapped[VFS_INITRD_MAX_CHUNKS];

static void initrd_clear(void) {
    memset(g_cpio, 0, sizeof(g_cpio));
    g_cpio_count = 0;
    g_cpio_valid = 0;
    g_cpio_epoch = 0;
}

static uint64_t initrd_total(void) {
    uint64_t total = 0;
    for (unsigned i = 0; i < VFS_INITRD_MAX_CHUNKS; ++i) {
        if (g_initrd_mapped[i])
            total += (uint64_t)g_initrd_size[i];
    }
    return total;
}

static int initrd_copy(uint64_t off, unsigned char *dst, uint64_t len) {
    uint64_t pos = off;
    uint64_t done = 0;
    while (done < len) {
        uint64_t idx = pos / VFS_INITRD_CHUNK_SIZE;
        uint64_t in = pos % VFS_INITRD_CHUNK_SIZE;
        if (idx >= VFS_INITRD_MAX_CHUNKS || !g_initrd_mapped[idx])
            return -VFS_EIO;
        uint64_t sz = (uint64_t)g_initrd_size[idx];
        if (in >= sz)
            return -VFS_EIO;
        uint64_t take = sz - in;
        if (take > len - done)
            take = len - done;
        memcpy(dst + done,
               (const unsigned char *)(g_initrd_va[idx] + in),
               (size_t)take);
        done += take;
        pos += take;
    }
    return 0;
}

static int initrd_hex8(uint64_t off, uint32_t *out) {
    unsigned char b[8];
    if (initrd_copy(off, b, 8) != 0)
        return -VFS_EIO;
    uint32_t v = 0;
    for (unsigned i = 0; i < 8; ++i) {
        unsigned c = b[i];
        unsigned d;
        if (c >= '0' && c <= '9')
            d = c - '0';
        else if (c >= 'a' && c <= 'f')
            d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F')
            d = c - 'A' + 10;
        else
            return -VFS_EIO;
        v = (v << 4) | d;
    }
    *out = v;
    return 0;
}

static int initrd_parse(void) {
    if (g_cpio_valid && g_cpio_epoch == g_epoch)
        return 0;
    initrd_clear();
    uint64_t total = initrd_total();
    if (total == 0 || total > VFS_INITRD_MAX_BYTES)
        return -VFS_EIO;
    uint64_t off = 0;
    unsigned count = 0;
    int saw_trailer = 0;
    while (off + 110 <= total) {
        unsigned char magic[6];
        if (initrd_copy(off, magic, 6) != 0 ||
            magic[0] != '0' || magic[1] != '7' || magic[2] != '0' ||
            magic[3] != '7' || magic[4] != '0' || magic[5] != '1')
            return -VFS_EIO;
        uint32_t mode = 0, filesize = 0, namesize = 0;
        if (initrd_hex8(off + 6 + 8, &mode) != 0 ||
            initrd_hex8(off + 6 + 6 * 8, &filesize) != 0 ||
            initrd_hex8(off + 6 + 11 * 8, &namesize) != 0)
            return -VFS_EIO;
        if (namesize == 0 || namesize > 63 || off + 110 + namesize > total)
            return -VFS_EIO;
        char name[64];
        memset(name, 0, sizeof(name));
        if (initrd_copy(off + 110, (unsigned char *)name, namesize) != 0)
            return -VFS_EIO;
        uint64_t data_off = (off + 110 + namesize + 3) & ~3ULL;
        if (data_off > total || filesize > total - data_off)
            return -VFS_EIO;
        int is_trailer = 1;
        static const char kTr[10] = {'T','R','A','I','L','E','R','!','!','!'};
        for (unsigned i = 0; i < 10; ++i) {
            if (name[i] != kTr[i]) {
                is_trailer = 0;
                break;
            }
        }
        if (is_trailer) {
            saw_trailer = 1;
            break;
        }
        if (count >= VFS_INITRD_MAX_ENTRIES)
            return -VFS_EIO;
        memcpy(g_cpio[count].name, name, sizeof(g_cpio[count].name));
        g_cpio[count].data_off = (uint32_t)data_off;
        g_cpio[count].size = filesize;
        g_cpio[count].mode = mode;
        ++count;
        off = (data_off + filesize + 3) & ~3ULL;
        if (off >= total)
            break;
    }
    if (!saw_trailer)
        return -VFS_EIO;
    g_cpio_count = (int)count;
    g_cpio_valid = 1;
    g_cpio_epoch = g_epoch;
    return 0;
}

/* ---- peer RPC (bounded ipc_send + ipc_recv_timeout(1000)) ---- */
static int vfsd_peer_rpc(uint64_t dest, uint32_t req_type,
                         const void *req, unsigned req_len,
                         void *reply, unsigned reply_len,
                         uint32_t expected_reply_type) {
    if (dest == 0 || req == 0 || req_len > 64 || reply == 0 ||
        reply_len > 64)
        return -VFS_EIO;
    if (ipc_send(dest, req_type, req, req_len, 0) != 0)
        return -VFS_EIO;
    for (int guard = 0; guard < VFS_PEER_INBOX_CAP + 1; ++guard) {
        unsigned char rbuf[64];
        memset(rbuf, 0, sizeof(rbuf));
        int rc = ipc_recv_timeout(rbuf, 64, VFS_PEER_TIMEOUT_TICKS);
        if (rc == -1)
            return -VFS_EIO;
        if ((uint32_t)rc == expected_reply_type) {
            memcpy(reply, rbuf, reply_len);
            return 0;
        }
        if (!pending_push(rc, rbuf, sizeof(rbuf)))
            return -VFS_EIO;
    }
    return -VFS_EIO;
}

/* ---- Block shared window / FAT32 read-only cache ---- */
static const volatile unsigned char *g_block_win_va;
static unsigned long g_block_win_phys;
static unsigned long g_block_win_size;
static uint32_t g_block_seq = 0;

static int g_header_seen = 0;
static uint64_t g_header_pid = 0;
static uint32_t g_header_gen = 0;
static uint32_t g_header_epoch = 0;

struct vfs_fat_entry {
    char name[16];
    uint32_t cluster;
    uint32_t size;
    uint8_t attr;
    uint8_t is_dir;
};
static struct vfs_fat_entry g_fat_root[64];
static int g_fat_root_count = 0;
static int g_fat_valid = 0;
static uint32_t g_fat_epoch = 0;
static uint64_t g_fat_part_lba = 0;
static uint64_t g_fat_total_sectors = 0;
static uint32_t g_fat_spc = 0;
static uint32_t g_fat_reserved = 0;
static uint32_t g_fat_num_fats = 0;
static uint32_t g_fat_fat_size = 0;
static uint32_t g_fat_root_cluster = 0;
static uint64_t g_fat_fat_start = 0;
static uint64_t g_fat_data_start = 0;
static uint32_t g_fat_cluster_bytes = 0;
static uint32_t g_fat_max_cluster = 0;

struct vfs_fat_handle {
    int used;
    uint64_t handle;
    uint64_t block_pid;
    uint32_t block_gen;
    uint32_t block_epoch;
};
static struct vfs_fat_handle g_fat_handles[16];

static void fat32_clear_handles(void) {
    memset(g_fat_handles, 0, sizeof(g_fat_handles));
}

static void fat32_clear_cache(void) {
    g_fat_valid = 0;
    g_fat_epoch = 0;
    g_fat_root_count = 0;
    memset(g_fat_root, 0, sizeof(g_fat_root));
    fat32_clear_handles();
}

static void note_header_identity(struct VfsControlHeader *h) {
    if (h == 0)
        return;
    int changed = !g_header_seen || g_header_pid != h->block_srv_pid ||
                  g_header_gen != h->block_srv_gen ||
                  g_header_epoch != h->block_srv_epoch;
    if (changed) {
        g_header_seen = 1;
        g_header_pid = h->block_srv_pid;
        g_header_gen = h->block_srv_gen;
        g_header_epoch = h->block_srv_epoch;
        fat32_clear_cache();
    }
}

static int header_valid(uint32_t epoch) {
    struct VfsControlHeader *h = win_hdr();
    if (h == 0)
        return 0;
    if (h->magic != VFS_CTRL_MAGIC || h->version != VFS_CTRL_VERSION ||
        h->vfs_epoch != epoch)
        return 0;
    note_header_identity(h);
    return 1;
}

static int fat32_live(struct VfsControlHeader *h) {
    if (h == 0 || g_block_win_va == 0)
        return 0;
    if (h->block_srv_pid == 0 || h->block_srv_gen == 0)
        return 0;
    if (h->block_backend == BLK_BACKEND_NONE || h->block_sectors == 0)
        return 0;
    if (h->block_shared_phys == 0 ||
        h->block_shared_pages != BLK_REGION_PAGES)
        return 0;
    return 1;
}

static int ramdisk_live(struct VfsControlHeader *h) {
    return h != 0 && h->ramdiskd_pid != 0;
}

/* ---- RAMDISK cache / wire ---- */
static unsigned char g_rd_blocks[11][RAMDISK_BLOCK_SIZE];
static uint64_t g_rd_pid = 0;
static uint32_t g_rd_epoch = 0;
static int g_rd_valid = 0;

static void ramdisk_clear_cache(void) {
    g_rd_valid = 0;
    g_rd_pid = 0;
    g_rd_epoch = 0;
    memset(g_rd_blocks, 0, sizeof(g_rd_blocks));
}

static int ramdisk_read_block(uint64_t block_no, unsigned char *out) {
    struct VfsControlHeader *h = win_hdr();
    if (h == 0 || h->ramdiskd_pid == 0)
        return -VFS_ENOSYS;
    if (block_no >= RAMDISK_BLOCKS)
        return -VFS_EINVAL;
    unsigned char blk[RAMDISK_BLOCK_SIZE];
    memset(blk, 0, sizeof(blk));
    for (unsigned c = 0; c < RAMDISK_CHUNKS_PER_BLOCK; ++c) {
        struct RamdiskdMsg req;
        memset(&req, 0, sizeof(req));
        req.sender_pid = (uint64_t)getpid();
        req.block_no = block_no;
        req.chunk_idx = c;
        unsigned char repbuf[56];
        memset(repbuf, 0, sizeof(repbuf));
        int rc = vfsd_peer_rpc(h->ramdiskd_pid, RAMDISK_READ_BLOCK,
                               &req, sizeof(req), repbuf, sizeof(repbuf),
                               0U);
        if (rc != 0)
            return -VFS_EIO;
        struct RamdiskdReply *rep = (struct RamdiskdReply *)repbuf;
        if (rep->result == RAMDISK_ERR_RANGE)
            return -VFS_EINVAL;
        if (rep->result != RAMDISK_OK)
            return -VFS_EIO;
        memcpy(blk + c * RAMDISK_CHUNK_DATA, rep->data,
               RAMDISK_CHUNK_DATA);
    }
    memcpy(out, blk, sizeof(blk));
    return 0;
}

static int ramdisk_ensure_cache(void) {
    struct VfsControlHeader *h = win_hdr();
    if (!ramdisk_live(h))
        return -VFS_ENOSYS;
    if (g_rd_valid && g_rd_pid == h->ramdiskd_pid &&
        g_rd_epoch == g_epoch)
        return 0;
    ramdisk_clear_cache();
    for (unsigned b = 0; b <= 10; ++b) {
        int rc = ramdisk_read_block(b, g_rd_blocks[b]);
        if (rc != 0) {
            ramdisk_clear_cache();
            return rc;
        }
    }
    g_rd_valid = 1;
    g_rd_pid = h->ramdiskd_pid;
    g_rd_epoch = g_epoch;
    return 0;
}

static int fat32_read_sector(uint64_t lba, unsigned char *out) {
    struct VfsControlHeader *h = win_hdr();
    if (!fat32_live(h))
        return -VFS_EIO;
    if (lba >= h->block_sectors)
        return -VFS_EINVAL;
    struct BlockRpc req;
    memset(&req, 0, sizeof(req));
    req.op = BLK_OP_READ_BLOCK;
    req.epoch = h->block_srv_epoch;
    req.owner_id = (uint32_t)getpid();
    req.owner_gen = 0;
    req.lba = lba;
    req.arg = ++g_block_seq;
    struct BlockRpc rep;
    memset(&rep, 0, sizeof(rep));
    int rc = vfsd_peer_rpc(h->block_srv_pid, BLK_OP_READ_BLOCK,
                           &req, sizeof(req), &rep, sizeof(rep),
                           VFS_PEER_REPLY_TYPE);
    if (rc != 0)
        return -VFS_EIO;
    if (rep.op != req.op || rep.epoch != req.epoch ||
        rep.owner_id != req.owner_id || rep.owner_gen != 0 ||
        rep.arg != req.arg || rep.status_op != req.op ||
        (int16_t)rep.status != 0)
        return -VFS_EIO;
    if (g_block_win_va == 0)
        return -VFS_EIO;
    for (unsigned i = 0; i < 512; ++i)
        out[i] = (unsigned char)g_block_win_va[i];
    return 0;
}

static uint32_t rd_le32(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint16_t rd_le16(const unsigned char *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static int fat32_next_cluster(uint32_t cluster, uint32_t *next) {
    uint64_t off = (uint64_t)cluster * 4ULL;
    uint64_t lba = g_fat_fat_start + off / 512ULL;
    uint32_t in_sec = (uint32_t)(off % 512ULL);
    unsigned char sec[512];
    int rc = fat32_read_sector(lba, sec);
    if (rc != 0)
        return rc;
    *next = rd_le32(sec + in_sec) & 0x0FFFFFFFU;
    return 0;
}

static int fat32_build_root(void) {
    if (g_fat_valid && g_fat_epoch == g_epoch)
        return 0;
    fat32_clear_cache();
    struct VfsControlHeader *h = win_hdr();
    if (!fat32_live(h))
        return -VFS_EIO;
    unsigned char sec[512];
    int rc = fat32_read_sector(0, sec);
    if (rc != 0)
        return rc;
    uint64_t part_lba = 0;
    int bpb_here = (sec[510] == 0x55 && sec[511] == 0xAA &&
                    rd_le16(sec + 11) == 512 &&
                    sec[13] != 0 && rd_le16(sec + 14) != 0 &&
                    sec[16] != 0 && rd_le32(sec + 36) != 0);
    if (!bpb_here) {
        int found = 0;
        for (unsigned i = 0; i < 4; ++i) {
            const unsigned char *e = sec + 446 + i * 16;
            unsigned type = e[4];
            uint32_t start = rd_le32(e + 8);
            uint32_t count = rd_le32(e + 12);
            if ((type == 0x0B || type == 0x0C) && start != 0 &&
                count != 0 && (uint64_t)start < h->block_sectors) {
                part_lba = start;
                found = 1;
                break;
            }
        }
        if (!found)
            return -VFS_EIO;
        rc = fat32_read_sector(part_lba, sec);
        if (rc != 0)
            return rc;
    }
    if (sec[510] != 0x55 || sec[511] != 0xAA)
        return -VFS_EIO;
    uint32_t bps = rd_le16(sec + 11);
    uint32_t spc = sec[13];
    uint32_t reserved = rd_le16(sec + 14);
    uint32_t nfats = sec[16];
    uint32_t root_entries = rd_le16(sec + 17);
    uint64_t total = rd_le32(sec + 32);
    uint32_t fatsz = rd_le32(sec + 36);
    uint32_t rootclus = rd_le32(sec + 44);
    if (bps != 512 || spc == 0 || spc > 128 || (spc & (spc - 1)) != 0)
        return -VFS_EIO;
    if (reserved == 0 || nfats == 0 || nfats > 2 || root_entries != 0 ||
        total == 0 || fatsz == 0 || rootclus < 2)
        return -VFS_EIO;
    if (total > h->block_sectors || part_lba + total > h->block_sectors)
        return -VFS_EIO;
    uint64_t fat_start = part_lba + reserved;
    uint64_t data_start = fat_start + (uint64_t)nfats * fatsz;
    if (data_start >= part_lba + total)
        return -VFS_EIO;
    uint64_t data_sectors = (part_lba + total) - data_start;
    uint64_t clusters = data_sectors / spc;
    if (clusters == 0 || clusters + 2 > 0x0FFFFFFFULL)
        return -VFS_EIO;
    g_fat_part_lba = part_lba;
    g_fat_total_sectors = total;
    g_fat_spc = spc;
    g_fat_reserved = reserved;
    g_fat_num_fats = nfats;
    g_fat_fat_size = fatsz;
    g_fat_root_cluster = rootclus;
    g_fat_fat_start = fat_start;
    g_fat_data_start = data_start;
    g_fat_cluster_bytes = spc * 512U;
    g_fat_max_cluster = (uint32_t)(clusters + 2ULL);
    if (rootclus >= g_fat_max_cluster)
        return -VFS_EIO;

    uint32_t cluster = rootclus;
    uint32_t seen[64];
    unsigned seen_n = 0;
    int end_seen = 0;
    for (unsigned trips = 0; trips < 64 && !end_seen; ++trips) {
        if (cluster < 2 || cluster >= g_fat_max_cluster)
            return -VFS_EIO;
        for (unsigned s = 0; s < seen_n; ++s) {
            if (seen[s] == cluster)
                return -VFS_EIO;
        }
        seen[seen_n++] = cluster;
        uint64_t clus_lba =
            g_fat_data_start + (uint64_t)(cluster - 2) * g_fat_spc;
        for (uint32_t s = 0; s < g_fat_spc && !end_seen; ++s) {
            rc = fat32_read_sector(clus_lba + s, sec);
            if (rc != 0)
                return rc;
            for (unsigned eidx = 0; eidx < 16; ++eidx) {
                const unsigned char *e = sec + eidx * 32;
                if (e[0] == 0x00) {
                    end_seen = 1;
                    break;
                }
                if (e[0] == 0xE5)
                    continue;
                unsigned attr = e[11];
                if ((attr & 0x08) != 0)
                    continue;
                if ((attr & 0x3F) == 0x0F)
                    continue;
                if (g_fat_root_count >= 64)
                    return -VFS_EIO;
                char nm[16];
                unsigned n = 0;
                for (unsigned i = 0; i < 8 && e[i] != ' '; ++i)
                    nm[n++] = (char)e[i];
                if (e[8] != ' ') {
                    nm[n++] = '.';
                    for (unsigned i = 8; i < 11 && e[i] != ' '; ++i)
                        nm[n++] = (char)e[i];
                }
                nm[n] = '\0';
                if (n == 0 || strcmp(nm, ".") == 0 ||
                    strcmp(nm, "..") == 0)
                    continue;
                uint32_t lo = (uint32_t)e[26] | ((uint32_t)e[27] << 8);
                uint32_t hi = (uint32_t)e[20] | ((uint32_t)e[21] << 8);
                struct vfs_fat_entry *fe = &g_fat_root[g_fat_root_count];
                memset(fe, 0, sizeof(*fe));
                copy_cstr(fe->name, sizeof(fe->name), nm);
                fe->cluster = lo | (hi << 16);
                fe->size = rd_le32(e + 28);
                fe->attr = (uint8_t)attr;
                fe->is_dir = (attr & 0x10) != 0 ? 1 : 0;
                ++g_fat_root_count;
            }
        }
        if (end_seen)
            break;
        uint32_t next = 0;
        rc = fat32_next_cluster(cluster, &next);
        if (rc != 0)
            return rc;
        if (next >= 0x0FFFFFF8U) {
            end_seen = 1;
            break;
        }
        cluster = next;
    }
    if (!end_seen)
        return -VFS_EIO;
    g_fat_valid = 1;
    g_fat_epoch = g_epoch;
    return 0;
}

static int fat32_chain_read(uint32_t start_cluster, uint64_t file_size,
                            uint64_t offset, uint64_t want,
                            unsigned char *dst) {
    if (want == 0)
        return 0;
    if (offset >= file_size)
        return 0;
    if (want > file_size - offset)
        want = file_size - offset;
    if (want > VFS_DATA_SIZE)
        return -VFS_EIO;
    if (start_cluster < 2 || start_cluster >= g_fat_max_cluster)
        return -VFS_EIO;
    uint32_t cluster = start_cluster;
    uint64_t file_off = 0;
    uint64_t done = 0;
    uint32_t seen[64];
    unsigned seen_n = 0;
    for (unsigned trips = 0; trips < 64 && done < want; ++trips) {
        if (cluster < 2 || cluster >= g_fat_max_cluster)
            return -VFS_EIO;
        for (unsigned s = 0; s < seen_n; ++s) {
            if (seen[s] == cluster)
                return -VFS_EIO;
        }
        if (seen_n >= 64)
            return -VFS_EIO;
        seen[seen_n++] = cluster;
        uint64_t clus_lba =
            g_fat_data_start + (uint64_t)(cluster - 2) * g_fat_spc;
        for (uint32_t s = 0; s < g_fat_spc; ++s) {
            uint64_t sec_start = file_off + (uint64_t)s * 512UL;
            uint64_t sec_end = sec_start + 512UL;
            if (sec_end <= offset || sec_start >= offset + want)
                continue;
            unsigned char sec[512];
            int rc = fat32_read_sector(clus_lba + s, sec);
            if (rc != 0)
                return rc;
            uint64_t copy_start = sec_start > offset ? sec_start : offset;
            uint64_t copy_end =
                sec_end < offset + want ? sec_end : offset + want;
            for (uint64_t p = copy_start; p < copy_end; ++p) {
                dst[p - offset] = sec[p - sec_start];
                ++done;
            }
        }
        file_off += g_fat_cluster_bytes;
        if (done >= want)
            break;
        uint32_t next = 0;
        int rc = fat32_next_cluster(cluster, &next);
        if (rc != 0)
            return rc;
        if (next >= 0x0FFFFFF8U) {
            if (done < want)
                return -VFS_EIO;
            break;
        }
        cluster = next;
    }
    if (done != want)
        return -VFS_EIO;
    return (int)done;
}

static int fat32_register_handle(uint64_t handle) {
    struct VfsControlHeader *h = win_hdr();
    for (unsigned i = 0; i < 16; ++i) {
        if (!g_fat_handles[i].used) {
            g_fat_handles[i].used = 1;
            g_fat_handles[i].handle = handle;
            g_fat_handles[i].block_pid =
                h != 0 ? h->block_srv_pid : 0;
            g_fat_handles[i].block_gen = h != 0 ? h->block_srv_gen : 0;
            g_fat_handles[i].block_epoch =
                h != 0 ? h->block_srv_epoch : 0;
            return 0;
        }
    }
    return -VFS_ENFILE;
}

static int fat32_handle_valid(uint64_t handle) {
    struct VfsControlHeader *h = win_hdr();
    if (!fat32_live(h))
        return 0;
    for (unsigned i = 0; i < 16; ++i) {
        if (g_fat_handles[i].used &&
            g_fat_handles[i].handle == handle) {
            return g_fat_handles[i].block_pid == h->block_srv_pid &&
                   g_fat_handles[i].block_gen == h->block_srv_gen &&
                   g_fat_handles[i].block_epoch == h->block_srv_epoch;
        }
    }
    return 0;
}

static void fat32_unregister_handle(uint64_t handle) {
    for (unsigned i = 0; i < 16; ++i) {
        if (g_fat_handles[i].used &&
            g_fat_handles[i].handle == handle) {
            memset(&g_fat_handles[i], 0, sizeof(g_fat_handles[i]));
        }
    }
}

static int ramdisk_resolve_rel(const char *rel, struct vfs_resolved *out) {
    if (strchr(rel, '/') != 0)
        return -VFS_ENOTDIR;
    int rc = ramdisk_ensure_cache();
    if (rc != 0)
        return rc;
    uint64_t magic = 0, ver = 0;
    for (unsigned i = 0; i < 8; ++i)
        magic |= ((uint64_t)g_rd_blocks[0][i]) << (i * 8);
    for (unsigned i = 0; i < 8; ++i)
        ver |= ((uint64_t)g_rd_blocks[0][8 + i]) << (i * 8);
    if (magic != 0x52445331464C4154ULL || ver != 2)
        return -VFS_EIO;
    unsigned char flat[11 * RAMDISK_BLOCK_SIZE];
    for (unsigned b = 0; b <= 10; ++b)
        memcpy(flat + b * RAMDISK_BLOCK_SIZE, g_rd_blocks[b],
               RAMDISK_BLOCK_SIZE);
    struct vfs_rd_entry *ents =
        (struct vfs_rd_entry *)(flat + RAMDISK_BLOCK_SIZE);
    for (unsigned i = 0; i < 50; ++i) {
        if (ents[i].name[0] == '\0' ||
            (ents[i].flags & RD_ENTRY_VALID) == 0)
            continue;
        if (!match_path(ents[i].name, rel))
            continue;
        out->locator = ents[i].start_block;
        out->size = ents[i].size;
        out->is_dir = 0;
        out->perms = 0644U;
        out->type_bits = 0x8000U;
        out->mode_type = 0x8000U | 0644U;
        out->ino = 0x30000U + i;
        out->parent_ino = 3;
        out->slot = (int)i;
        return 0;
    }
    return -VFS_ENOENT;
}

static int ramdisk_read_span(uint64_t start_block, uint64_t file_size,
                             uint64_t offset, uint64_t want,
                             unsigned char *dst) {
    if (offset > file_size)
        return -VFS_EINVAL;
    if (want > file_size - offset)
        want = file_size - offset;
    if (want > VFS_DATA_SIZE)
        return -VFS_EINVAL;
    uint64_t done = 0;
    unsigned trips = 0;
    unsigned char sec[RAMDISK_BLOCK_SIZE];
    while (done < want) {
        if (++trips > 32)
            return -VFS_EIO;
        uint64_t cur = offset + done;
        uint64_t blk = start_block + cur / 512ULL;
        uint64_t boff = cur % 512ULL;
        int rc = ramdisk_read_block(blk, sec);
        if (rc != 0)
            return rc;
        uint64_t take = 512ULL - boff;
        if (take > want - done)
            take = want - done;
        memcpy(dst + done, sec + boff, (size_t)take);
        done += take;
    }
    return (int)done;
}



static void resolved_root(unsigned backend, struct vfs_resolved *out) {
    out->ino = root_ino(backend);
    out->parent_ino = root_parent_ino(backend);
    out->size = 0;
    out->perms = 0755;
    out->type_bits = 0x4000U; /* VFS S_IFDIR */
    out->mode_type = 0x4000U | 0755U;
    out->locator = 0;
    out->slot = -1;
    out->is_dir = 1;
}

static int validate_procfs(unsigned idx, uint64_t *out_len) {
    unsigned char *w = win_data();
    if (w == 0)
        return -VFS_ENOSYS;
    uint64_t len = 0;
    while (len < VFS_DATA_SIZE && w[len] != '\0')
        ++len;
    if (len == 0 || len >= VFS_DATA_SIZE)
        return -VFS_EIO;
    if (idx == 0) {
        if (len < 9 || w[0] != 'M' || w[1] != 'e' || w[2] != 'm')
            return -VFS_EIO;
    } else if (idx == 1) {
        if (len < 4 || w[0] != 'c' || w[1] != 'p' || w[2] != 'u')
            return -VFS_EIO;
    } else {
        return -VFS_EINVAL;
    }
    *out_len = len;
    return 0;
}

static void fat83(char *dst, const unsigned char *raw) {
    unsigned n = 0;
    for (unsigned i = 0; i < 8 && raw[i] != ' '; ++i)
        dst[n++] = (char)raw[i];
    if (raw[8] != ' ') {
        dst[n++] = '.';
        for (unsigned i = 8; i < 11 && raw[i] != ' '; ++i)
            dst[n++] = (char)raw[i];
    }
    dst[n] = '\0';
}

static uint32_t type_from_cpio_mode(uint32_t mode) {
    if ((mode & 0040000U) != 0)
        return 0x4000U;
    if ((mode & 0020000U) != 0)
        return 0x2000U;
    return 0x8000U;
}

static int tmpfs_parent_ino(const char *rel, uint32_t *out_ino) {
    const char *slash = 0;
    for (const char *p = rel; *p != '\0'; ++p) {
        if (*p == '/')
            slash = p;
    }
    if (slash == 0) {
        *out_ino = root_ino(VFS_BACKEND_TMPFS);
        return 0;
    }
    size_t plen = (size_t)(slash - rel);
    if (plen == 0)
        return -VFS_ENOTDIR;
    for (int i = 0; i < VFS_TMPFS_ENTRIES; ++i) {
        if (g_tmpfs[i].used && g_tmpfs[i].is_dir &&
            strlen(g_tmpfs[i].name) == plen &&
            memcmp(g_tmpfs[i].name, rel, plen) == 0) {
            *out_ino = 0x60000U + (uint32_t)i;
            return 0;
        }
    }
    return -VFS_ENOENT;
}

static int resolve_rel(unsigned backend, const char *rel,
                       struct vfs_resolved *out) {
    if (rel[0] == '\0') {
        resolved_root(backend, out);
        return 0;
    }
    if (backend == VFS_BACKEND_INITRD) {
        int pr = initrd_parse();
        if (pr != 0)
            return pr;
        for (int i = 0; i < g_cpio_count; ++i) {
            if (!match_path(g_cpio[i].name, rel))
                continue;
            out->locator = g_cpio[i].data_off;
            out->size = g_cpio[i].size;
            out->mode_type = g_cpio[i].mode;
            out->type_bits = type_from_cpio_mode(g_cpio[i].mode);
            out->perms = g_cpio[i].mode & 0777U;
            out->is_dir = out->type_bits == 0x4000U ? 1 : 0;
            out->ino = 0x10000U + (uint32_t)i;
            out->parent_ino = 1;
            out->slot = i;
            return 0;
        }
        return -VFS_ENOENT;
    }
    if (backend == VFS_BACKEND_FAT32) {
        if (strchr(rel, '/') != 0)
            return -VFS_ENOTDIR;
        struct VfsControlHeader *h = win_hdr();
        if (!fat32_live(h))
            return -VFS_ENOSYS;
        int fr = fat32_build_root();
        if (fr != 0)
            return fr;
        char want[16];
        unsigned n = 0;
        for (const char *p = rel; *p != '\0'; ++p) {
            if (n + 1 >= sizeof(want))
                return -VFS_ENOENT;
            char c = *p;
            if (c >= 'a' && c <= 'z')
                c = (char)(c - 'a' + 'A');
            want[n++] = c;
        }
        want[n] = '\0';
        for (int i = 0; i < g_fat_root_count; ++i) {
            if (strcmp(g_fat_root[i].name, want) != 0)
                continue;
            out->locator = g_fat_root[i].cluster;
            out->size = g_fat_root[i].size;
            out->is_dir = g_fat_root[i].is_dir;
            out->perms = 0644U;
            out->type_bits = out->is_dir ? 0x4000U : 0x8000U;
            out->mode_type = out->type_bits | out->perms;
            out->ino = 0x20000U + (uint32_t)i;
            out->parent_ino = 2;
            out->slot = i;
            return 0;
        }
        return -VFS_ENOENT;
    }
    if (backend == VFS_BACKEND_RAMDISK) {
        return ramdisk_resolve_rel(rel, out);
    }
    if (backend == VFS_BACKEND_PROCFS) {
        if (strchr(rel, '/') != 0)
            return -VFS_ENOTDIR;
        for (unsigned i = 0; i < 2; ++i) {
            if (!match_name(g_proc_files[i], rel))
                continue;
            uint64_t len = 0;
            int vr = validate_procfs(i, &len);
            if (vr != 0)
                return vr;
            out->locator = i;
            out->size = len;
            out->is_dir = 0;
            out->perms = 0444U;
            out->type_bits = 0x8000U;
            out->mode_type = 0x8000U | 0444U;
            out->ino = 0x40000U + i;
            out->parent_ino = 4;
            out->slot = (int)i;
            return 0;
        }
        return -VFS_ENOENT;
    }
    if (backend == VFS_BACKEND_DEVFS) {
        if (strchr(rel, '/') != 0)
            return -VFS_ENOTDIR;
        unsigned count = (unsigned)(sizeof(g_devfs) / sizeof(g_devfs[0]));
        for (unsigned i = 0; i < count; ++i) {
            if (!match_name(g_devfs[i].name, rel))
                continue;
            out->locator = i;
            out->size = 0;
            out->is_dir = 0;
            out->perms = g_devfs[i].mode;
            out->type_bits = 0x2000U;
            out->mode_type = 0x2000U | g_devfs[i].mode;
            out->ino = 0x50000U + i;
            out->parent_ino = 5;
            out->slot = (int)i;
            return 0;
        }
        return -VFS_ENOENT;
    }
    if (backend == VFS_BACKEND_TMPFS) {
        for (int i = 0; i < VFS_TMPFS_ENTRIES; ++i) {
            if (!g_tmpfs[i].used)
                continue;
            if (strcmp(g_tmpfs[i].name, rel) != 0)
                continue;
            uint32_t parent = root_ino(VFS_BACKEND_TMPFS);
            int pr = tmpfs_parent_ino(rel, &parent);
            if (pr != 0)
                return pr;
            out->locator = (uint64_t)i;
            out->size = g_tmpfs[i].is_dir ? 0 : g_tmpfs[i].size;
            out->is_dir = g_tmpfs[i].is_dir;
            out->perms = g_tmpfs[i].mode & 0777U;
            out->type_bits = out->is_dir ? 0x4000U : 0x8000U;
            out->mode_type = out->type_bits | out->perms;
            out->ino = 0x60000U + (uint32_t)i;
            out->parent_ino = parent;
            out->slot = i;
            return 0;
        }
        return -VFS_ENOENT;
    }
    if (backend == VFS_BACKEND_PIPE) {
        if (strchr(rel, '/') != 0)
            return -VFS_ENOTDIR;
        for (int i = 0; i < VFS_PIPES; ++i) {
            if (!g_pipes[i].used)
                continue;
            if (strcmp(g_pipes[i].name, rel) != 0)
                continue;
            out->locator = (uint64_t)i;
            out->size = g_pipes[i].count;
            out->is_dir = 0;
            out->perms = 0600U;
            out->type_bits = 0x8000U;
            out->mode_type = 0x8000U | 0600U;
            out->ino = 0x70000U + (uint32_t)i;
            out->parent_ino = 7;
            out->slot = i;
            return 0;
        }
        return -VFS_ENOENT;
    }
    return -VFS_EINVAL;
}

static int resolve_path(unsigned backend, const char *path,
                        struct vfs_resolved *out, char *rel_buf,
                        size_t rel_cap) {
    int nr = normalize_rel(backend, path, rel_buf, rel_cap);
    if (nr != 0)
        return nr;
    return resolve_rel(backend, rel_buf, out);
}

static int resolve_parent_path(unsigned backend, const char *rel,
                               struct vfs_resolved *out, char *parent_rel,
                               size_t parent_cap) {
    const char *slash = 0;
    for (const char *p = rel; *p != '\0'; ++p) {
        if (*p == '/')
            slash = p;
    }
    if (slash == 0) {
        parent_rel[0] = '\0';
    } else {
        size_t plen = (size_t)(slash - rel);
        if (plen == 0)
            return -VFS_ENOTDIR;
        if (plen >= parent_cap)
            return -VFS_ENAMETOOLONG;
        memcpy(parent_rel, rel, plen);
        parent_rel[plen] = '\0';
    }
    int rr = resolve_rel(backend, parent_rel, out);
    if (rr != 0)
        return rr;
    if (!out->is_dir)
        return -VFS_ENOTDIR;
    return 0;
}

static int is_mount_root_path(const char *path) {
    const char *p = skip_lead(path);
    char buf[64];
    if (copy_cstr(buf, sizeof(buf), p) != 0)
        return 0;
    size_t len = strlen(buf);
    while (len > 0 && buf[len - 1] == '/')
        buf[--len] = '\0';
    return len == 0 || strcmp(buf, "tmp") == 0 ||
           strcmp(buf, "proc") == 0 || strcmp(buf, "mnt") == 0 ||
           strcmp(buf, "mnt/ramdisk") == 0 || strcmp(buf, "dev") == 0 ||
           strcmp(buf, "pipe") == 0;
}

static int tmpfs_find(const char *rel) {
    for (int i = 0; i < VFS_TMPFS_ENTRIES; ++i) {
        if (g_tmpfs[i].used && strcmp(g_tmpfs[i].name, rel) == 0)
            return i;
    }
    return -1;
}

static int pipe_find(const char *rel) {
    for (int i = 0; i < VFS_PIPES; ++i) {
        if (g_pipes[i].used && strcmp(g_pipes[i].name, rel) == 0)
            return i;
    }
    return -1;
}

static int tmpfs_create(const char *rel, int is_dir, uint32_t mode) {
    if (rel[0] == '\0')
        return -VFS_EEXIST;
    if (tmpfs_find(rel) >= 0)
        return -VFS_EEXIST;
    uint32_t parent_ino = 0;
    int pr = tmpfs_parent_ino(rel, &parent_ino);
    if (pr != 0)
        return pr;
    (void)parent_ino;
    int free_slot = -1;
    for (int i = 0; i < VFS_TMPFS_ENTRIES; ++i) {
        if (!g_tmpfs[i].used) {
            free_slot = i;
            break;
        }
    }
    if (free_slot < 0)
        return -VFS_ENOSPC;
    memset(&g_tmpfs[free_slot], 0, sizeof(g_tmpfs[free_slot]));
    g_tmpfs[free_slot].used = 1;
    g_tmpfs[free_slot].is_dir = is_dir ? 1 : 0;
    copy_cstr(g_tmpfs[free_slot].name, sizeof(g_tmpfs[free_slot].name), rel);
    g_tmpfs[free_slot].size = 0;
    g_tmpfs[free_slot].mode = mode;
    return free_slot;
}

static int tmpfs_has_children(const char *rel) {
    size_t rlen = strlen(rel);
    for (int i = 0; i < VFS_TMPFS_ENTRIES; ++i) {
        if (!g_tmpfs[i].used)
            continue;
        if (strlen(g_tmpfs[i].name) > rlen &&
            memcmp(g_tmpfs[i].name, rel, rlen) == 0 &&
            g_tmpfs[i].name[rlen] == '/')
            return 1;
    }
    return 0;
}

static int pipe_create(const char *rel) {
    if (rel[0] == '\0' || pipe_find(rel) >= 0)
        return -VFS_EEXIST;
    for (int i = 0; i < VFS_PIPES; ++i) {
        if (!g_pipes[i].used) {
            memset(&g_pipes[i], 0, sizeof(g_pipes[i]));
            g_pipes[i].used = 1;
            copy_cstr(g_pipes[i].name, sizeof(g_pipes[i].name), rel);
            return i;
        }
    }
    return -VFS_ENOSPC;
}

static uint64_t pack_direct(unsigned backend, uint64_t locator,
                            uint64_t size) {
    return ((uint64_t)backend << 56) |
           ((locator & 0xFFFFFFULL) << 32) | (size & 0xFFFFFFFFULL);
}

static uint64_t pack_open(unsigned backend, uint64_t store, uint64_t size,
                          uint64_t ino, int is_dir) {
    if (backend == VFS_BACKEND_TMPFS || backend == VFS_BACKEND_PIPE) {
        int slot = alloc_handle(backend, store, size, ino, is_dir);
        if (slot < 0)
            return 0;
        return ((uint64_t)backend << 56) | (uint64_t)slot;
    }
    return pack_direct(backend, store, size);
}

/* ---- channel identity/ring helpers ---- */

static int ring_header_ok(const struct VfsRingHeader *h, uint32_t epoch) {
    if (h == 0)
        return 0;
    if (h->magic != VFS_RING_MAGIC || h->version != VFS_RING_VERSION)
        return 0;
    if (h->capacity != VFS_CH_RING_CAP ||
        h->element_size != VFS_CH_ELEM_SIZE)
        return 0;
    if (h->epoch != (uint64_t)epoch || h->drain_hold != 0)
        return 0;
    return 1;
}

static int chan_header_ok(const struct VfsChannelHeader *h, uint32_t epoch,
                          uint32_t chan_gen) {
    if (h == 0)
        return 0;
    if (h->magic != VFS_CHANNEL_MAGIC ||
        h->version != VFS_CHANNEL_VERSION)
        return 0;
    if (h->epoch != epoch || h->chan_gen != chan_gen)
        return 0;
    if (h->backend != VFS_BACKEND_TMPFS)
        return 0;
    if (h->state != VFS_CHAN_STATE_OPEN)
        return 0;
    /* pd_handle must name a live TMPFS file open-table entry. */
    unsigned pb = 0;
    uint64_t pbase = 0, psize = 0, pino = 0;
    int pdir = 0;
    int pslot = find_handle(h->pd_handle, &pb, &pbase, &psize, &pdir, &pino);
    if (pslot < 0 || pb != VFS_BACKEND_TMPFS || pdir != 0)
        return 0;
    return 1;
}

static void unmap_channel(unsigned idx) {
    if (idx >= VFS_MAX_CHANNELS)
        return;
    if (g_chan[idx].used && g_chan[idx].va != 0) {
        __syscall5(SYS_FRAME_UNMAP, (long)g_chan[idx].va, 0, 0, 0);
    }
    memset(&g_chan[idx], 0, sizeof(g_chan[idx]));
}

static void clear_channels(void) {
    for (unsigned i = 0; i < VFS_MAX_CHANNELS; ++i)
        unmap_channel(i);
}

static unsigned long wake_tag(unsigned slot, uint32_t seq, uint32_t chan_gen) {
    return (unsigned long)((VFS_WAKE_MAGIC << 48) |
                           (((unsigned long)slot & 0xFUL) << 44) |
                           (((unsigned long)seq & 0xFFFFFFFFUL) << 12) |
                           ((unsigned long)chan_gen & 0xFFFUL));
}

/* Service posted requests for slot (ordered, empty wake is a no-op). */
static void channel_service(unsigned slot, uint32_t chan_gen,
                            uint32_t req_epoch, uint32_t owner_id) {
    if (slot >= VFS_MAX_CHANNELS)
        return;
    if (!g_chan[slot].used || g_chan[slot].gen != chan_gen ||
        g_chan[slot].epoch != req_epoch)
        return;
    unsigned long va = g_chan[slot].va;
    if (va == 0)
        return;
    struct VfsChannelHeader *ch =
        (struct VfsChannelHeader *)(unsigned long)(va + VFS_CH_HDR_OFF);
    if (!chan_header_ok(ch, req_epoch, chan_gen))
        return;
    struct VfsRingHeader *rh =
        (struct VfsRingHeader *)(unsigned long)(va + VFS_CH_REQ_HDR_OFF);
    struct VfsRingHeader *chdr =
        (struct VfsRingHeader *)(unsigned long)(va + VFS_CH_CPL_HDR_OFF);
    if (!ring_header_ok(rh, req_epoch) || !ring_header_ok(chdr, req_epoch))
        return;
    volatile uint64_t *rhead_p = (volatile uint64_t *)&rh->head;
    volatile uint64_t *rtail_p = (volatile uint64_t *)&rh->tail;
    volatile uint64_t *chead_p = (volatile uint64_t *)&chdr->head;
    volatile uint64_t *ctail_p = (volatile uint64_t *)&chdr->tail;
    uint64_t tail = *rtail_p;
    uint64_t head = *rhead_p;
    if ((tail % VFS_CH_ELEM_SIZE) != 0 || tail > head ||
        (head - tail) > VFS_CH_RING_CAP)
        return;
    if (tail == head)
        return; /* empty wake: no-op, never revokes */
    unsigned pb = 0;
    uint64_t pbase = 0, psize = 0, pino = 0;
    int pdir = 0;
    int pslot = find_handle(ch->pd_handle, &pb, &pbase, &psize, &pdir, &pino);
    if (pslot < 0 || pb != VFS_BACKEND_TMPFS || pdir != 0 ||
        pbase >= VFS_TMPFS_ENTRIES || !g_tmpfs[pbase].used)
        return;
    unsigned iter = 0;
    while (tail != head && iter < 128) {
        ++iter;
        unsigned char *req_src =
            (unsigned char *)(unsigned long)(va + VFS_CH_REQ_DATA_OFF +
                                             (tail & (VFS_CH_RING_CAP - 1)));
        struct VfsChanReq req;
        memcpy(&req, req_src, sizeof(req));
        int status = 0;
        uint32_t out_len = 0;
        unsigned char *data =
            (unsigned char *)(unsigned long)(va + VFS_CH_DATA_OFF);
        if (req.flags != 0 || req.len > VFS_CH_DATA_SIZE ||
            (req.op != 1 && req.op != 2)) {
            status = -VFS_EINVAL;
        } else if (req.op == 1) { /* READ */
            if (req.offset > g_tmpfs[pbase].size) {
                status = -VFS_EINVAL;
            } else {
                uint64_t n = g_tmpfs[pbase].size - req.offset;
                if (n > req.len)
                    n = req.len;
                if (n > VFS_CH_DATA_SIZE)
                    n = VFS_CH_DATA_SIZE;
                for (uint64_t i = 0; i < n; ++i)
                    data[i] = g_tmpfs[pbase].data[req.offset + i];
                out_len = (uint32_t)n;
                g_stats.bytes += n;
            }
        } else { /* WRITE */
            if (req.offset + req.len < req.offset ||
                req.offset + req.len > VFS_TMPFS_SIZE) {
                status = -VFS_ENOSPC;
            } else {
                for (uint32_t i = 0; i < req.len; ++i)
                    g_tmpfs[pbase].data[req.offset + i] = data[i];
                if (req.offset + req.len > g_tmpfs[pbase].size)
                    g_tmpfs[pbase].size = req.offset + req.len;
                out_len = req.len;
                g_stats.bytes += req.len;
            }
        }
        ch->file_size = g_tmpfs[pbase].size;
        uint64_t chead = *chead_p;
        uint64_t ctail = *ctail_p;
        if ((chead % VFS_CH_ELEM_SIZE) != 0 || chead < ctail ||
            (chead - ctail) > VFS_CH_RING_CAP ||
            (chead - ctail) == VFS_CH_RING_CAP)
            return;
        struct VfsChanCpl cpl;
        memset(&cpl, 0, sizeof(cpl));
        cpl.seq = req.seq;
        cpl.status = (int16_t)status;
        cpl.flags = 0;
        cpl.len = out_len;
        cpl.file_size = g_tmpfs[pbase].size;
        unsigned char *cpl_dst =
            (unsigned char *)(unsigned long)(va + VFS_CH_CPL_DATA_OFF +
                                             (chead & (VFS_CH_RING_CAP - 1)));
        memcpy(cpl_dst, &cpl, sizeof(cpl));
        __atomic_thread_fence(__ATOMIC_RELEASE);
        *chead_p = chead + VFS_CH_ELEM_SIZE;
        tail += VFS_CH_ELEM_SIZE;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        *rtail_p = tail;
        if (owner_id != 0) {
            ipc_notify((unsigned long)owner_id,
                       wake_tag(slot, req.seq, chan_gen));
        }
    }
}

/* Read one directory entry (returns 0 entry, 1 end, negative errno). */
static int readdir_backend(unsigned backend, const char *path, uint64_t next,
                           uint64_t *next_out, char *name_out) {
    char rel[64];
    int nr = normalize_rel(backend, path, rel, sizeof(rel));
    if (nr != 0)
        return nr;
    name_out[0] = '\0';
    if (backend == VFS_BACKEND_DEVFS) {
        if (rel[0] != '\0')
            return -VFS_ENOTDIR;
        unsigned n = (unsigned)(sizeof(g_devfs) / sizeof(g_devfs[0]));
        if (next < n) {
            copy_cstr(name_out, VFS_MAX_NAME, g_devfs[next].name);
            *next_out = next + 1;
            return 0;
        }
        *next_out = next;
        return 1;
    }
    if (backend == VFS_BACKEND_PROCFS) {
        if (rel[0] != '\0')
            return -VFS_ENOTDIR;
        if (next < 2) {
            copy_cstr(name_out, VFS_MAX_NAME, g_proc_files[next]);
            *next_out = next + 1;
            return 0;
        }
        *next_out = next;
        return 1;
    }
    if (backend == VFS_BACKEND_INITRD) {
        if (rel[0] != '\0')
            return -VFS_ENOTDIR;
        int pr = initrd_parse();
        if (pr != 0)
            return pr;
        for (int i = (int)next; i < g_cpio_count; ++i) {
            const char *nm = skip_lead(g_cpio[i].name);
            if (nm[0] == '\0')
                continue;
            char comp[64];
            size_t clen = 0;
            while (nm[clen] != '\0' && nm[clen] != '/' &&
                   clen + 1 < sizeof(comp)) {
                comp[clen] = nm[clen];
                ++clen;
            }
            comp[clen] = '\0';
            if (clen == 0)
                continue;
            int dup = 0;
            for (int j = 0; j < i; ++j) {
                const char *jm = skip_lead(g_cpio[j].name);
                if (strlen(jm) >= clen && memcmp(jm, comp, clen) == 0 &&
                    (jm[clen] == '\0' || jm[clen] == '/')) {
                    dup = 1;
                    break;
                }
            }
            if (dup)
                continue;
            copy_cstr(name_out, VFS_MAX_NAME, comp);
            *next_out = (uint64_t)i + 1;
            return 0;
        }
        *next_out = next;
        return 1;
    }
    if (backend == VFS_BACKEND_FAT32) {
        if (rel[0] != '\0')
            return -VFS_ENOTDIR;
        struct VfsControlHeader *h = win_hdr();
        if (!fat32_live(h))
            return -VFS_ENOSYS;
        int fr = fat32_build_root();
        if (fr != 0)
            return fr;
        for (unsigned i = (unsigned)next; i < (unsigned)g_fat_root_count;
             ++i) {
            if (g_fat_root[i].name[0] == '\0')
                continue;
            copy_cstr(name_out, VFS_MAX_NAME, g_fat_root[i].name);
            *next_out = (uint64_t)i + 1;
            return 0;
        }
        *next_out = next;
        return 1;
    }
    if (backend == VFS_BACKEND_RAMDISK) {
        if (rel[0] != '\0')
            return -VFS_ENOTDIR;
        int rc = ramdisk_ensure_cache();
        if (rc != 0)
            return rc;
        unsigned char flat[11 * RAMDISK_BLOCK_SIZE];
        for (unsigned b = 0; b <= 10; ++b)
            memcpy(flat + b * RAMDISK_BLOCK_SIZE, g_rd_blocks[b],
                   RAMDISK_BLOCK_SIZE);
        struct vfs_rd_entry *ents =
            (struct vfs_rd_entry *)(flat + RAMDISK_BLOCK_SIZE);
        for (unsigned i = (unsigned)next; i < 50; ++i) {
            if (ents[i].name[0] == '\0' ||
                (ents[i].flags & RD_ENTRY_VALID) == 0)
                continue;
            const char *nm = skip_lead(ents[i].name);
            if (nm[0] == '\0')
                continue;
            copy_cstr(name_out, VFS_MAX_NAME, nm);
            *next_out = (uint64_t)i + 1;
            return 0;
        }
        *next_out = next;
        return 1;
    }
    if (backend == VFS_BACKEND_TMPFS) {
        char prefix[64];
        if (rel[0] == '\0') {
            prefix[0] = '\0';
        } else {
            int ds = tmpfs_find(rel);
            if (ds < 0 || !g_tmpfs[ds].is_dir)
                return -VFS_ENOTDIR;
            if (strlen(rel) + 2 >= sizeof(prefix))
                return -VFS_ENAMETOOLONG;
            memcpy(prefix, rel, strlen(rel));
            prefix[strlen(rel)] = '/';
            prefix[strlen(rel) + 1] = '\0';
        }
        size_t plen = strlen(prefix);
        for (int i = (int)next; i < VFS_TMPFS_ENTRIES; ++i) {
            if (!g_tmpfs[i].used)
                continue;
            const char *nm = g_tmpfs[i].name;
            if (plen > 0) {
                if (strncmp(nm, prefix, plen) != 0)
                    continue;
                nm += plen;
            }
            if (strchr(nm, '/') != 0)
                continue;
            if (nm[0] == '\0')
                continue;
            copy_cstr(name_out, VFS_MAX_NAME, nm);
            *next_out = (uint64_t)i + 1;
            return 0;
        }
        *next_out = next;
        return 1;
    }
    if (backend == VFS_BACKEND_PIPE) {
        if (rel[0] != '\0')
            return -VFS_ENOTDIR;
        for (int i = (int)next; i < VFS_PIPES; ++i) {
            if (!g_pipes[i].used)
                continue;
            copy_cstr(name_out, VFS_MAX_NAME, g_pipes[i].name);
            *next_out = (uint64_t)i + 1;
            return 0;
        }
        *next_out = next;
        return 1;
    }
    return -VFS_EINVAL;
}

/* Open a resolved path -> packed PD handle (0 = failure). */
static uint64_t open_resolved(unsigned backend, const struct vfs_resolved *r) {
    if (backend == VFS_BACKEND_TMPFS || backend == VFS_BACKEND_PIPE) {
        uint64_t store = r->is_dir ? 0xFFFFFFFFULL : (uint64_t)r->slot;
        return pack_open(backend, store, r->size, r->ino, r->is_dir);
    }
    if (backend == VFS_BACKEND_INITRD || backend == VFS_BACKEND_FAT32 ||
        backend == VFS_BACKEND_RAMDISK) {
        if ((r->locator >> 24) != 0 || (r->size >> 32) != 0)
            return 0;
        uint64_t packed = pack_direct(backend, r->locator, r->size);
        if (packed == 0)
            packed = 1ULL << 32; /* INITRD root dir: nonzero handle */
        if (backend == VFS_BACKEND_FAT32 &&
            fat32_register_handle(packed) != 0)
            return 0;
        return packed;
    }
    if (backend == VFS_BACKEND_PROCFS || backend == VFS_BACKEND_DEVFS) {
        return ((uint64_t)backend << 56) | (r->locator & 0x00FFFFFFFFFFFFFFULL);
    }
    return 0;
}

static void clear_all_frame_caps(void) {
    for (unsigned i = 0; i < VFS_MAX_CAPS; ++i) {
        if (g_caps[i].mapped) {
            if (g_caps[i].va != 0 &&
                (g_caps[i].kind == 6 || g_caps[i].kind == 4)) {
                __syscall5(SYS_FRAME_UNMAP, (long)g_caps[i].va, 0, 0, 0);
            }
            g_caps[i].mapped = 0;
            g_caps[i].va = 0;
        }
    }
    g_win_va = 0;
    g_win_phys = 0;
    g_block_win_va = 0;
    g_block_win_phys = 0;
    g_block_win_size = 0;
    for (unsigned i = 0; i < VFS_INITRD_MAX_CHUNKS; ++i) {
        g_initrd_va[i] = 0;
        g_initrd_size[i] = 0;
        g_initrd_mapped[i] = 0;
    }
    initrd_clear();
    fat32_clear_cache();
    ramdisk_clear_cache();
    g_header_seen = 0;
}

static int map_cap(unsigned idx, unsigned kind, unsigned long handle,
                   unsigned long phys, unsigned long size, uint32_t epoch) {
    if (idx >= VFS_MAX_CAPS || handle == 0 ||
        handle == (unsigned long)-1)
        return -VFS_EINVAL;
    if (kind != 6 && kind != 4)
        return -VFS_EINVAL;
    if (kind == 6 && idx == 0) {
        /* Control window (SDF row index 0): re-convey starts a fresh row;
         * drop every stale mapping/cache, map and validate the header. */
        clear_all_frame_caps();
        long va = __syscall5(SYS_FRAME_MAP, (long)handle, 0, 0, 0);
        if (va <= 0)
            return -VFS_EIO;
        g_caps[idx].mapped = 1;
        g_caps[idx].kind = kind;
        g_caps[idx].handle = handle;
        g_caps[idx].phys = phys;
        g_caps[idx].size = size;
        g_caps[idx].va = (unsigned long)va;
        g_win_va = (unsigned long)va;
        g_win_phys = phys;
        struct VfsControlHeader *h = win_hdr();
        if (h == 0 || h->magic != VFS_CTRL_MAGIC ||
            h->version != VFS_CTRL_VERSION || h->vfs_epoch != epoch) {
            __syscall5(SYS_FRAME_UNMAP, va, 0, 0, 0);
            g_caps[idx].mapped = 0;
            g_caps[idx].va = 0;
            g_win_va = 0;
            g_win_phys = 0;
            return -VFS_EIO;
        }
        note_header_identity(h);
        stats_publish();
        return 0;
    }
    if (!header_valid(epoch))
        return -VFS_ENOSYS;
    if (kind == 6) {
        if (idx < 1 || idx > VFS_INITRD_MAX_CHUNKS)
            return -VFS_EINVAL;
        if (size == 0)
            return -VFS_EINVAL;
    } else {
        struct VfsControlHeader *h = win_hdr();
        if (h == 0 || h->block_shared_phys == 0 ||
            h->block_shared_pages != BLK_REGION_PAGES ||
            phys != h->block_shared_phys + BLK_DATA_OFF ||
            size != (unsigned long)4096UL)
            return -VFS_EINVAL;
    }
    if (g_caps[idx].mapped) {
        unsigned long old_va = g_caps[idx].va;
        if (old_va != 0) {
            __syscall5(SYS_FRAME_UNMAP, (long)old_va, 0, 0, 0);
            if (g_win_va == old_va) {
                g_win_va = 0;
                g_win_phys = 0;
            }
            if ((unsigned long)g_block_win_va == old_va) {
                g_block_win_va = 0;
                g_block_win_phys = 0;
                g_block_win_size = 0;
            }
        }
        g_caps[idx].mapped = 0;
        g_caps[idx].va = 0;
    }
    long va = __syscall5(SYS_FRAME_MAP, (long)handle, 0, 0, 0);
    if (va <= 0)
        return -VFS_EIO;
    g_caps[idx].mapped = 1;
    g_caps[idx].kind = kind;
    g_caps[idx].handle = handle;
    g_caps[idx].phys = phys;
    g_caps[idx].size = size;
    g_caps[idx].va = (unsigned long)va;
    if (kind == 6) {
        g_initrd_va[idx - 1] = (unsigned long)va;
        g_initrd_size[idx - 1] = size;
        g_initrd_mapped[idx - 1] = 1;
        initrd_clear();
    } else {
        g_block_win_va = (const volatile unsigned char *)(unsigned long)va;
        g_block_win_phys = phys;
        g_block_win_size = size;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Legacy VfsdMsg authorization ABI (issue #476 S4 compatibility).     */
/* Pure user-space policy (never re-enters kernel syscalls: the syscall */
/* path would route back into this PD under CONFIG_VFS_SRV).           */
/* ------------------------------------------------------------------ */
#define VFS_LEGACY_OPEN        100
#define VFS_LEGACY_CLOSE       101
#define VFS_LEGACY_READ        102
#define VFS_LEGACY_WRITE       103
#define VFS_LEGACY_STAT        104
#define VFS_LEGACY_FSTAT       105
#define VFS_LEGACY_MOUNT       106
#define VFS_LEGACY_CHDIR       107
#define VFS_LEGACY_GETCWD      108
#define VFS_LEGACY_READDIR     109
#define VFS_LEGACY_MKDIR       110
#define VFS_LEGACY_UNLINK      111
#define VFS_LEGACY_RMDIR       112
#define VFS_LEGACY_OPEN_CREATE 113

struct VfsdMsg {
    uint64_t sender_id;
    uint64_t type;
    uint64_t arg0;
    uint64_t arg1;
    char path[32];
};

struct VfsdReply {
    int64_t result;
    uint64_t data0;
    uint64_t data1;
    uint64_t data2;
    uint64_t data3;
};

static int legacy_known_dev(const char *p) {
    if (p == 0 || p[0] != '/' || p[1] != 'd' || p[2] != 'e' ||
        p[3] != 'v' || p[4] != '/')
        return 0;
    const char *n = p + 5;
    if (strcmp(n, "null") == 0 || strcmp(n, "zero") == 0 ||
        strcmp(n, "tty") == 0 || strcmp(n, "serial") == 0 ||
        strcmp(n, "console") == 0 || strcmp(n, "kbd") == 0 ||
        strcmp(n, "random") == 0)
        return 1;
    return 0;
}

static int legacy_dir_path(const char *p) {
    if (p == 0 || p[0] != '/')
        return 0;
    if (p[1] == '\0')
        return 1;
    if (strcmp(p, "/dev") == 0 || strcmp(p, "/tmp") == 0 ||
        strcmp(p, "/proc") == 0 || strcmp(p, "/mnt") == 0)
        return 1;
    return 0;
}

/* Existing VFSD TMPFS path (root or flat /tmp/<leaf> entry). */
static int legacy_tmpfs_path(const char *p, int *is_dir) {
    if (p == 0 || p[0] != '/' || p[1] != 't' || p[2] != 'm' ||
        p[3] != 'p' || (p[4] != '\0' && p[4] != '/'))
        return 0;
    struct vfs_resolved r;
    char rel[64];
    if (resolve_path(VFS_BACKEND_TMPFS, p, &r, rel, sizeof(rel)) != 0)
        return 0;
    if (is_dir != 0)
        *is_dir = r.is_dir;
    return 1;
}

/* Issue #341 scratch policy: bare non-dot leaf directly under /tmp/. */
static int legacy_tmpfs_leaf_ok(const char *p) {
    if (p == 0 || p[0] != '/' || p[1] != 't' || p[2] != 'm' ||
        p[3] != 'p' || p[4] != '/' || p[5] == '\0' || p[5] == '.')
        return 0;
    for (int i = 6; p[i] != '\0'; ++i) {
        if (p[i] == '/')
            return 0;
    }
    return 1;
}

static void vfsd_legacy_dispatch(const struct VfsdMsg *msg,
                                 struct VfsdReply *reply) {
    reply->result = -1;
    switch (msg->type) {
    case VFS_LEGACY_OPEN:
        /* /dev nodes are kernel-local special fds; existing TMPFS files
         * (previously created through VFS_OPEN_CREATE) open read/write. */
        if (legacy_known_dev(msg->path)) {
            reply->result = 3;
        } else {
            reply->result = legacy_tmpfs_path(msg->path, 0) ? 0 : -1;
        }
        break;
    case VFS_LEGACY_OPEN_CREATE:
    case VFS_LEGACY_MKDIR:
        reply->result = legacy_tmpfs_leaf_ok(msg->path) ? 0 : -1;
        break;
    case VFS_LEGACY_CLOSE:
    case VFS_LEGACY_FSTAT:
    case VFS_LEGACY_READ:
    case VFS_LEGACY_WRITE:
        reply->result = 0;
        break;
    case VFS_LEGACY_STAT:
        if (legacy_known_dev(msg->path) || legacy_dir_path(msg->path)) {
            reply->result = 0;
            reply->data0 = 0;
            reply->data1 = legacy_dir_path(msg->path) ? S_IFDIR : S_IFCHR;
        } else {
            int is_dir = 0;
            if (legacy_tmpfs_path(msg->path, &is_dir)) {
                reply->result = 0;
                reply->data0 = 0;
                reply->data1 = is_dir ? S_IFDIR : S_IFREG;
            } else {
                reply->result = -1;
            }
        }
        break;
    case VFS_LEGACY_UNLINK:
    case VFS_LEGACY_RMDIR:
        reply->result = legacy_tmpfs_path(msg->path, 0) ? 0 : -1;
        break;
    case VFS_LEGACY_MOUNT:
    case VFS_LEGACY_GETCWD:
    case VFS_LEGACY_READDIR:
        reply->result = -1;
        break;
    case VFS_LEGACY_CHDIR:
        reply->result = legacy_dir_path(msg->path) ? 0 : -1;
        break;
    default:
        reply->result = -1;
        break;
    }
}

static void reply_error(struct VfsRpc *rep, int neg_errno) {
    if (neg_errno < 0)
        rep->status = vfs_neg((unsigned)(-neg_errno));
    else
        rep->status = 0;
}

static int is_open_create(uint8_t flags) {
    return (flags & VFS_FLAG_OPEN_CREATE) != 0;
}

static void vfsd_handle_message(int rc, unsigned char *rbuf) {
        if (rc >= VFS_LEGACY_OPEN && rc <= VFS_LEGACY_OPEN_CREATE) {
            struct VfsdMsg lmsg;
            struct VfsdReply lrep;
            memset(&lmsg, 0, sizeof(lmsg));
            memset(&lrep, 0, sizeof(lrep));
            unsigned long got = (unsigned long)sizeof(lmsg) < 64
                                    ? (unsigned long)sizeof(lmsg)
                                    : 64;
            if ((unsigned long)sizeof(lmsg) < got)
                got = sizeof(lmsg);
            memcpy(&lmsg, rbuf, got);
            vfsd_legacy_dispatch(&lmsg, &lrep);
            ipc_send(lmsg.sender_id, 0, &lrep, sizeof(lrep), 0);
            return;
        }
        struct VfsRpc req;
        memset(&req, 0, sizeof(req));
        unsigned long copy = sizeof(req) < 48 ? sizeof(req) : 48;
        memcpy(&req, rbuf, copy);
        if ((unsigned long)rc != req.op) {
            /* Legacy-shaped message with an unknown type (e.g. op 999):
             * reply fail-closed -1 instead of dropping the sync sender. */
            struct VfsdMsg lmsg;
            struct VfsdReply lrep;
            memset(&lmsg, 0, sizeof(lmsg));
            memset(&lrep, 0, sizeof(lrep));
            memcpy(&lmsg, rbuf, sizeof(lmsg));
            if (lmsg.type == (uint64_t)rc) {
                vfsd_legacy_dispatch(&lmsg, &lrep);
                ipc_send(lmsg.sender_id, 0, &lrep, sizeof(lrep), 0);
            }
            return;
        }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);

        /* Epoch purge: drop open table + fault drills + channels. */
        if (req.epoch != g_epoch) {
            g_epoch = req.epoch;
            for (unsigned i = 0; i < VFS_MAX_OPEN; ++i)
                g_open[i].used = 0;
            for (unsigned i = 0; i < 7; ++i)
                g_fault_once[i] = 0;
            clear_channels();
            initrd_clear();
            fat32_clear_cache();
            ramdisk_clear_cache();
            g_header_seen = 0;
        }

        struct VfsRpc rep;
        memset(&rep, 0, sizeof(rep));
        rep.op = req.op;
        rep.epoch = req.epoch;
        rep.owner_id = req.owner_id;
        rep.owner_gen = req.owner_gen;
        /* Per-op status_op table: CAP_GET echoes the caller index; every
         * other replying op echoes req.op. CHANNEL_SERVICE never replies. */
        rep.status_op = (req.op == VFS_OP_CAP_GET)
                            ? req.status_op
                            : (uint16_t)req.op;
        g_stats.ops++;

        /* Window gate (ops 10..17,20,21,22,24; CHANNEL_SERVICE excluded). */
        int needs_window =
            (req.op >= VFS_OP_OPEN && req.op <= VFS_OP_UNLINK) ||
            req.op == VFS_OP_MKDIR || req.op == VFS_OP_RMDIR ||
            req.op == VFS_OP_CHANNEL_BIND || req.op == VFS_OP_RESOLVE;
        if (needs_window && g_win_va == 0) {
            rep.status = vfs_neg(VFS_ENOSYS);
            if (!((req.op == VFS_OP_CLOSE ||
                   req.op == VFS_OP_CHANNEL_SERVICE) &&
                  (req.flags & VFS_FLAG_NO_REPLY) != 0)) {
                ipc_send(req.owner_id, MSG_TYPE_REPLY, &rep, sizeof(rep), 0);
            }
            return;
        }
        if (req.op != VFS_OP_CAP_GET && !header_valid(req.epoch)) {
            rep.status = vfs_neg(VFS_ENOSYS);
            int nr_suppress =
                (req.op == VFS_OP_CLOSE ||
                 req.op == VFS_OP_CHANNEL_SERVICE) &&
                (req.flags & VFS_FLAG_NO_REPLY) != 0;
            if (!nr_suppress)
                ipc_send(req.owner_id, MSG_TYPE_REPLY, &rep, sizeof(rep), 0);
            return;
        }

        switch (req.op) {
        case VFS_OP_BIND: {
            struct VfsControlHeader *h = win_hdr();
            if (h == 0 || !header_valid(req.epoch)) {
                reply_error(&rep, -VFS_ENOSYS);
                break;
            }
            int alias_ok = 0;
            if (h->block_shared_phys == 0 && h->block_shared_pages == 0) {
                if (g_block_win_va != 0 ||
                    h->block_backend != BLK_BACKEND_NONE ||
                    h->block_sectors != 0) {
                    reply_error(&rep, -VFS_EIO);
                    break;
                }
                alias_ok = 0;
            } else {
                if (g_block_win_va == 0 ||
                    h->block_shared_pages != BLK_REGION_PAGES ||
                    h->block_shared_phys == 0) {
                    reply_error(&rep, -VFS_EIO);
                    break;
                }
                alias_ok = 1;
            }
            uint8_t mask = (uint8_t)((1U << VFS_BACKEND_TMPFS) |
                                     (1U << VFS_BACKEND_DEVFS) |
                                     (1U << VFS_BACKEND_PIPE) |
                                     (1U << VFS_BACKEND_PROCFS));
            if (initrd_parse() == 0)
                mask |= (uint8_t)(1U << VFS_BACKEND_INITRD);
            if (alias_ok && fat32_live(h))
                mask |= (uint8_t)(1U << VFS_BACKEND_FAT32);
            if (ramdisk_live(h))
                mask |= (uint8_t)(1U << VFS_BACKEND_RAMDISK);
            g_backend_mask = mask;
            rep.offset = req.offset;
            rep.size = mask;
            rep.status = 0;
            break;
        }
        case VFS_OP_CAP_GET: {
            int r = map_cap((unsigned)req.status_op,
                            (unsigned)req.flags, req.size, req.ino,
                            req.offset, req.epoch);
            rep.ino = req.ino;
            rep.offset = req.offset;
            rep.size = req.size;
            rep.flags = req.flags;
            rep.status_op = req.status_op;
            rep.status = r == 0 ? 0 : vfs_neg((unsigned)(-r));
            break;
        }
        case VFS_OP_RESOLVE: {
            unsigned b = (unsigned)req.offset;
            int fr = fault_gate(b);
            struct vfs_resolved r;
            char rel[64];
            int rr;
            if (fr != 0)
                rr = fr;
            else if (b >= 7)
                rr = -VFS_EINVAL;
            else
                rr = resolve_path(b, win_name(), &r, rel, sizeof(rel));
            if (rr != 0) {
                reply_error(&rep, rr);
                break;
            }
            rep.ino = (uint64_t)r.ino;
            rep.rsvd2 = (uint64_t)r.parent_ino;
            rep.offset = r.size;
            rep.size = (uint64_t)r.mode_type;
            rep.flags = (uint8_t)b;
            rep.status = 0;
            break;
        }
        case VFS_OP_OPEN: {
            unsigned b = (unsigned)req.offset;
            int fr = fault_gate(b);
            int rr = fr;
            struct vfs_resolved r;
            char rel[64];
            int have = 0;
            int created_slot = -1;
            if (rr == 0 && b >= 7)
                rr = -VFS_EINVAL;
            if (rr == 0 && is_open_create(req.flags)) {
                /* OPEN OpenCreate: create TMPFS file (absent target). */
                rr = normalize_rel(b, win_name(), rel, sizeof(rel));
                if (rr == 0) {
                    if (is_mount_root_path(win_name()) || rel[0] == '\0')
                        rr = -VFS_EEXIST;
                }
                if (rr == 0) {
                    int ex = 0;
                    if (b == VFS_BACKEND_TMPFS)
                        ex = tmpfs_find(rel);
                    else if (b == VFS_BACKEND_PIPE)
                        ex = pipe_find(rel);
                    if (ex >= 0)
                        rr = -VFS_EEXIST;
                }
                struct vfs_resolved pr;
                char parent_rel[64];
                if (rr == 0)
                    rr = resolve_parent_path(b, rel, &pr, parent_rel,
                                             sizeof(parent_rel));
                if (rr == 0 && (uint32_t)req.ino != 0 &&
                    pr.ino != (uint32_t)req.ino)
                    rr = -VFS_EAGAIN;
                if (rr == 0 && b != VFS_BACKEND_TMPFS)
                    rr = -VFS_EROFS;
                if (rr == 0) {
                    int slot = tmpfs_create(rel, 0, 0644);
                    if (slot < 0)
                        rr = slot;
                    else {
                        created_slot = slot;
                        resolve_rel(b, rel, &r);
                        have = 1;
                    }
                }
            } else if (rr == 0) {
                rr = resolve_path(b, win_name(), &r, rel, sizeof(rel));
                if (rr == 0) {
                    if ((uint32_t)req.ino != 0 &&
                        r.parent_ino != (uint32_t)req.ino)
                        rr = -VFS_EAGAIN;
                    else if ((uint32_t)req.rsvd2 != 0 &&
                             r.ino != (uint32_t)req.rsvd2)
                        rr = -VFS_EAGAIN;
                    else
                        have = 1;
                }
            }
            if (rr != 0 || !have) {
                reply_error(&rep, rr != 0 ? rr : -VFS_EIO);
                break;
            }
            uint64_t handle = open_resolved(b, &r);
            if (handle == 0) {
                if (created_slot >= 0 && created_slot < VFS_TMPFS_ENTRIES) {
                    g_tmpfs[created_slot].used = 0;
                    memset(&g_tmpfs[created_slot], 0,
                           sizeof(g_tmpfs[created_slot]));
                }
                reply_error(&rep, -VFS_ENFILE);
                break;
            }
            rep.ino = handle;
            rep.rsvd2 = (uint64_t)r.ino;
            rep.offset = r.size;
            rep.size = (uint64_t)r.perms;
            rep.flags = (uint8_t)b;
            rep.status = 0;
            break;
        }
        case VFS_OP_CLOSE: {
            unsigned b = 0;
            uint64_t base = 0, fsize = 0, fino = 0;
            int is_dir = 0;
            int slot = find_handle(req.ino, &b, &base, &fsize, &is_dir,
                                   &fino);
            if (b == VFS_BACKEND_FAT32)
                fat32_unregister_handle(req.ino);
            if (slot < 0 && (b == VFS_BACKEND_TMPFS ||
                             b == VFS_BACKEND_PIPE)) {
                rep.status = vfs_neg(VFS_ENOENT);
            } else {
                if (slot >= 0)
                    g_open[(unsigned)slot].used = 0;
                rep.status = 0;
            }
            rep.ino = req.ino;
            break;
        }
        case VFS_OP_STAT: {
            unsigned b = (unsigned)req.offset;
            int fr = fault_gate(b);
            struct vfs_resolved r;
            char rel[64];
            int rr;
            if (fr != 0)
                rr = fr;
            else if (b >= 7)
                rr = -VFS_EINVAL;
            else
                rr = resolve_path(b, win_name(), &r, rel, sizeof(rel));
            if (rr == 0 && (uint32_t)req.ino != 0 &&
                r.ino != (uint32_t)req.ino)
                rr = -VFS_EAGAIN;
            if (rr != 0) {
                reply_error(&rep, rr);
                break;
            }
            rep.offset = r.size;
            rep.size = (uint64_t)r.perms;
            rep.rsvd2 = (uint64_t)r.ino;
            rep.flags = (uint8_t)b;
            rep.status = 0;
            break;
        }
        case VFS_OP_READDIR: {
            unsigned b = (unsigned)req.offset;
            int fr = fault_gate(b);
            int rr = fr;
            uint64_t next = req.ino;
            char entry[VFS_MAX_NAME];
            int have = 0;
            if (rr == 0 && b >= 7)
                rr = -VFS_EINVAL;
            if (rr == 0) {
                rr = readdir_backend(b, win_name(), next, &next, entry);
                if (rr == 0)
                    have = 1;
                else if (rr == 1)
                    have = 0;
            }
            if (rr < 0) {
                reply_error(&rep, rr);
                break;
            }
            if (have) {
                unsigned char *w = win_data();
                for (unsigned i = 0; i < VFS_MAX_NAME; ++i) {
                    w[i] = (unsigned char)entry[i];
                    if (entry[i] == '\0')
                        break;
                }
                rep.ino = next;
                rep.size = 0;
            } else {
                rep.ino = next;
                rep.size = 1;
            }
            rep.flags = (uint8_t)b;
            rep.status = 0;
            break;
        }
        case VFS_OP_CREATE:
        case VFS_OP_MKDIR: {
            unsigned b = (unsigned)req.offset;
            int fr = fault_gate(b);
            int rr = fr;
            int is_mkdir = req.op == VFS_OP_MKDIR;
            char rel[64];
            if (rr == 0 && b >= 7)
                rr = -VFS_EINVAL;
            if (rr == 0)
                rr = normalize_rel(b, win_name(), rel, sizeof(rel));
            if (rr == 0 && (is_mount_root_path(win_name()) ||
                            rel[0] == '\0'))
                rr = -VFS_EEXIST;
            if (rr == 0 && b != VFS_BACKEND_TMPFS &&
                !(req.op == VFS_OP_CREATE && b == VFS_BACKEND_PIPE))
                rr = b == VFS_BACKEND_TMPFS ? -VFS_EIO : -VFS_EROFS;
            struct vfs_resolved pr;
            char parent_rel[64];
            if (rr == 0)
                rr = resolve_parent_path(b, rel, &pr, parent_rel,
                                         sizeof(parent_rel));
            if (rr == 0 && (uint32_t)req.rsvd2 != 0 &&
                pr.ino != (uint32_t)req.rsvd2)
                rr = -VFS_EAGAIN;
            if (rr == 0 && (uint32_t)req.ino != 0) {
                struct vfs_resolved tr;
                if (resolve_rel(b, rel, &tr) == 0 &&
                    tr.ino != (uint32_t)req.ino)
                    rr = -VFS_EAGAIN;
            }
            if (rr == 0) {
                if (is_mkdir) {
                    int slot = tmpfs_create(rel, 1,
                                            (uint32_t)req.size & 07777U);
                    if (slot < 0)
                        rr = slot;
                    else {
                        rep.ino = 0x60000U + (uint32_t)slot;
                        rep.rsvd2 = pr.ino;
                    }
                } else if (b == VFS_BACKEND_TMPFS) {
                    int slot = tmpfs_create(rel, 0,
                                            (uint32_t)req.size & 07777U);
                    if (slot < 0)
                        rr = slot;
                    else {
                        rep.ino = 0x60000U + (uint32_t)slot;
                        rep.rsvd2 = pr.ino;
                    }
                } else {
                    int slot = pipe_create(rel);
                    if (slot < 0)
                        rr = slot;
                    else {
                        rep.ino = 0x70000U + (uint32_t)slot;
                        rep.rsvd2 = pr.ino;
                    }
                }
            }
            if (rr != 0)
                reply_error(&rep, rr);
            rep.flags = (uint8_t)b;
            break;
        }
        case VFS_OP_UNLINK:
        case VFS_OP_RMDIR: {
            unsigned b = (unsigned)req.offset;
            int fr = fault_gate(b);
            int rr = fr;
            int is_rmdir = req.op == VFS_OP_RMDIR;
            char rel[64];
            if (rr == 0 && b >= 7)
                rr = -VFS_EINVAL;
            if (rr == 0 && is_mount_root_path(win_name()))
                rr = -VFS_EBUSY;
            if (rr == 0)
                rr = normalize_rel(b, win_name(), rel, sizeof(rel));
            if (rr == 0 && rel[0] == '\0')
                rr = -VFS_EBUSY;
            if (rr == 0 && b != VFS_BACKEND_TMPFS &&
                !(req.op == VFS_OP_UNLINK && b == VFS_BACKEND_PIPE))
                rr = -VFS_EROFS;
            struct vfs_resolved r;
            if (rr == 0)
                rr = resolve_rel(b, rel, &r);
            if (rr == 0 && (uint32_t)req.ino != 0 &&
                r.ino != (uint32_t)req.ino)
                rr = -VFS_EAGAIN;
            if (rr == 0 && (uint32_t)req.rsvd2 != 0 &&
                r.parent_ino != (uint32_t)req.rsvd2)
                rr = -VFS_EAGAIN;
            if (rr == 0) {
                if (is_rmdir) {
                    if (!r.is_dir)
                        rr = -VFS_ENOTDIR;
                    else if (tmpfs_has_children(rel))
                        rr = -VFS_ENOTEMPTY;
                    else {
                        g_tmpfs[r.slot].used = 0;
                        memset(&g_tmpfs[r.slot], 0,
                               sizeof(g_tmpfs[r.slot]));
                    }
                } else if (r.is_dir) {
                    rr = -VFS_EISDIR;
                } else if (b == VFS_BACKEND_TMPFS) {
                    g_tmpfs[r.slot].used = 0;
                    memset(&g_tmpfs[r.slot], 0, sizeof(g_tmpfs[r.slot]));
                } else {
                    g_pipes[r.slot].used = 0;
                    memset(&g_pipes[r.slot], 0, sizeof(g_pipes[r.slot]));
                }
            }
            if (rr != 0) {
                reply_error(&rep, rr);
            } else {
                rep.ino = (uint64_t)r.ino;
                rep.rsvd2 = (uint64_t)r.parent_ino;
                rep.flags = (uint8_t)b;
                rep.status = 0;
            }
            break;
        }
        case VFS_OP_READ: {
            unsigned b;
            uint64_t base;
            uint64_t fsize = 0;
            uint64_t fino = 0;
            int is_dir = 0;
            int slot = find_handle(req.ino, &b, &base, &fsize, &is_dir,
                                   &fino);
            (void)fsize;
            (void)fino;
            int fr = fault_gate(b > 6 ? 7 : b);
            if (fr != 0) {
                reply_error(&rep, fr);
                rep.ino = req.ino;
                break;
            }
            if (is_dir) {
                reply_error(&rep, -VFS_EISDIR);
                rep.ino = req.ino;
                break;
            }
            if (b > 6 || req.offset + req.size < req.offset ||
                req.size > VFS_DATA_SIZE) {
                reply_error(&rep, -VFS_EINVAL);
                rep.ino = req.ino;
                break;
            }
            if (b == VFS_BACKEND_TMPFS) {
                if (slot < 0 || base >= VFS_TMPFS_ENTRIES ||
                    !g_tmpfs[base].used ||
                    req.offset > g_tmpfs[base].size) {
                    reply_error(&rep, -VFS_EINVAL);
                } else {
                    uint64_t n = g_tmpfs[base].size - req.offset;
                    if (n > req.size)
                        n = req.size;
                    for (uint64_t i = 0; i < n; ++i)
                        win_data()[i] =
                            g_tmpfs[base].data[req.offset + i];
                    g_stats.bytes += n;
                    rep.size = n;
                }
            } else if (b == VFS_BACKEND_PIPE) {
                if (slot < 0 || base >= VFS_PIPES || !g_pipes[base].used) {
                    reply_error(&rep, -VFS_EINVAL);
                } else if (g_pipes[base].count == 0) {
                    rep.size = 0;
                } else {
                    uint64_t n = g_pipes[base].count;
                    if (n > req.size)
                        n = req.size;
                    for (uint64_t i = 0; i < n; ++i) {
                        win_data()[i] =
                            g_pipes[base].data[g_pipes[base].head];
                        g_pipes[base].head =
                            (g_pipes[base].head + 1) % VFS_PIPE_SIZE;
                        g_pipes[base].count--;
                    }
                    g_stats.bytes += n;
                    rep.size = n;
                }
            } else if (b == VFS_BACKEND_PROCFS) {
                uint64_t len = 0;
                int vr = validate_procfs((unsigned)base, &len);
                if (vr != 0) {
                    reply_error(&rep, vr);
                } else if (req.offset > len) {
                    reply_error(&rep, -VFS_EINVAL);
                } else {
                    uint64_t n = len - req.offset;
                    if (n > req.size)
                        n = req.size;
                    if (req.offset != 0) {
                        for (uint64_t i = 0; i < n; ++i)
                            win_data()[i] =
                                win_data()[req.offset + i];
                    }
                    g_stats.bytes += n;
                    rep.size = n;
                }
            } else if (b == VFS_BACKEND_INITRD) {
                uint64_t data_off = (base >> 32) & 0xFFFFFFULL;
                uint64_t size = base & 0xFFFFFFFFULL;
                int pr = initrd_parse();
                if (pr != 0) {
                    reply_error(&rep, pr);
                } else if (req.offset > size) {
                    reply_error(&rep, -VFS_EINVAL);
                } else {
                    uint64_t n = size - req.offset;
                    if (n > req.size)
                        n = req.size;
                    if (n != 0 &&
                        initrd_copy(data_off + req.offset, win_data(), n) !=
                            0) {
                        reply_error(&rep, -VFS_EIO);
                    } else {
                        g_stats.bytes += n;
                        rep.size = n;
                    }
                }
            } else if (b == VFS_BACKEND_FAT32) {
                uint32_t cluster = (uint32_t)((base >> 32) & 0xFFFFFFULL);
                uint64_t size = base & 0xFFFFFFFFULL;
                if (!fat32_handle_valid(req.ino)) {
                    reply_error(&rep, -VFS_EIO);
                } else if (fat32_build_root() != 0) {
                    reply_error(&rep, -VFS_EIO);
                } else {
                    int got = fat32_chain_read(cluster, size, req.offset,
                                               req.size, win_data());
                    if (got < 0) {
                        reply_error(&rep, got);
                    } else {
                        g_stats.bytes += (uint64_t)got;
                        rep.size = (uint64_t)got;
                    }
                }
            } else if (b == VFS_BACKEND_RAMDISK) {
                uint64_t start_block = (base >> 32) & 0xFFFFFFULL;
                uint64_t size = base & 0xFFFFFFFFULL;
                int rc = ramdisk_ensure_cache();
                if (rc != 0) {
                    reply_error(&rep, rc);
                } else {
                    int got = ramdisk_read_span(start_block, size,
                                                req.offset, req.size,
                                                win_data());
                    if (got < 0) {
                        reply_error(&rep, got);
                    } else {
                        g_stats.bytes += (uint64_t)got;
                        rep.size = (uint64_t)got;
                    }
                }
            } else if (b == VFS_BACKEND_DEVFS) {
                reply_error(&rep, -VFS_ENOSYS);
            } else {
                reply_error(&rep, -VFS_EINVAL);
            }
            rep.ino = req.ino;
            stats_publish();
            break;
        }
        case VFS_OP_WRITE: {
            unsigned b;
            uint64_t base;
            uint64_t fsize = 0;
            uint64_t fino = 0;
            int is_dir = 0;
            int slot = find_handle(req.ino, &b, &base, &fsize, &is_dir,
                                   &fino);
            (void)fsize;
            (void)slot;
            int fr = fault_gate(b > 6 ? 7 : b);
            if (fr != 0) {
                reply_error(&rep, fr);
                rep.ino = req.ino;
                break;
            }
            if (req.size > VFS_DATA_SIZE || is_dir) {
                reply_error(&rep, -VFS_EINVAL);
                rep.ino = req.ino;
                break;
            }
            if (b == VFS_BACKEND_TMPFS) {
                if (slot < 0 || base >= VFS_TMPFS_ENTRIES ||
                    !g_tmpfs[base].used ||
                    req.offset > VFS_TMPFS_SIZE ||
                    req.size > VFS_TMPFS_SIZE - req.offset) {
                    reply_error(&rep, -VFS_ENOSPC);
                } else {
                    for (uint64_t i = 0; i < req.size; ++i)
                        g_tmpfs[base].data[req.offset + i] =
                            win_data()[i];
                    if (req.offset + req.size > g_tmpfs[base].size)
                        g_tmpfs[base].size = req.offset + req.size;
                    g_stats.bytes += req.size;
                    rep.size = req.size;
                }
            } else if (b == VFS_BACKEND_PIPE) {
                if (slot < 0 || base >= VFS_PIPES || !g_pipes[base].used) {
                    reply_error(&rep, -VFS_EINVAL);
                } else {
                    uint64_t room = VFS_PIPE_SIZE - g_pipes[base].count;
                    if (req.size > room) {
                        reply_error(&rep, -VFS_ENOSPC);
                    } else {
                        for (uint64_t i = 0; i < req.size; ++i) {
                            unsigned t =
                                (g_pipes[base].head +
                                 g_pipes[base].count) %
                                VFS_PIPE_SIZE;
                            g_pipes[base].data[t] = win_data()[i];
                            g_pipes[base].count++;
                        }
                        g_stats.bytes += req.size;
                        rep.size = req.size;
                    }
                }
            } else {
                reply_error(&rep, -VFS_EROFS);
            }
            rep.ino = req.ino;
            stats_publish();
            break;
        }
        case VFS_OP_CHANNEL_BIND: {
            unsigned slot = (unsigned)req.flags & 0xFU;
            int rr = 0;
            if (slot >= VFS_MAX_CHANNELS || req.rsvd != 0 ||
                (req.flags & ~0x0FU) != 0 || req.offset != VFS_CHANNEL_SIZE ||
                req.ino == 0 || req.size == 0 ||
                req.size == (uint64_t)-1) {
                rr = -VFS_EINVAL;
            }
            unsigned long va = 0;
            if (rr == 0) {
                unmap_channel(slot);
                long mapped = __syscall5(SYS_FRAME_MAP, (long)req.size, 0,
                                         0, 0);
                if (mapped <= 0)
                    rr = -VFS_EIO;
                else
                    va = (unsigned long)mapped;
            }
            if (rr == 0) {
                unsigned char *base = (unsigned char *)va;
                struct VfsRingHeader *rh =
                    (struct VfsRingHeader *)(base + VFS_CH_REQ_HDR_OFF);
                struct VfsRingHeader *chdr =
                    (struct VfsRingHeader *)(base + VFS_CH_CPL_HDR_OFF);
                struct VfsChannelHeader *ch =
                    (struct VfsChannelHeader *)(base + VFS_CH_HDR_OFF);
                uint32_t gen = req.rsvd2;
                if (!ring_header_ok(rh, req.epoch) ||
                    !ring_header_ok(chdr, req.epoch) ||
                    !chan_header_ok(ch, req.epoch, gen) ||
                    (rh->head % VFS_CH_ELEM_SIZE) != 0 ||
                    (rh->tail % VFS_CH_ELEM_SIZE) != 0 ||
                    (chdr->head % VFS_CH_ELEM_SIZE) != 0 ||
                    (chdr->tail % VFS_CH_ELEM_SIZE) != 0 ||
                    rh->head < rh->tail ||
                    (rh->head - rh->tail) > VFS_CH_RING_CAP ||
                    chdr->head < chdr->tail ||
                    (chdr->head - chdr->tail) > VFS_CH_RING_CAP) {
                    rr = -VFS_EIO;
                } else {
                    g_chan[slot].used = 1;
                    g_chan[slot].gen = gen;
                    g_chan[slot].epoch = req.epoch;
                    g_chan[slot].va = va;
                    g_chan[slot].phys = req.ino;
                    g_chan[slot].pd_handle = ch->pd_handle;
                    rep.flags = req.flags;
                    rep.ino = req.ino;
                    rep.offset = req.offset;
                    rep.size = req.size;
                    rep.rsvd = req.rsvd;
                    rep.rsvd2 = req.rsvd2;
                    rep.status = 0;
                }
            }
            if (rr != 0) {
                if (va != 0) {
                    __syscall5(SYS_FRAME_UNMAP, (long)va, 0, 0, 0);
                }
                memset(&g_chan[slot], 0, sizeof(g_chan[slot]));
                reply_error(&rep, rr);
            }
            break;
        }
        case VFS_OP_CHANNEL_SERVICE: {
            /* Ordered service / empty-wake no-op; never touches window,
             * never replies (op-scoped NO_REPLY). */
            channel_service((unsigned)req.ino,
                            (uint32_t)req.offset,
                            req.epoch, req.owner_id);
            break;
        }
        case VFS_OP_BACKEND_STATUS:
            stats_publish();
            rep.offset = req.offset;
            rep.status = 0;
            break;
        case VFS_OP_INJECT_BACKEND_FAULT: {
            unsigned b = (unsigned)req.offset;
            if (b < 7) {
                g_fault_once[b] = 1;
                rep.status = 0;
            } else {
                rep.status = vfs_neg(VFS_EINVAL);
            }
            break;
        }
        case VFS_OP_INITRD:
        case VFS_OP_FAT32:
        case VFS_OP_TMPFS:
        case VFS_OP_DEVFS:
        case VFS_OP_PIPE:
        case VFS_OP_RAMDISK:
        case VFS_OP_PROCFS_RENDER: {
            unsigned b = (unsigned)(req.op - VFS_OP_INITRD);
            if (b == 7)
                b = 6;
            int fr = fault_gate(b > 6 ? 7 : b);
            if (fr != 0) {
                reply_error(&rep, fr);
            } else if (b < 7 && (g_backend_mask & (1U << b))) {
                rep.status = 0;
            } else {
                rep.status = vfs_neg(VFS_ENOSYS);
            }
            break;
        }
        case VFS_OP_INJECT_CORRUPT:
            g_corrupt_once = 1;
            rep.status = 0;
            break;
        case VFS_OP_TEST_WINDOW_DROP:
            /* Issue #517 QE seam: emulate a fresh PD with no mapped window
             * (g_win_va == 0); window-gated ops then reply -ENOSYS until the
             * next CAP_GET remaps the shared window. */
            g_win_va = 0;
            g_win_phys = 0;
            rep.status = 0;
            break;
        default:
            rep.status = vfs_neg(VFS_ENOSYS);
            if (g_corrupt_once) {
                rep.status = vfs_neg(VFS_EIO);
                g_corrupt_once = 0;
            }
            break;
        }

        /* Op-scoped NO_REPLY suppression (CLOSE/CHANNEL_SERVICE only). */
        int suppress =
            (req.op == VFS_OP_CLOSE || req.op == VFS_OP_CHANNEL_SERVICE) &&
            (req.flags & VFS_FLAG_NO_REPLY) != 0;
        if (!suppress) {
            ipc_send(req.owner_id, MSG_TYPE_REPLY, &rep, sizeof(rep), 0);
        }
        if (req.op != VFS_OP_CHANNEL_SERVICE && g_win_va != 0)
            stats_publish();
}

int main(void) {
    (void)getpid();
    for (unsigned i = 0; i < 7; ++i)
        g_fault_once[i] = 0;
    g_corrupt_once = 0;
    g_stats.magic = 0;
    g_stats.version = 1;
    pending_reset();
    ipc_send(1, MSG_DAEMON_READY, NULL, 0, 0);

    for (;;) {
        int rc = 0;
        unsigned char rbuf[64];
        memset(rbuf, 0, sizeof(rbuf));
        if (!pending_pop(&rc, rbuf)) {
            rc = ipc_recv(rbuf, sizeof(rbuf));
            if (rc < 0)
                continue;
        }
        vfsd_handle_message(rc, rbuf);
    }
    return 0;
}
