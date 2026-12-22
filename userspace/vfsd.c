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

/* TMPFS arena: 8 entries x 16 KiB (4 x 4 KiB ring chunks; flat paths). */
#define VFS_TMPFS_ENTRIES 8
#define VFS_TMPFS_SIZE 16384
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
        unsigned char *w = win_data();
        if (w == 0)
            return -VFS_ENOSYS;
        struct vfs_cpio_idx *t = (struct vfs_cpio_idx *)w;
        unsigned max = (unsigned)(VFS_DATA_SIZE / sizeof(struct vfs_cpio_idx));
        for (unsigned i = 0; i < max; ++i) {
            if (t[i].name[0] == '\0')
                break;
            if (!match_path(t[i].name, rel))
                continue;
            out->locator = t[i].data_off;
            out->size = t[i].size;
            out->mode_type = t[i].mode;
            out->type_bits = type_from_cpio_mode(t[i].mode);
            out->perms = t[i].mode & 0777U;
            out->is_dir = out->type_bits == 0x4000U ? 1 : 0;
            out->ino = 0x10000U + i;
            out->parent_ino = 1;
            out->slot = (int)i;
            return 0;
        }
        return -VFS_ENOENT;
    }
    if (backend == VFS_BACKEND_FAT32) {
        if (strchr(rel, '/') != 0)
            return -VFS_ENOTDIR;
        unsigned char *w = win_data();
        if (w == 0)
            return -VFS_ENOSYS;
        if (w[510] != 0x55 || w[511] != 0xAA)
            return -VFS_EIO;
        unsigned maxe = (unsigned)((VFS_DATA_SIZE - 512) / 32);
        char want[16];
        unsigned n = 0;
        for (const char *p = rel; *p != '\0' && n < 15; ++p) {
            char c = *p;
            if (c >= 'a' && c <= 'z')
                c = (char)(c - 'a' + 'A');
            want[n++] = c;
        }
        want[n] = '\0';
        for (unsigned i = 0; i < maxe; ++i) {
            unsigned char *e = w + 512 + i * 32;
            if (e[0] == 0x00)
                break;
            if (e[0] == 0xE5)
                continue;
            if ((e[11] & 0x08) != 0)
                continue;
            char name[16];
            fat83(name, e);
            if (!match_name(name, want))
                continue;
            uint32_t lo = (uint32_t)e[26] | ((uint32_t)e[27] << 8);
            uint32_t hi = (uint32_t)e[20] | ((uint32_t)e[21] << 8);
            uint32_t clus = lo | (hi << 16);
            uint32_t sz = (uint32_t)e[28] | ((uint32_t)e[29] << 8) |
                          ((uint32_t)e[30] << 16) | ((uint32_t)e[31] << 24);
            out->locator = clus;
            out->size = sz;
            out->is_dir = (e[11] & 0x10) != 0 ? 1 : 0;
            out->perms = 0644U;
            out->type_bits = out->is_dir ? 0x4000U : 0x8000U;
            out->mode_type = out->type_bits | out->perms;
            out->ino = 0x20000U + i;
            out->parent_ino = 2;
            out->slot = (int)i;
            return 0;
        }
        return -VFS_ENOENT;
    }
    if (backend == VFS_BACKEND_RAMDISK) {
        if (strchr(rel, '/') != 0)
            return -VFS_ENOTDIR;
        unsigned char *w = win_data();
        if (w == 0)
            return -VFS_ENOSYS;
        uint64_t magic = 0;
        for (unsigned i = 0; i < 8; ++i)
            magic |= ((uint64_t)w[i]) << (i * 8);
        if (magic != RDSB_MAGIC)
            return -VFS_EIO;
        uint64_t ver = 0;
        for (unsigned i = 8; i < 16; ++i)
            ver |= ((uint64_t)w[i]) << ((i - 8) * 8);
        if (ver != RDSB_VERSION)
            return -VFS_EIO;
        struct vfs_rd_entry *ents = (struct vfs_rd_entry *)(w + 512);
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
        unsigned char *w = win_data();
        if (w == 0)
            return -VFS_ENOSYS;
        struct vfs_cpio_idx *t = (struct vfs_cpio_idx *)w;
        unsigned max = (unsigned)(VFS_DATA_SIZE / sizeof(struct vfs_cpio_idx));
        for (unsigned i = (unsigned)next; i < max; ++i) {
            if (t[i].name[0] == '\0')
                break;
            const char *nm = skip_lead(t[i].name);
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
            for (unsigned j = 0; j < i; ++j) {
                if (t[j].name[0] == '\0')
                    break;
                const char *jm = skip_lead(t[j].name);
                if (strlen(jm) >= clen && memcmp(jm, comp, clen) == 0 &&
                    (jm[clen] == '\0' || jm[clen] == '/')) {
                    dup = 1;
                    break;
                }
            }
            if (dup)
                continue;
            copy_cstr(name_out, VFS_MAX_NAME, comp);
            *next_out = i + 1;
            return 0;
        }
        *next_out = next;
        return 1;
    }
    if (backend == VFS_BACKEND_FAT32) {
        if (rel[0] != '\0')
            return -VFS_ENOTDIR;
        unsigned char *w = win_data();
        if (w == 0)
            return -VFS_ENOSYS;
        if (w[510] != 0x55 || w[511] != 0xAA)
            return -VFS_EIO;
        unsigned maxe = (unsigned)((VFS_DATA_SIZE - 512) / 32);
        for (unsigned i = (unsigned)next; i < maxe; ++i) {
            unsigned char *e = w + 512 + i * 32;
            if (e[0] == 0x00)
                break;
            if (e[0] == 0xE5 || (e[11] & 0x08) != 0)
                continue;
            char name[16];
            fat83(name, e);
            if (name[0] == '\0' || strcmp(name, ".") == 0 ||
                strcmp(name, "..") == 0)
                continue;
            copy_cstr(name_out, VFS_MAX_NAME, name);
            *next_out = i + 1;
            return 0;
        }
        *next_out = next;
        return 1;
    }
    if (backend == VFS_BACKEND_RAMDISK) {
        if (rel[0] != '\0')
            return -VFS_ENOTDIR;
        unsigned char *w = win_data();
        if (w == 0)
            return -VFS_ENOSYS;
        struct vfs_rd_entry *ents = (struct vfs_rd_entry *)(w + 512);
        for (unsigned i = (unsigned)next; i < 50; ++i) {
            if (ents[i].name[0] == '\0' ||
                (ents[i].flags & RD_ENTRY_VALID) == 0)
                continue;
            const char *nm = skip_lead(ents[i].name);
            if (nm[0] == '\0')
                continue;
            copy_cstr(name_out, VFS_MAX_NAME, nm);
            *next_out = i + 1;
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
        return packed;
    }
    if (backend == VFS_BACKEND_PROCFS || backend == VFS_BACKEND_DEVFS) {
        return ((uint64_t)backend << 56) | (r->locator & 0x00FFFFFFFFFFFFFFULL);
    }
    return 0;
}

static int map_cap(unsigned idx, unsigned kind, unsigned long handle,
                   unsigned long phys, unsigned long size) {
    if (idx >= VFS_MAX_CAPS || handle == 0 ||
        handle == (unsigned long)-1)
        return -VFS_EINVAL;
    if (kind != 6)
        return -VFS_EINVAL;
    if (g_caps[idx].mapped) {
        unsigned long old_va = g_caps[idx].va;
        if (old_va != 0) {
            __syscall5(SYS_FRAME_UNMAP, (long)old_va, 0, 0, 0);
            if (g_win_va == old_va)
                g_win_va = 0;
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
    if (kind == 6 && idx == 0) {
        /* Control window is SDF row index 0 (TAG_VFS_CONTROL); initrd
         * chunk caps (idx 1..3, TAG_VFS_INITRD_CHUNK) stay in g_caps. */
        g_win_va = g_caps[idx].va;
        g_win_phys = phys;
        stats_publish();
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

static void vfsd_legacy_dispatch(const struct VfsdMsg *msg,
                                 struct VfsdReply *reply) {
    reply->result = -1;
    switch (msg->type) {
    case VFS_LEGACY_OPEN:
        /* Authorization-only: /dev nodes are kernel-local special fds. */
        reply->result = legacy_known_dev(msg->path) ? 3 : -1;
        break;
    case VFS_LEGACY_OPEN_CREATE: {
        /* Issue #341 scratch policy: bare leaf directly under /tmp/. */
        const char *p = msg->path;
        if (p[0] != '/' || p[1] != 't' || p[2] != 'm' || p[3] != 'p' ||
            p[4] != '/' || p[5] == '\0' || p[5] == '.') {
            reply->result = -1;
            break;
        }
        int ok = 1;
        for (int i = 6; p[i] != '\0'; ++i) {
            if (p[i] == '/') {
                ok = 0;
                break;
            }
        }
        reply->result = ok ? 0 : -1;
        break;
    }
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
            reply->result = -1;
        }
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

int main(void) {
    (void)getpid();
    for (unsigned i = 0; i < 7; ++i)
        g_fault_once[i] = 0;
    g_corrupt_once = 0;
    g_stats.magic = 0;
    g_stats.version = 1;
    ipc_send(1, MSG_DAEMON_READY, NULL, 0, 0);

    static unsigned char rbuf[64];
    for (;;) {
        int rc = ipc_recv(rbuf, sizeof(rbuf));
        if (rc < 0)
            continue;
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
            continue;
        }
        struct VfsRpc req;
        memset(&req, 0, sizeof(req));
        unsigned long copy = sizeof(req) < 48 ? sizeof(req) : 48;
        memcpy(&req, rbuf, copy);
        if ((unsigned long)rc != req.op)
            continue;

        /* Epoch purge: drop open table + fault drills + channels. */
        if (req.epoch != g_epoch) {
            g_epoch = req.epoch;
            for (unsigned i = 0; i < VFS_MAX_OPEN; ++i)
                g_open[i].used = 0;
            for (unsigned i = 0; i < 7; ++i)
                g_fault_once[i] = 0;
            clear_channels();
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
            continue;
        }

        switch (req.op) {
        case VFS_OP_BIND:
            rep.offset = req.offset;
            rep.size = g_backend_mask;
            rep.status = 0;
            break;
        case VFS_OP_CAP_GET: {
            int r = map_cap((unsigned)req.status_op,
                            (unsigned)req.flags, req.size, req.ino,
                            req.offset);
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
                        win_data()[i] = g_tmpfs[base].data[req.offset + i];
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
                        win_data()[i] = g_pipes[base]
                                            .data[g_pipes[base].head];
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
            } else if (b == VFS_BACKEND_DEVFS) {
                reply_error(&rep, -VFS_ENOSYS);
            } else {
                g_stats.bytes += req.size;
                rep.size = req.size;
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
                reply_error(&rep, -VFS_ENOSYS);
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
    return 0;
}
