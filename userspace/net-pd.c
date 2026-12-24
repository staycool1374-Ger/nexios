/* Driver PD: net (#476 S3 real virtio-net owner).
 *
 * Receives tagged BIND_CAP descriptors (parsed by DRV_CAP_TAG_*, never
 * fixed row indices):
 *   NET_MMIO          virtio PCI transport window (common/isr/device/notify)
 *   NET_IRQ           IRQ / MSI-X cap (armed; queue completion is polled)
 *   NET_DMA           IOMMU DMA domain grant (authority token)
 *   NET_RX_RING       RX descriptor SHM ring (PD producer -> kernel)
 *   NET_TX_RING       TX descriptor SHM ring (kernel producer -> PD)
 *   NET_SHARED_WINDOW packet slots + virtqueue staging DMA_REGION
 * All queue/ring/device programming happens here in userspace; the
 * kernel only discovers topology and consumes the bounded rings through
 * net_client (no register access).  BIND fails closed (-22/-5) when any
 * cap is missing/wrong or the device init/feature handshake fails; an
 * off-x86/degraded no-device row carries zero caps, so the PD stays idle
 * with no hardware access (kernel net stack degraded, no NIC).
 */
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
#include <string.h>
#include <syscall.h>
#include <cap/nexios_cap.h>
#include "driver_pd.h"
#include "driver_lib.h"

#define NET_CAP_MMIO 0x01U
#define NET_CAP_IRQ 0x02U
#define NET_CAP_DMA 0x04U
#define NET_CAP_RX_RING 0x08U
#define NET_CAP_TX_RING 0x10U
#define NET_CAP_SHARED 0x20U
#define NET_CAP_ALL 0x3FU

#define NET_NOTIFY_OFF_MULT 4UL
#define NET_IRQ_WAIT_MODE 0UL /* NEXIOS_IRQ_WAIT (poll-based queues) */

struct net_cap_state {
    unsigned long handle;
    unsigned long phys;
    unsigned long size;
    unsigned long va;
    int mapped;
};

static uint64_t g_my_id;
static uint32_t g_cap_mask;
static int g_ready;

static struct net_cap_state g_mmio;
static struct net_cap_state g_rx_ring;
static struct net_cap_state g_tx_ring;
static struct net_cap_state g_window;
static unsigned long g_irq_handle;
static int g_irq_armed;
static unsigned long g_dma_handle;
static unsigned long g_virtio_base;
static unsigned long g_virtio_size;
static unsigned long g_window_phys;
static unsigned long g_window_va;
static unsigned long g_window_size;

static uint16_t g_rx_avail_idx;
static uint16_t g_rx_last_used;
static uint16_t g_tx_avail_idx;

static volatile uint8_t *net_common(void) {
    return (volatile uint8_t *)(g_virtio_base + NET_VIRTIO_COMMON_OFF);
}

static volatile uint8_t *net_isr(void) {
    return (volatile uint8_t *)(g_virtio_base + NET_VIRTIO_ISR_OFF);
}

static volatile uint8_t *net_device_cfg(void) {
    return (volatile uint8_t *)(g_virtio_base + NET_VIRTIO_DEVICE_OFF);
}

static volatile uint8_t *net_notify(void) {
    return (volatile uint8_t *)(g_virtio_base + NET_VIRTIO_NOTIFY_OFF);
}

static struct net_virtq_desc *net_rx_desc(void) {
    return (struct net_virtq_desc *)(g_window_va +
                                     NET_WINDOW_RX_QUEUE_OFF +
                                     NET_Q_DESC_OFF);
}

static struct net_virtq_avail *net_rx_avail(void) {
    return (struct net_virtq_avail *)(g_window_va +
                                      NET_WINDOW_RX_QUEUE_OFF +
                                      NET_Q_AVAIL_OFF);
}

static struct net_virtq_used *net_rx_used(void) {
    return (struct net_virtq_used *)(g_window_va +
                                     NET_WINDOW_RX_QUEUE_OFF +
                                     NET_Q_USED_OFF);
}

static struct net_virtq_desc *net_tx_desc(void) {
    return (struct net_virtq_desc *)(g_window_va +
                                     NET_WINDOW_TX_QUEUE_OFF +
                                     NET_Q_DESC_OFF);
}

static struct net_virtq_avail *net_tx_avail(void) {
    return (struct net_virtq_avail *)(g_window_va +
                                      NET_WINDOW_TX_QUEUE_OFF +
                                      NET_Q_AVAIL_OFF);
}

static struct net_virtq_used *net_tx_used(void) {
    return (struct net_virtq_used *)(g_window_va +
                                     NET_WINDOW_TX_QUEUE_OFF +
                                     NET_Q_USED_OFF);
}

static struct net_shared_header *net_win_hdr(void) {
    return (struct net_shared_header *)(g_window_va +
                                        NET_WINDOW_HEADER_OFF);
}

static void net_notify_queue(unsigned long queue_idx) {
    drvlib_mmio_write32(net_notify(),
                        queue_idx * NET_NOTIFY_OFF_MULT,
                        (uint32_t)queue_idx);
}

static int net_setup_queue(unsigned long queue_idx,
                           unsigned long queue_page_off,
                           int with_rx_buffers) {
    volatile uint8_t *common = net_common();
    unsigned long desc_phys = g_window_phys + queue_page_off + NET_Q_DESC_OFF;
    unsigned long avail_phys =
        g_window_phys + queue_page_off + NET_Q_AVAIL_OFF;
    unsigned long used_phys = g_window_phys + queue_page_off + NET_Q_USED_OFF;
    uint16_t max_size;
    drvlib_mmio_write16(common, NET_COMMON_QUEUE_SELECT,
                        (uint16_t)queue_idx);
    drvlib_barrier();
    max_size = drvlib_mmio_read16(common, NET_COMMON_QUEUE_SIZE);
    if (max_size < NET_QUEUE_SIZE) {
        return -1;
    }
    drvlib_mmio_write16(common, NET_COMMON_QUEUE_SIZE, NET_QUEUE_SIZE);
    drvlib_mmio_write32(common, NET_COMMON_QUEUE_DESC_LO,
                        (uint32_t)(desc_phys & 0xFFFFFFFFUL));
    drvlib_mmio_write32(common, NET_COMMON_QUEUE_DESC_HI,
                        (uint32_t)(desc_phys >> 32));
    drvlib_mmio_write32(common, NET_COMMON_QUEUE_DRIVER_LO,
                        (uint32_t)(avail_phys & 0xFFFFFFFFUL));
    drvlib_mmio_write32(common, NET_COMMON_QUEUE_DRIVER_HI,
                        (uint32_t)(avail_phys >> 32));
    drvlib_mmio_write32(common, NET_COMMON_QUEUE_DEVICE_LO,
                        (uint32_t)(used_phys & 0xFFFFFFFFUL));
    drvlib_mmio_write32(common, NET_COMMON_QUEUE_DEVICE_HI,
                        (uint32_t)(used_phys >> 32));
    drvlib_barrier();
    if (with_rx_buffers) {
        struct net_virtq_desc *desc = net_rx_desc();
        struct net_virtq_avail *avail = net_rx_avail();
        struct net_virtq_used *used = net_rx_used();
        unsigned i;
        for (i = 0; i < NET_QUEUE_SIZE; i++) {
            desc[i].addr = (uint64_t)g_window_phys + NET_WINDOW_RX_DMA_OFF +
                           (uint64_t)i * NET_SLOT_BYTES;
            desc[i].len = (uint32_t)NET_SLOT_BYTES;
            desc[i].flags = 2U; /* VIRTQ_DESC_F_WRITE */
            desc[i].next = 0;
            avail->ring[i] = (uint16_t)i;
        }
        avail->flags = 0;
        avail->idx = NET_QUEUE_SIZE;
        used->flags = 0;
        used->idx = 0;
        g_rx_avail_idx = NET_QUEUE_SIZE;
        g_rx_last_used = 0;
    } else {
        struct net_virtq_desc *desc = net_tx_desc();
        struct net_virtq_avail *avail = net_tx_avail();
        struct net_virtq_used *used = net_tx_used();
        unsigned i;
        for (i = 0; i < NET_QUEUE_SIZE; i++) {
            desc[i].addr = (uint64_t)g_window_phys + NET_WINDOW_TX_OFF +
                           (uint64_t)i * NET_SLOT_BYTES;
            desc[i].len = 0;
            desc[i].flags = 0;
            desc[i].next = 0;
            avail->ring[i] = 0;
        }
        avail->flags = 0;
        avail->idx = 0;
        used->flags = 0;
        used->idx = 0;
        g_tx_avail_idx = 0;
    }
    drvlib_barrier();
    drvlib_mmio_write16(common, NET_COMMON_QUEUE_ENABLE, 1);
    drvlib_barrier();
    if ((drvlib_mmio_read16(common, NET_COMMON_QUEUE_ENABLE) & 1U) == 0) {
        return -1;
    }
    (void)with_rx_buffers;
    return 0;
}

static int net_device_init(void) {
    volatile uint8_t *common = net_common();
    struct net_shared_header *hdr = net_win_hdr();
    uint64_t dev_lo;
    uint64_t dev_hi;
    uint64_t accepted;
    uint8_t status;
    int i;

    if (!g_mmio.mapped || !g_rx_ring.mapped || !g_tx_ring.mapped ||
        !g_window.mapped || !g_irq_armed || g_dma_handle == 0) {
        return -5;
    }
    if (g_virtio_base == 0 || g_virtio_size < 0x4000UL ||
        g_window_size < NET_WINDOW_BYTES) {
        return -22;
    }
    if (drvlib_mmio_read16(common, NET_COMMON_NUM_QUEUES) < 2U) {
        return -5;
    }
    drvlib_mmio_write8(common, NET_COMMON_DEVICE_STATUS, NET_STATUS_RESET);
    for (i = 0; i < 100; i++) {
        if (drvlib_mmio_read8(common, NET_COMMON_DEVICE_STATUS) ==
            NET_STATUS_RESET) {
            break;
        }
        drvlib_cpu_relax();
    }
    if (drvlib_mmio_read8(common, NET_COMMON_DEVICE_STATUS) !=
        NET_STATUS_RESET) {
        return -5;
    }
    drvlib_mmio_write8(common, NET_COMMON_DEVICE_STATUS, NET_STATUS_ACK);
    drvlib_mmio_write8(common, NET_COMMON_DEVICE_STATUS,
                       NET_STATUS_ACK | NET_STATUS_DRIVER);
    drvlib_mmio_write32(common, NET_COMMON_DEVICE_FEATURE_SELECT, 0);
    dev_lo = drvlib_mmio_read32(common, NET_COMMON_DEVICE_FEATURE);
    drvlib_mmio_write32(common, NET_COMMON_DEVICE_FEATURE_SELECT, 1);
    dev_hi = drvlib_mmio_read32(common, NET_COMMON_DEVICE_FEATURE);
    if ((((dev_hi << 32) | dev_lo) & NET_F_VERSION_1) == 0) {
        return -5; /* modern transport without VERSION_1 fails closed */
    }
    accepted = NET_F_VERSION_1;
    drvlib_mmio_write32(common, NET_COMMON_DRIVER_FEATURE_SELECT, 0);
    drvlib_mmio_write32(common, NET_COMMON_DRIVER_FEATURE,
                        (uint32_t)(accepted & 0xFFFFFFFFULL));
    drvlib_mmio_write32(common, NET_COMMON_DRIVER_FEATURE_SELECT, 1);
    drvlib_mmio_write32(common, NET_COMMON_DRIVER_FEATURE,
                        (uint32_t)(accepted >> 32));
    status = (uint8_t)(NET_STATUS_ACK | NET_STATUS_DRIVER |
                       NET_STATUS_FEATURES_OK);
    drvlib_mmio_write8(common, NET_COMMON_DEVICE_STATUS, status);
    if ((drvlib_mmio_read8(common, NET_COMMON_DEVICE_STATUS) &
         NET_STATUS_FEATURES_OK) == 0) {
        return -5;
    }
    memset((void *)g_window_va, 0, NET_WINDOW_BYTES);
    if (net_setup_queue(0, NET_WINDOW_RX_QUEUE_OFF, 1) != 0) {
        return -5;
    }
    if (net_setup_queue(1, NET_WINDOW_TX_QUEUE_OFF, 0) != 0) {
        return -5;
    }
    drvlib_mmio_write8(common, NET_COMMON_DEVICE_STATUS,
                       (uint8_t)(NET_STATUS_ACK | NET_STATUS_DRIVER |
                                 NET_STATUS_FEATURES_OK |
                                 NET_STATUS_DRIVER_OK));
    drvlib_barrier();
    if ((drvlib_mmio_read8(common, NET_COMMON_DEVICE_STATUS) &
         NET_STATUS_DRIVER_OK) == 0) {
        return -5;
    }
    hdr->magic = NET_WINDOW_MAGIC;
    hdr->version = NET_WINDOW_VERSION;
    hdr->flags = 0;
    hdr->rx_packets = 0;
    hdr->tx_packets = 0;
    hdr->rx_dropped = 0;
    hdr->tx_dropped = 0;
    hdr->errors = 0;
    for (i = 0; i < 6; i++) {
        hdr->mac[i] = net_device_cfg()[i];
    }
    drvlib_barrier();
    __atomic_store_n(&hdr->ready, 1ULL, __ATOMIC_RELEASE);
    g_ready = 1;
    return 0;
}

static void net_rx_drain(void) {
    struct net_shared_header *hdr = net_win_hdr();
    struct net_virtq_used *used = net_rx_used();
    struct net_virtq_avail *avail = net_rx_avail();
    struct drv_ring_header *ring = (struct drv_ring_header *)g_rx_ring.va;
    uint16_t used_idx;
    int touched = 0;

    if (!g_ready) {
        return;
    }
    used_idx = __atomic_load_n(&used->idx, __ATOMIC_ACQUIRE);
    while (g_rx_last_used != used_idx) {
        uint16_t slot = (uint16_t)(g_rx_last_used % NET_QUEUE_SIZE);
        uint32_t id = used->ring[slot].id;
        uint32_t len = used->ring[slot].len;
        g_rx_last_used++;
        if (id >= NET_QUEUE_SIZE) {
            hdr->errors = hdr->errors + 1;
            continue;
        }
        if (len > NET_FRAME_OFFSET &&
            drv_ring_valid(ring, NET_RING_ELEM_SIZE)) {
            uint32_t frame_len = len - (uint32_t)NET_FRAME_OFFSET;
            uint64_t head = __atomic_load_n(&ring->head, __ATOMIC_RELAXED);
            uint64_t tail = __atomic_load_n(&ring->tail, __ATOMIC_ACQUIRE);
            if (frame_len > NET_MAX_PACKET_BYTES) {
                frame_len = (uint32_t)NET_MAX_PACKET_BYTES;
            }
            if (head >= tail &&
                (head - tail) <
                    NET_RING_MAX_IN_FLIGHT * NET_RING_ELEM_SIZE) {
                uint16_t dslot = (uint16_t)(
                    (head / NET_RING_ELEM_SIZE) %
                    NET_RING_MAX_IN_FLIGHT);
                const uint8_t *src = (const uint8_t *)(
                    g_window_va + NET_WINDOW_RX_DMA_OFF +
                    (unsigned long)id * NET_SLOT_BYTES + NET_FRAME_OFFSET);
                uint8_t *dst = (uint8_t *)(
                    g_window_va + NET_WINDOW_RX_DELIVERY_OFF +
                    (unsigned long)dslot * NET_SLOT_BYTES +
                    NET_FRAME_OFFSET);
                struct net_packet_desc desc;
                memcpy(dst, src, frame_len);
                desc.slot = dslot;
                desc.len = (uint16_t)frame_len;
                desc.flags = 0;
                if (drv_ring_push(ring,
                                  (unsigned char *)g_rx_ring.va + 4096,
                                  (const unsigned char *)&desc)) {
                    hdr->rx_packets = hdr->rx_packets + 1;
                } else {
                    hdr->rx_dropped = hdr->rx_dropped + 1;
                }
            } else {
                hdr->rx_dropped = hdr->rx_dropped + 1;
            }
        } else if (len > NET_FRAME_OFFSET) {
            hdr->rx_dropped = hdr->rx_dropped + 1;
        }
        avail->ring[g_rx_avail_idx % NET_QUEUE_SIZE] = (uint16_t)id;
        drvlib_barrier();
        g_rx_avail_idx++;
        __atomic_store_n(&avail->idx, g_rx_avail_idx, __ATOMIC_RELEASE);
        touched = 1;
    }
    if (touched) {
        net_notify_queue(0);
    }
}

static void net_tx_drain(void) {
    struct net_shared_header *hdr = net_win_hdr();
    struct drv_ring_header *ring = (struct drv_ring_header *)g_tx_ring.va;
    struct net_virtq_desc *desc = net_tx_desc();
    struct net_virtq_avail *avail = net_tx_avail();
    struct net_virtq_used *used = net_tx_used();
    uint64_t head;
    uint64_t tail;
    uint64_t cap;
    uint64_t esz;
    const uint8_t *elem;
    struct net_packet_desc packet;
    uint16_t idx;
    uint16_t old_used;
    int timeout;
    int done;

    if (!g_ready || !drv_ring_valid(ring, NET_RING_ELEM_SIZE)) {
        return;
    }
    head = __atomic_load_n(&ring->head, __ATOMIC_ACQUIRE);
    tail = __atomic_load_n(&ring->tail, __ATOMIC_RELAXED);
    if (head == tail) {
        return;
    }
    cap = __atomic_load_n(&ring->capacity, __ATOMIC_ACQUIRE);
    esz = __atomic_load_n(&ring->element_size, __ATOMIC_ACQUIRE);
    if (cap == 0 || esz != NET_RING_ELEM_SIZE) {
        return;
    }
    elem = (const uint8_t *)g_tx_ring.va + 4096 +
           ((tail / esz) * esz & (cap - 1));
    memcpy(&packet, elem, sizeof(packet));
    if (packet.slot >= NET_RING_MAX_IN_FLIGHT ||
        packet.len > NET_MAX_PACKET_BYTES ||
        (unsigned long)packet.len + NET_FRAME_OFFSET > NET_SLOT_BYTES ||
        packet.flags != 0) {
        hdr->errors = hdr->errors + 1;
        __atomic_store_n(&ring->tail, tail + esz, __ATOMIC_RELEASE);
        return;
    }
    {
        uint8_t *slot = (uint8_t *)(
            g_window_va + NET_WINDOW_TX_OFF +
            (unsigned long)packet.slot * NET_SLOT_BYTES);
        unsigned j;
        for (j = 0; j < NET_FRAME_OFFSET; j++) {
            slot[j] = 0;
        }
    }
    idx = (uint16_t)(g_tx_avail_idx % NET_QUEUE_SIZE);
    desc[idx].addr = (uint64_t)g_window_phys + NET_WINDOW_TX_OFF +
                     (uint64_t)packet.slot * NET_SLOT_BYTES;
    desc[idx].len = (uint32_t)(NET_FRAME_OFFSET + packet.len);
    desc[idx].flags = 0;
    desc[idx].next = 0;
    old_used = __atomic_load_n(&used->idx, __ATOMIC_ACQUIRE);
    avail->ring[g_tx_avail_idx % NET_QUEUE_SIZE] = idx;
    drvlib_barrier();
    g_tx_avail_idx++;
    __atomic_store_n(&avail->idx, g_tx_avail_idx, __ATOMIC_RELEASE);
    drvlib_barrier();
    net_notify_queue(1);
    done = 0;
    for (timeout = 0; timeout < 500000; timeout++) {
        if (__atomic_load_n(&used->idx, __ATOMIC_ACQUIRE) != old_used) {
            done = 1;
            break;
        }
        drvlib_cpu_relax();
    }
    if (done) {
        hdr->tx_packets = hdr->tx_packets + 1;
    } else {
        hdr->errors = hdr->errors + 1;
    }
    __atomic_store_n(&ring->tail, tail + esz, __ATOMIC_RELEASE);
}

static void net_service(void) {
    uint8_t isr;
    if (!g_ready) {
        return;
    }
    net_rx_drain();
    net_tx_drain();
    isr = drvlib_mmio_read8(net_isr(), 0);
    if (isr != 0) {
        drvlib_mmio_write8(net_isr(), 0, isr);
    }
}

static int net_bind_mmio(const struct DriverCapDesc *desc) {
    unsigned long va = 0;
    if (desc->kind != DRV_CAP_KIND_MMIO || desc->handle == 0) {
        return -22;
    }
    if (g_mmio.mapped) {
        return g_mmio.handle == (unsigned long)desc->handle ? 0 : -16;
    }
    if (drvlib_map_mmio((unsigned long)desc->handle, &va) != 0) {
        return -5;
    }
    g_mmio.handle = (unsigned long)desc->handle;
    g_mmio.phys = (unsigned long)desc->phys;
    g_mmio.size = (unsigned long)desc->size;
    g_mmio.va = va;
    g_mmio.mapped = 1;
    g_virtio_base = va + (g_mmio.phys & 0xFFFUL);
    g_virtio_size = g_mmio.size;
    return 0;
}

static int net_bind_irq(const struct DriverCapDesc *desc) {
    if ((desc->kind != DRV_CAP_KIND_MSIX &&
         desc->kind != DRV_CAP_KIND_IRQ) ||
        desc->handle == 0) {
        return -22;
    }
    if (g_irq_armed) {
        return g_irq_handle == (unsigned long)desc->handle ? 0 : -16;
    }
    if (drvlib_irq_arm((unsigned long)desc->handle,
                       NET_IRQ_WAIT_MODE) != 0) {
        return -5;
    }
    g_irq_handle = (unsigned long)desc->handle;
    g_irq_armed = 1;
    return 0;
}

static int net_bind_dma(const struct DriverCapDesc *desc) {
    if (desc->kind != DRV_CAP_KIND_DMA || desc->handle == 0) {
        return -22;
    }
    if (g_dma_handle != 0) {
        return g_dma_handle == (unsigned long)desc->handle ? 0 : -16;
    }
    g_dma_handle = (unsigned long)desc->handle;
    return 0;
}

static int net_bind_ring(const struct DriverCapDesc *desc,
                         struct net_cap_state *cap) {
    unsigned long va = 0;
    if (desc->kind != DRV_CAP_KIND_SHM || desc->handle == 0) {
        return -22;
    }
    if (cap->mapped) {
        return cap->handle == (unsigned long)desc->handle ? 0 : -16;
    }
    if (drvlib_map_frame((unsigned long)desc->handle, &va) != 0) {
        return -5;
    }
    if (!drv_ring_valid((const struct drv_ring_header *)va,
                        NET_RING_ELEM_SIZE)) {
        drvlib_unmap_frame(va);
        return -5;
    }
    cap->handle = (unsigned long)desc->handle;
    cap->phys = (unsigned long)desc->phys;
    cap->size = (unsigned long)desc->size;
    cap->va = va;
    cap->mapped = 1;
    return 0;
}

static int net_bind_window(const struct DriverCapDesc *desc) {
    unsigned long va = 0;
    if (desc->kind != DRV_CAP_KIND_DMA_REGION || desc->handle == 0) {
        return -22;
    }
    if (desc->size < NET_WINDOW_BYTES) {
        return -22;
    }
    if (g_window.mapped) {
        return g_window.handle == (unsigned long)desc->handle ? 0 : -16;
    }
    if (drvlib_map_frame((unsigned long)desc->handle, &va) != 0) {
        return -5;
    }
    g_window.handle = (unsigned long)desc->handle;
    g_window.phys = (unsigned long)desc->phys;
    g_window.size = (unsigned long)desc->size;
    g_window.va = va;
    g_window.mapped = 1;
    g_window_phys = (unsigned long)desc->phys;
    g_window_va = va;
    g_window_size = (unsigned long)desc->size;
    return 0;
}

static int net_bind_cap(const struct DriverCapDesc *desc) {
    int rc;
    switch (desc->tag) {
    case DRV_CAP_TAG_NET_MMIO:
        rc = net_bind_mmio(desc);
        if (rc == 0) {
            g_cap_mask |= NET_CAP_MMIO;
        }
        break;
    case DRV_CAP_TAG_NET_IRQ:
        rc = net_bind_irq(desc);
        if (rc == 0) {
            g_cap_mask |= NET_CAP_IRQ;
        }
        break;
    case DRV_CAP_TAG_NET_DMA:
        rc = net_bind_dma(desc);
        if (rc == 0) {
            g_cap_mask |= NET_CAP_DMA;
        }
        break;
    case DRV_CAP_TAG_NET_RX_RING:
        rc = net_bind_ring(desc, &g_rx_ring);
        if (rc == 0) {
            g_cap_mask |= NET_CAP_RX_RING;
        }
        break;
    case DRV_CAP_TAG_NET_TX_RING:
        rc = net_bind_ring(desc, &g_tx_ring);
        if (rc == 0) {
            g_cap_mask |= NET_CAP_TX_RING;
        }
        break;
    case DRV_CAP_TAG_NET_SHARED_WINDOW:
        rc = net_bind_window(desc);
        if (rc == 0) {
            g_cap_mask |= NET_CAP_SHARED;
        }
        break;
    default:
        rc = -38;
        break;
    }
    if (rc != 0) {
        return rc;
    }
    if (!g_ready && g_cap_mask == NET_CAP_ALL) {
        if (net_device_init() != 0) {
            return -5;
        }
    }
    return 0;
}

int main(void) {
    drv_assert_shape();
    g_my_id = (uint64_t)getpid();
    ipc_send(1, MSG_DAEMON_READY, NULL, 0, 0);

    static unsigned char rbuf[64];
    for (;;) {
        /* #750: clear the TX ring wake latch BEFORE net_service drains. */
        if (g_tx_ring.mapped && g_tx_ring.va != 0) {
            drv_ring_wake_clear(
                (struct drv_ring_header *)g_tx_ring.va);
        }
        if (g_ready) {
            net_service();
        }
        int rc = drv_recv(rbuf, sizeof(rbuf),
                          (g_ready || g_rx_ring.mapped || g_tx_ring.mapped)
                              ? DRV_RECV_IDLE_WAIT_TICKS
                              : 0);
        if (rc < 0) {
            continue;
        }
        if ((unsigned long)rc == MSG_TYPE_PD_WAKE) {
            continue;
        }
        struct DriverRpc req;
        memset(&req, 0, sizeof(req));
        unsigned long copy = sizeof(req) < 48 ? sizeof(req) : 48;
        memcpy(&req, rbuf, copy);
        if ((unsigned long)rc != req.op) {
            continue;
        }
        struct DriverRpc rep;
        memset(&rep, 0, sizeof(rep));
        rep.op = req.op;
        rep.epoch = req.epoch;
        rep.owner_id = req.owner_id;
        rep.owner_gen = req.owner_gen;
        unsigned long dest = req.owner_id != 0 ? req.owner_id : 1;
        switch (req.op) {
        case DRV_OP_BIND_CAP: {
            struct DriverCapDesc desc;
            memset(&desc, 0, sizeof(desc));
            copy = sizeof(desc) < sizeof(rbuf) ? sizeof(desc) : sizeof(rbuf);
            memcpy(&desc, rbuf, copy);
            rep.epoch = desc.epoch;
            rep.owner_id = desc.owner_id;
            rep.owner_gen = desc.owner_gen;
            dest = desc.owner_id != 0 ? desc.owner_id : 1;
            if (desc.op != DRV_OP_BIND_CAP) {
                rep.status = (uint16_t)(uint16_t)-22;
                break;
            }
            /* Proxy epochs are global (pd_registry::bump_epoch on any PD
             * restart): accept the kernel's rebind descriptors; repeated
             * binds of the same handles are idempotent and changed handles
             * still fail closed (-16) in net_bind_*. */
            {
                int brc = net_bind_cap(&desc);
                if (brc != 0) {
                    rep.status = (uint16_t)(int16_t)brc;
                    break;
                }
            }
            rep.arg0 = (uint64_t)1;
            break;
        }
        case DRV_OP_BIND:
            rep.arg0 = (uint64_t)1; /* legacy compatibility ack */
            break;
        case DRV_OP_POLL:
        case DRV_OP_PRESENT:
        case DRV_OP_FLUSH:
            net_service();
            rep.arg0 = (uint64_t)1;
            break;
        default:
            rep.status = (uint16_t)(uint16_t)-38;
            break;
        }
        ipc_send(dest, MSG_TYPE_REPLY, &rep, sizeof(rep), 0);
    }
    return 0;
}
