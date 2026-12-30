#ifndef NEXIOS_DRIVER_PD_H
#define NEXIOS_DRIVER_PD_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <ipc.h>

#define MSG_DAEMON_READY 0xF0000001
#define MSG_TYPE_REPLY 0xF0000002
/* #750 driver-PD idle backoff + ring wake message (positive int so the
 * PD's `rc != req.op` guard ignores it and the loop head drains the ring/
 * device).  Distinct from RPC ops 0..13 and the 0xF000000x daemon types. */
#define MSG_TYPE_PD_WAKE 0x40000010UL
#define DRV_RECV_IDLE_WAIT_TICKS 99UL
#define DRV_IRQ_POLL_TICKS 1UL
#define DRV_IDLE_BOUND_TICKS 100UL

typedef enum {
    DRV_OP_BIND = 0,
    DRV_OP_READ = 1,
    DRV_OP_WRITE = 2,
    DRV_OP_POLL = 3,
    DRV_OP_MODE_SET = 4,
    DRV_OP_PRESENT = 5,
    DRV_OP_MAP_SHM = 6,
    /* Console PD (issue #51): raw status-page mapping + render mode. */
    DRV_OP_MAP_STATUS = 7,
    DRV_OP_CONSOLE_MODE = 8,
    /* Console PD scanout grant as a frame pin (RAM-backed scanouts —
     * SYS_MMIO_MAP refuses RAM, SYS_FRAME_MAP refuses kernel pages, so
     * the kind follows the backing; see Framebuffer::scanout_ram_backed).
     * Same payload shape as DRV_OP_BIND, chunk index in `flags`. */
    DRV_OP_BIND_FRAME = 9,
    /* RTC PD (issue #194): epoch feed rendezvous + polled wall-clock read.
     * Fresh numbers (>= 10): the shared one-byte op field already defines
     * WRITE=2, POLL=3 (driver_pds.hpp), so 2/3 would collide. */
    DRV_OP_RTC_EPOCH = 10,
    DRV_OP_RTC_READ = 11,
    /* #476 S1: tagged multi-cap BIND_CAP descriptor + bounded flush/ack. */
    DRV_OP_BIND_CAP = 12,
    DRV_OP_FLUSH = 13,
    DRV_OP_INJECT_FAULT = 240,
} drv_op_t;

struct DriverRpc {
    uint8_t op;
    uint8_t flags;
    uint16_t rsvd;
    uint32_t epoch;
    uint32_t owner_id;
    uint32_t owner_gen;
    uint64_t arg0;
    uint64_t arg1;
    uint64_t arg2;
    uint16_t status_op;
    uint16_t status;
    uint32_t rsvd2;
};

/* #476 S0 cap-tag vocabulary: mirrors kernel CapTag in
 * src/kernel/task/boot_sdf.hpp byte-for-byte.  BIND_CAP descriptors carry
 * the tag so PDs parse capabilities by purpose rather than fixed index. */
enum drv_cap_tag {
    DRV_CAP_TAG_NONE = 0,
    DRV_CAP_TAG_SERIAL_UART = 1,
    DRV_CAP_TAG_SERIAL_TX = 2,
    DRV_CAP_TAG_SERIAL_RX = 3,
    DRV_CAP_TAG_KBD_IRQ = 4,
    DRV_CAP_TAG_KBD_MMIO = 5,
    DRV_CAP_TAG_KBD_INPUT = 6,
    DRV_CAP_TAG_RTC_MMIO = 7,
    DRV_CAP_TAG_RTC_IRQ = 8,
    DRV_CAP_TAG_CONSOLE_RING = 9,
    DRV_CAP_TAG_CONSOLE_STATUS = 10,
    DRV_CAP_TAG_SCANOUT = 11,
    DRV_CAP_TAG_VIRTIO_MMIO = 12,
    DRV_CAP_TAG_VIRTIO_IRQ = 13,
    DRV_CAP_TAG_FWCFG_MMIO = 14,
    DRV_CAP_TAG_DMA_REGION = 15,
    DRV_CAP_TAG_VFS_CONTROL = 16,
    DRV_CAP_TAG_VFS_INITRD_CHUNK = 17,
    DRV_CAP_TAG_BLOCK_SHARED = 18,
    DRV_CAP_TAG_BLOCK_MMIO = 19,
    DRV_CAP_TAG_BLOCK_IRQ = 20,
    DRV_CAP_TAG_NET_MMIO = 21,
    DRV_CAP_TAG_NET_IRQ = 22,
    DRV_CAP_TAG_NET_DMA = 23,
    DRV_CAP_TAG_NET_RX_RING = 24,
    DRV_CAP_TAG_NET_TX_RING = 25,
    DRV_CAP_TAG_NET_SHARED_WINDOW = 26,
    DRV_CAP_TAG_VFS_BLOCK_SHARED = 27, /* VFSD row: 1-page FRAME alias to
                                        * the block shared data page */
    DRV_CAP_TAG_MEM_DOORBELL = 28,
    DRV_CAP_TAG_MEM_PRESSURE_EP = 29,
    DRV_CAP_TAG_MEM_MAP_PAGE = 30,
    DRV_CAP_TAG_MEM_CLIENT_CNODE = 31,
};

/* #476 S1 tagged multi-cap BIND_CAP descriptor (mirrors kernel
 * driver_pds.hpp DriverCapDesc byte-for-byte).  Carries the semantic
 * tag + kind so PDs parse capabilities by purpose, never fixed padding. */
struct DriverCapDesc {
    uint8_t op;          /* DRV_OP_BIND_CAP */
    uint8_t index;       /* row index in the SDF row */
    uint8_t tag;         /* DRV_CAP_TAG_* */
    uint8_t kind;        /* kernel CapKind value */
    uint16_t vector;     /* IRQ vector / MSI-X entry */
    uint16_t rsvd;
    uint32_t epoch;
    uint32_t owner_id;
    uint32_t owner_gen;
    uint32_t pci_bdf;
    uint16_t msix_entry;
    uint16_t rsvd2;
    uint64_t handle;
    uint64_t phys;
    uint64_t size;
};

/* Kernel CapKind values (mirror kernel sdf::CapKind). */
#define DRV_CAP_KIND_IRQ 0
#define DRV_CAP_KIND_MSIX 1
#define DRV_CAP_KIND_MMIO 2
#define DRV_CAP_KIND_DMA 3
#define DRV_CAP_KIND_FRAME 4
#define DRV_CAP_KIND_SHM 5
#define DRV_CAP_KIND_DMA_REGION 6
#define DRV_CAP_KIND_CNODE 7
#define DRV_CAP_KIND_ENDPOINT 8

static void drv_assert_shape(void) {
    char check[sizeof(struct DriverRpc) <= 48 ? 1 : -1];
    (void)check;
    char check_desc[sizeof(struct DriverCapDesc) <= 64 ? 1 : -1];
    (void)check_desc;
}

static inline int drv_send(unsigned long dest, unsigned long type,
                           const void *data, unsigned long size) {
    return ipc_send(dest, type, data, size, 0);
}

static inline int drv_recv(void *buf, unsigned long max_size,
                           unsigned long timeout_ticks) {
    return ipc_recv_timeout(buf, max_size, timeout_ticks);
}

/* Serial TX SHM ring (issue #51 step-c-prime, mirrors the kernel
 * SharedRingHeader layout byte-for-byte — see src/kernel/ipc/shm_ring.hpp;
 * keep in sync: magic/version/capacity/element_size/epoch + 64 B-aligned
 * head/tail + 64 B-aligned drain_hold (v2 quiesce hook, v3 epoch at
 * offset 32). Element: {uint8 len, char data[7]}. */
#define SERIAL_TX_RING_ESZ 8
#define SERIAL_TX_RING_MAGIC 0x4E455852494E47UL
#define SERIAL_TX_RING_VERSION 3
#define SERIAL_TX_NOTIFY 0x5458

/* Shared ring header mirror (kernel SharedRingHeader v3 wire).  PD-side
 * producers/consumers use these bounded helpers; SPSC head/tail rules:
 * producer writes head, consumer writes tail, 64 B cache-line offset
 * layout matches the kernel struct byte-for-byte. */
struct drv_ring_header {
    uint64_t magic;
    uint64_t version;
    uint64_t capacity;
    uint64_t element_size;
    uint64_t epoch;
    volatile uint64_t wake_flag;
    uint8_t pad0[16];
    volatile uint64_t head;
    uint8_t pad1[56];
    volatile uint64_t tail;
    uint8_t pad2[56];
    volatile uint64_t drain_hold;
    uint8_t pad3[56];
};

typedef char drv_ring_header_size_check[
    sizeof(struct drv_ring_header) == 256 ? 1 : -1];

static inline void drv_ring_wake_clear(struct drv_ring_header *h) {
    if (h)
        __atomic_store_n(&h->wake_flag, 0ULL, __ATOMIC_RELEASE);
}

static inline uint64_t drv_ring_wake_arm(struct drv_ring_header *h) {
    if (!h)
        return 1;
    return __atomic_exchange_n(&h->wake_flag, 1ULL, __ATOMIC_SEQ_CST);
}

static inline int drv_ring_valid(const struct drv_ring_header *h,
                                 uint64_t esz) {
    uint64_t magic;
    uint64_t version;
    uint64_t cap;
    uint64_t elem;
    if (!h)
        return 0;
    magic = __atomic_load_n(&h->magic, __ATOMIC_ACQUIRE);
    version = __atomic_load_n(&h->version, __ATOMIC_ACQUIRE);
    cap = __atomic_load_n(&h->capacity, __ATOMIC_ACQUIRE);
    elem = __atomic_load_n(&h->element_size, __ATOMIC_ACQUIRE);
    if (magic != SERIAL_TX_RING_MAGIC || version != SERIAL_TX_RING_VERSION)
        return 0;
    if (cap == 0 || (cap & (cap - 1)) != 0)
        return 0;
    if (elem != esz)
        return 0;
    return 1;
}

static inline int drv_ring_push(struct drv_ring_header *h, unsigned char *base,
                                const unsigned char *src) {
    uint64_t cap;
    uint64_t esz;
    uint64_t head;
    uint64_t tail;
    uint8_t *dst;
    unsigned long i;
    if (!h || !base || !src)
        return 0;
    cap = __atomic_load_n(&h->capacity, __ATOMIC_ACQUIRE);
    esz = __atomic_load_n(&h->element_size, __ATOMIC_ACQUIRE);
    if (cap == 0 || esz == 0)
        return 0;
    head = __atomic_load_n(&h->head, __ATOMIC_RELAXED);
    tail = __atomic_load_n(&h->tail, __ATOMIC_ACQUIRE);
    if (head - tail + esz > cap)
        return 0;
    dst = base + (((head / esz) * esz) & (cap - 1));
    for (i = 0; i < esz; i++)
        dst[i] = src[i];
    __atomic_store_n(&h->head, head + esz, __ATOMIC_RELEASE);
    return 1;
}

static inline int drv_ring_pop(struct drv_ring_header *h, unsigned char *base,
                               unsigned char *dst) {
    uint64_t cap;
    uint64_t esz;
    uint64_t head;
    uint64_t tail;
    const unsigned char *src;
    unsigned long i;
    if (!h || !base || !dst)
        return 0;
    cap = __atomic_load_n(&h->capacity, __ATOMIC_ACQUIRE);
    esz = __atomic_load_n(&h->element_size, __ATOMIC_ACQUIRE);
    if (cap == 0 || esz == 0)
        return 0;
    head = __atomic_load_n(&h->head, __ATOMIC_ACQUIRE);
    tail = __atomic_load_n(&h->tail, __ATOMIC_RELAXED);
    if (head == tail)
        return 0;
    src = base + (((tail / esz) * esz) & (cap - 1));
    for (i = 0; i < esz; i++)
        dst[i] = src[i];
    __atomic_store_n(&h->tail, tail + esz, __ATOMIC_RELEASE);
    return 1;
}

/* Console PD bounded-render contract (issue #51). The text ring reuses the
 * SharedRingHeader wire (magic/version/capacity/element_size + 64 B-aligned
 * head/tail/drain_hold) with the same {uint8 len, char data[7]} element.
 * Render is bounded: at most CONSOLE_CELLS_PER_PASS glyph cells per drain
 * pass (a 80x4 band), so one pass can never monopolise the PD. The status
 * page is raw shared memory (no header) the kernel reads directly: the
 * exact bound proof is pass_max_cells <= CONSOLE_CELLS_PER_PASS. */
#define CONSOLE_RING_MAGIC SERIAL_TX_RING_MAGIC
#define CONSOLE_RING_VERSION SERIAL_TX_RING_VERSION
#define CONSOLE_RING_ESZ 8
#define CONSOLE_CELLS_PER_PASS 320
#define CONSOLE_MAX_COLS 160
#define CONSOLE_MAX_ROWS 60
/* Scanout chunking: the user map primitives hand out one fixed region
 * per cap (CONFIG_USER_MMIO_REGION_SIZE for MMIO, CONFIG_USER_SHM_REGION_SIZE
 * for frames), so a full scanout is granted as consecutive chunks. BIND /
 * BIND_FRAME carry the chunk index in `flags`. Keep in sync with the kernel
 * (static_assert in src/kernel/task/boot_sdf.hpp: kConsoleMmioChunk /
 * kConsoleFrameChunk). */
#define CONSOLE_MMIO_CHUNK 0x200000UL
#define CONSOLE_FRAME_CHUNK 0x200000UL
#define CONSOLE_MAX_SCANOUT_CHUNKS 4
#define CONSOLE_FG 0x00C8C8C8
#define CONSOLE_BG 0x00000000

struct console_status {
    volatile uint64_t rendered_cells; /* total glyph cells drawn */
    volatile uint64_t pass_max_cells; /* max cells drawn in one pass */
    volatile uint64_t passes;         /* drain passes that drew */
    volatile uint64_t rejected;       /* malformed RPC/element count */
    volatile uint64_t dropped_full;   /* ring-full drops (kernel-side) */
    volatile uint64_t mode_w;
    volatile uint64_t mode_h;
    volatile uint64_t pitch;
    volatile uint64_t bpp;
    volatile uint64_t cols;
    volatile uint64_t rows;
    volatile uint64_t cursor_row;
    volatile uint64_t scanout_mapped;
    volatile uint64_t status_mapped;
    volatile uint64_t ring_mapped;
};

/* #476 S2 console text-ring control elements (mirror kernel
 * log/console_client.hpp console_client::kCmd*): element byte 0 = len
 * (0 marks a control element), byte 1 = command, bytes 2..7 = payload.
 * Text elements carry len 1..7 text bytes starting at byte 1. */
#define CONSOLE_CMD_SET_FG 1
#define CONSOLE_CMD_SET_BG 2
#define CONSOLE_CMD_CLEAR 3
#define CONSOLE_CMD_CURSOR_VISIBLE 4
#define CONSOLE_CMD_FB_ENABLED 5
#define CONSOLE_CMD_SCROLL 6
#define CONSOLE_CMD_STATUS_CLEAR_L 7
#define CONSOLE_CMD_STATUS_CHUNK_L 8
#define CONSOLE_CMD_STATUS_CLEAR_R 9
#define CONSOLE_CMD_STATUS_CHUNK_R 10
#define CONSOLE_CMD_STATUS_DRAW 11
#define CONSOLE_CMD_SPLASH 12
#define CONSOLE_STATUS_BAR_ROWS 2

#endif
