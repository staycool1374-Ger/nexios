#ifndef NEXIOS_DRIVER_LIB_H
#define NEXIOS_DRIVER_LIB_H

/* Shared static-inline helpers for driver PDs (#476 S3).
 *
 * The helpers centralize the bounded syscall wrappers and the net-PD
 * packet-window wire constants (mirrors kernel/ipc/net_client.hpp
 * byte-for-byte; keep in sync).  BIND_CAP parsing remains per-PD so each
 * PD fails closed on its own cap/tag/kind contract. */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <syscall.h>
#include <cap/nexios_cap.h>
#include "driver_pd.h"

/* --- net-pd wire constants (mirror kernel/ipc/net_client.hpp) --- */
#define NET_MAX_PACKET_BYTES 2048UL
#define NET_RING_ELEM_SIZE 8UL
#define NET_RING_MAX_IN_FLIGHT 8UL
#define NET_SLOT_BYTES 4096UL
#define NET_FRAME_OFFSET 12UL

#define NET_WINDOW_PAGES 27UL
#define NET_WINDOW_BYTES (NET_WINDOW_PAGES * NET_SLOT_BYTES)
#define NET_WINDOW_HEADER_OFF 0x0000UL
#define NET_WINDOW_RX_DMA_OFF 0x1000UL
#define NET_WINDOW_RX_DELIVERY_OFF 0x9000UL
#define NET_WINDOW_TX_OFF 0x11000UL
#define NET_WINDOW_RX_QUEUE_OFF 0x19000UL
#define NET_WINDOW_TX_QUEUE_OFF 0x1A000UL

#define NET_WINDOW_MAGIC 0x4E455457494E444FUL
#define NET_WINDOW_VERSION 1UL

#define NET_QUEUE_SIZE 8U
#define NET_Q_DESC_OFF 0x000UL
#define NET_Q_AVAIL_OFF 0x200UL
#define NET_Q_USED_OFF 0x400UL

#define NET_VIRTIO_COMMON_OFF 0x0000UL
#define NET_VIRTIO_ISR_OFF 0x1000UL
#define NET_VIRTIO_DEVICE_OFF 0x2000UL
#define NET_VIRTIO_NOTIFY_OFF 0x3000UL

#define NET_COMMON_DEVICE_FEATURE_SELECT 0x00UL
#define NET_COMMON_DEVICE_FEATURE 0x04UL
#define NET_COMMON_DRIVER_FEATURE_SELECT 0x08UL
#define NET_COMMON_DRIVER_FEATURE 0x0CUL
#define NET_COMMON_NUM_QUEUES 0x12UL
#define NET_COMMON_DEVICE_STATUS 0x14UL
#define NET_COMMON_QUEUE_SELECT 0x16UL
#define NET_COMMON_QUEUE_SIZE 0x18UL
#define NET_COMMON_QUEUE_ENABLE 0x1CUL
#define NET_COMMON_QUEUE_DESC_LO 0x20UL
#define NET_COMMON_QUEUE_DESC_HI 0x24UL
#define NET_COMMON_QUEUE_DRIVER_LO 0x28UL
#define NET_COMMON_QUEUE_DRIVER_HI 0x2CUL
#define NET_COMMON_QUEUE_DEVICE_LO 0x30UL
#define NET_COMMON_QUEUE_DEVICE_HI 0x34UL

#define NET_STATUS_RESET 0x00U
#define NET_STATUS_ACK 0x01U
#define NET_STATUS_DRIVER 0x02U
#define NET_STATUS_DRIVER_OK 0x04U
#define NET_STATUS_FEATURES_OK 0x08U
#define NET_F_VERSION_1 (1ULL << 32)

struct net_packet_desc {
    uint16_t slot;
    uint16_t len;
    uint32_t flags;
};

typedef char net_packet_desc_size_check[
    sizeof(struct net_packet_desc) == NET_RING_ELEM_SIZE ? 1 : -1];

struct net_shared_header {
    volatile uint64_t magic;
    volatile uint64_t version;
    volatile uint64_t ready;
    volatile uint64_t flags;
    volatile uint8_t mac[6];
    volatile uint8_t pad[2];
    volatile uint64_t rx_packets;
    volatile uint64_t tx_packets;
    volatile uint64_t rx_dropped;
    volatile uint64_t tx_dropped;
    volatile uint64_t errors;
};

typedef char net_shared_header_size_check[
    sizeof(struct net_shared_header) == 80 ? 1 : -1];

struct net_virtq_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} __attribute__((packed));

struct net_virtq_avail {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[NET_QUEUE_SIZE];
} __attribute__((packed));

struct net_virtq_used_elem {
    uint32_t id;
    uint32_t len;
} __attribute__((packed));

struct net_virtq_used {
    uint16_t flags;
    uint16_t idx;
    struct net_virtq_used_elem ring[NET_QUEUE_SIZE];
} __attribute__((packed));

/* --- static-inline bounded syscall helpers --- */

static inline void drvlib_barrier(void) {
    __asm__ volatile("" ::: "memory");
}

static inline int drvlib_map_mmio(unsigned long handle, unsigned long *va_out) {
    long va;
    if (handle == 0 || handle == (unsigned long)-1 || va_out == NULL)
        return -22;
    va = __syscall5(SYS_MMIO_MAP, (long)handle, 0, 0, 0);
    if (va <= 0)
        return -5;
    *va_out = (unsigned long)va;
    return 0;
}

static inline int drvlib_map_frame(unsigned long handle, unsigned long *va_out) {
    long va;
    if (handle == 0 || handle == (unsigned long)-1 || va_out == NULL)
        return -22;
    va = __syscall5(SYS_FRAME_MAP, (long)handle, 0, 0, 0);
    if (va <= 0)
        return -5;
    *va_out = (unsigned long)va;
    return 0;
}

static inline void drvlib_unmap_mmio(unsigned long va) {
    if (va != 0)
        __syscall5(SYS_MMIO_UNMAP, (long)va, 0, 0, 0);
}

static inline void drvlib_unmap_frame(unsigned long va) {
    if (va != 0)
        __syscall5(SYS_FRAME_UNMAP, (long)va, 0, 0, 0);
}

static inline int drvlib_irq_arm(unsigned long handle, unsigned long mode) {
    if (handle == 0 || handle == (unsigned long)-1)
        return -22;
    if (nexios_cap_irq_register((nexios_cap_t)handle, mode) != 0)
        return -5;
    return 0;
}

static inline int drvlib_irq_wait(unsigned long handle,
                                  unsigned long timeout_ticks) {
    long rc = nexios_cap_irq_wait_timeout((nexios_cap_t)handle,
                                          timeout_ticks);
    return rc < 0 ? -1 : 0;
}

static inline uint32_t drvlib_mmio_read32(volatile uint8_t *base,
                                          unsigned long off) {
    return *(volatile uint32_t *)(base + off);
}

static inline void drvlib_mmio_write32(volatile uint8_t *base,
                                       unsigned long off, uint32_t value) {
    *(volatile uint32_t *)(base + off) = value;
    drvlib_barrier();
}

static inline uint16_t drvlib_mmio_read16(volatile uint8_t *base,
                                          unsigned long off) {
    return *(volatile uint16_t *)(base + off);
}

static inline void drvlib_mmio_write16(volatile uint8_t *base,
                                       unsigned long off, uint16_t value) {
    *(volatile uint16_t *)(base + off) = value;
    drvlib_barrier();
}

static inline uint8_t drvlib_mmio_read8(volatile uint8_t *base,
                                        unsigned long off) {
    return *(volatile uint8_t *)(base + off);
}

static inline void drvlib_mmio_write8(volatile uint8_t *base,
                                      unsigned long off, uint8_t value) {
    *(volatile uint8_t *)(base + off) = value;
    drvlib_barrier();
}

static inline void drvlib_cpu_relax(void) {
#if defined(__x86_64__)
    __asm__ volatile("pause" ::: "memory");
#elif defined(__aarch64__)
    __asm__ volatile("yield" ::: "memory");
#else
    __asm__ volatile("" ::: "memory");
#endif
}

#endif
