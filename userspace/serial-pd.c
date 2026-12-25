/* Driver PD: serial (issue #48 strangler step a + issue #51 step-c TX flip
 * + step-c-prime SHM-ring bulk TX + #476 S1 real owner).
 *
 * BIND_CAP conveys tagged descriptors:
 *   DRV_CAP_TAG_SERIAL_UART (MMIO/IO-port): map the UART once;
 *   DRV_CAP_TAG_SERIAL_TX   (SHM): map the TX ring (kernel producer);
 *   DRV_CAP_TAG_SERIAL_RX   (SHM): map the RX ring (PD producer).
 * Legacy BIND/WRITE/MAP_SHM remain as compatibility handlers.  The PD
 * polls UART RX (bounded) into the RX ring and drains the TX ring to
 * the UART every loop iteration; DRV_OP_FLUSH drains TX fully before
 * acknowledging (bounded pre-exit flush contract).
 */
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
#include <string.h>
#include <syscall.h>
#include "driver_pd.h"

static uint64_t g_my_id;
static unsigned long g_uart_handle = 0;
static unsigned long g_uart_phys = 0;
static unsigned long g_uart_va = 0;
static int g_uart_mapped = 0;

static unsigned long g_tx_handle = 0;
static unsigned long g_tx_va = 0;
static unsigned long g_tx_pages = 0;
static int g_tx_mapped = 0;

static unsigned long g_rx_handle = 0;
static unsigned long g_rx_va = 0;
static unsigned long g_rx_pages = 0;
static int g_rx_mapped = 0;

int serial_pd_uart_putc(unsigned char ch);
static int uart_getc(unsigned char *out);

static struct drv_ring_header *tx_hdr(void) {
    return (struct drv_ring_header *)g_tx_va;
}

static struct drv_ring_header *rx_hdr(void) {
    return (struct drv_ring_header *)g_rx_va;
}

static int tx_valid(void) {
    return drv_ring_valid(tx_hdr(), SERIAL_TX_RING_ESZ);
}

/* Drain the TX ring to UART, preserving order. Stops (fail-closed) on
 * the first UART stall, leaving the remainder for the next loop
 * iteration; bytes already popped were already emitted, so no
 * duplication. Skips entirely while the kernel test quiesce hook holds
 * the drain. */
static void tx_drain(void) {
    unsigned char elem[SERIAL_TX_RING_ESZ];
    if (!g_tx_mapped)
        return;
    if (__atomic_load_n(&tx_hdr()->drain_hold, __ATOMIC_ACQUIRE) != 0)
        return;
    while (drv_ring_pop(tx_hdr(), (unsigned char *)g_tx_va + 4096, elem)) {
        unsigned long n = elem[0];
        if (n > SERIAL_TX_RING_ESZ - 1)
            n = SERIAL_TX_RING_ESZ - 1;
        for (unsigned long i = 0; i < n; i++) {
            if (serial_pd_uart_putc(elem[1 + i]) != 0)
                return;
        }
    }
}

/* 16550 LSR layout (x86 COM1 + riscv64 virt UART): register offsets from
 * the UART base conveyed by the kernel SDF row. */
#define UART_THR_OFF 0
#define UART_LSR_OFF 5
#define UART_LSR_THRE 0x20
#define UART_LSR_DR 0x01
#define UART_MCR_OFF 4
#define UART_MCR_LOOP 0x10
/* PL011 layout (aarch64): DR + FR.RXFE/TXFF. */
#define PL011_DR_OFF 0x00
#define PL011_FR_OFF 0x18
#define PL011_FR_RXFE 0x10
#define PL011_FR_TXFF 0x20
#define UART_POLL_BOUND 100000

#if defined(__x86_64__)
static inline void uart_outb(unsigned long port, unsigned char val) {
    __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"((uint16_t)port));
}
static inline unsigned char uart_inb(unsigned long port) {
    unsigned char val;
    __asm__ volatile("inb %1, %0" : "=a"(val) : "Nd"((uint16_t)port));
    return val;
}
#endif

static int uart_map(unsigned long handle, unsigned long phys,
                    unsigned long size) {
    if (g_uart_mapped && handle == g_uart_handle)
        return 0;
    if (g_uart_mapped)
        return -1;
#if defined(__x86_64__)
    if (size == 0)
        return -1;
    g_uart_phys = phys;
    {
        long rc = __syscall5(SYS_IOPORT_GRANT, (long)handle,
                             (long)g_uart_phys, (long)size, 0);
        if (rc != 0)
            return -1;
    }
#else
    (void)phys;
    (void)size;
    long va = __syscall5(SYS_MMIO_MAP, (long)handle, 0, 0, 0);
    if (va == 0 || va == -1)
        return -1;
    g_uart_va = (unsigned long)va;
#endif
    g_uart_handle = handle;
    g_uart_mapped = 1;
    return 0;
}

int serial_pd_uart_putc(unsigned char ch) {
    if (!g_uart_mapped)
        return -1;
#if defined(__x86_64__)
    unsigned long bound = UART_POLL_BOUND;
    while (!(uart_inb(g_uart_phys + UART_LSR_OFF) & UART_LSR_THRE)) {
        if (--bound == 0)
            return -1;
    }
    if (ch == '\n') {
        bound = UART_POLL_BOUND;
        while (!(uart_inb(g_uart_phys + UART_LSR_OFF) & UART_LSR_THRE)) {
            if (--bound == 0)
                return -1;
        }
        uart_outb(g_uart_phys + UART_THR_OFF, '\r');
    }
    uart_outb(g_uart_phys + UART_THR_OFF, ch);
    return 0;
#elif defined(__aarch64__)
    volatile unsigned int *fr =
        (volatile unsigned int *)(g_uart_va + PL011_FR_OFF);
    volatile unsigned int *dr =
        (volatile unsigned int *)(g_uart_va + PL011_DR_OFF);
    unsigned long bound = UART_POLL_BOUND;
    while ((*fr & PL011_FR_TXFF) != 0) {
        if (--bound == 0)
            return -1;
    }
    *dr = ch;
    return 0;
#else
    volatile unsigned char *lsr =
        (volatile unsigned char *)(g_uart_va + UART_LSR_OFF);
    volatile unsigned char *thr =
        (volatile unsigned char *)(g_uart_va + UART_THR_OFF);
    unsigned long bound = UART_POLL_BOUND;
    while (!(*lsr & UART_LSR_THRE)) {
        if (--bound == 0)
            return -1;
    }
    if (ch == '\n') {
        bound = UART_POLL_BOUND;
        while (!(*lsr & UART_LSR_THRE)) {
            if (--bound == 0)
                return -1;
        }
        *thr = '\r';
    }
    *thr = ch;
    return 0;
#endif
}

static int uart_getc(unsigned char *out) {
    if (!g_uart_mapped)
        return 0;
#if defined(__x86_64__)
    if (!(uart_inb(g_uart_phys + UART_LSR_OFF) & UART_LSR_DR))
        return 0;
    *out = uart_inb(g_uart_phys + UART_THR_OFF);
    return 1;
#elif defined(__aarch64__)
    volatile unsigned int *fr =
        (volatile unsigned int *)(g_uart_va + PL011_FR_OFF);
    volatile unsigned int *dr =
        (volatile unsigned int *)(g_uart_va + PL011_DR_OFF);
    if ((*fr & PL011_FR_RXFE) != 0)
        return 0;
    *out = (unsigned char)(*dr & 0xFF);
    return 1;
#else
    /* riscv64: 16550A mapped via SYS_MMIO_MAP. */
    volatile unsigned char *lsr =
        (volatile unsigned char *)(g_uart_va + UART_LSR_OFF);
    volatile unsigned char *rbr =
        (volatile unsigned char *)(g_uart_va + UART_THR_OFF);
    if (!(*lsr & UART_LSR_DR))
        return 0;
    *out = *rbr;
    return 1;
#endif
}

static int map_tx_ring(unsigned long handle, unsigned long size) {
    if (g_tx_mapped && handle == g_tx_handle)
        return 0;
    if (g_tx_mapped) {
        __syscall5(SYS_FRAME_UNMAP, (long)g_tx_va, 0, 0, 0);
        g_tx_mapped = 0;
        g_tx_handle = 0;
        g_tx_va = 0;
        g_tx_pages = 0;
    }
    if (size == 0)
        size = 4UL * 4096UL;
    long va = __syscall5(SYS_FRAME_MAP, (long)handle, 0, 0, 0);
    if (va == 0 || va == -1)
        return -5;
    g_tx_va = (unsigned long)va;
    if (!tx_valid()) {
        __syscall5(SYS_FRAME_UNMAP, (long)g_tx_va, 0, 0, 0);
        g_tx_va = 0;
        return -5;
    }
    g_tx_handle = handle;
    g_tx_pages = size / 4096UL;
    g_tx_mapped = 1;
    return 0;
}

static int map_rx_ring(unsigned long handle, unsigned long size) {
    if (g_rx_mapped && handle == g_rx_handle)
        return 0;
    if (g_rx_mapped) {
        __syscall5(SYS_FRAME_UNMAP, (long)g_rx_va, 0, 0, 0);
        g_rx_mapped = 0;
        g_rx_handle = 0;
        g_rx_va = 0;
        g_rx_pages = 0;
    }
    if (size == 0)
        size = 4UL * 4096UL;
    long va = __syscall5(SYS_FRAME_MAP, (long)handle, 0, 0, 0);
    if (va == 0 || va == -1)
        return -5;
    g_rx_va = (unsigned long)va;
    if (!drv_ring_valid(rx_hdr(), SERIAL_TX_RING_ESZ)) {
        __syscall5(SYS_FRAME_UNMAP, (long)g_rx_va, 0, 0, 0);
        g_rx_va = 0;
        return -5;
    }
    g_rx_handle = handle;
    g_rx_pages = size / 4096UL;
    g_rx_mapped = 1;
    return 0;
}

/* Bounded UART RX poll: push raw bytes into the RX ring (7 bytes per
 * element, same wire as TX). */
static void rx_poll(void) {
    if (!g_rx_mapped)
        return;
    for (int i = 0; i < 32; i++) {
        unsigned char ch = 0;
        unsigned char elem[SERIAL_TX_RING_ESZ];
        if (!uart_getc(&ch))
            break;
        memset(elem, 0, sizeof(elem));
        elem[0] = 1;
        elem[1] = ch;
        if (!drv_ring_push(rx_hdr(), (unsigned char *)g_rx_va + 4096,
                           elem))
            break; /* ring full: drop this byte, never block */
    }
}

int main(void) {
    drv_assert_shape();
    g_my_id = (uint64_t)getpid();
    ipc_send(1, MSG_DAEMON_READY, NULL, 0, 0);

    static unsigned char rbuf[64];
    for (;;) {
        /* #750: consumer clears the wake latch BEFORE draining so a
         * producer push after the clear re-arms the wake; bounded recv
         * wait (99 ticks) is the liveness backstop. */
        if (g_tx_mapped && tx_hdr() != 0) {
            drv_ring_wake_clear(tx_hdr());
        }
        tx_drain();
        rx_poll();
        int rc = drv_recv(rbuf, sizeof(rbuf),
                          (g_tx_mapped || g_rx_mapped)
                              ? DRV_RECV_IDLE_WAIT_TICKS
                              : 0);
        if (rc < 0)
            continue;
        if ((unsigned long)rc == MSG_TYPE_PD_WAKE)
            continue;
        struct DriverRpc req;
        memset(&req, 0, sizeof(req));
        unsigned long copy = sizeof(req) < 48 ? sizeof(req) : 48;
        memcpy(&req, rbuf, copy);
        if ((unsigned long)rc != req.op)
            continue;

        struct DriverRpc rep;
        memset(&rep, 0, sizeof(rep));
        rep.op = req.op;
        rep.epoch = req.epoch;
        rep.owner_id = req.owner_id;
        rep.owner_gen = req.owner_gen;
        unsigned long dest = req.owner_id != 0 ? req.owner_id : 1;
        switch (req.op) {
        case DRV_OP_BIND:
            if (req.flags < 1) {
                rep.status = (uint16_t)(uint16_t)-22;
                break;
            }
            g_uart_phys = (unsigned long)req.arg1;
            if (uart_map((unsigned long)req.arg0, g_uart_phys,
                         (unsigned long)req.arg2) != 0) {
                rep.status = (uint16_t)(uint16_t)-5;
                break;
            }
            rep.arg0 = (uint64_t)1;
            break;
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
            if (desc.tag == DRV_CAP_TAG_SERIAL_UART) {
                if (uart_map((unsigned long)desc.handle,
                             (unsigned long)desc.phys,
                             (unsigned long)desc.size) != 0) {
                    rep.status = (uint16_t)(uint16_t)-5;
                    break;
                }
            } else if (desc.tag == DRV_CAP_TAG_SERIAL_TX) {
                int mr = map_tx_ring((unsigned long)desc.handle,
                                     (unsigned long)desc.size);
                if (mr != 0) {
                    rep.status = (uint16_t)mr;
                    break;
                }
            } else if (desc.tag == DRV_CAP_TAG_SERIAL_RX) {
                int mr = map_rx_ring((unsigned long)desc.handle,
                                     (unsigned long)desc.size);
                if (mr != 0) {
                    rep.status = (uint16_t)mr;
                    break;
                }
            } else {
                rep.status = (uint16_t)(uint16_t)-38;
                break;
            }
            rep.arg0 = (uint64_t)1;
            break;
        }
        case DRV_OP_WRITE:
            if (!g_uart_mapped) {
                rep.status = (uint16_t)(uint16_t)-38;
                break;
            }
            if (serial_pd_uart_putc((unsigned char)req.arg0) != 0) {
                rep.status = (uint16_t)(uint16_t)-11;
                break;
            }
            rep.arg0 = (uint64_t)1;
            break;
        case DRV_OP_MAP_SHM: {
            unsigned long pages = (unsigned long)req.arg1;
            if ((unsigned long)req.arg2 != SERIAL_TX_RING_ESZ || pages < 2) {
                rep.status = (uint16_t)(uint16_t)-22;
                break;
            }
            {
                int mr = map_tx_ring((unsigned long)req.arg0,
                                     pages * 4096UL);
                if (mr != 0) {
                    rep.status = (uint16_t)mr;
                    break;
                }
            }
            rep.arg0 = (uint64_t)1;
            break;
        }
        case DRV_OP_FLUSH: {
            /* Bounded full drain: the ack means every queued element was
             * emitted; a UART stall fails closed with -EAGAIN. */
            if (g_tx_mapped) {
                unsigned char elem[SERIAL_TX_RING_ESZ];
                while (drv_ring_pop(tx_hdr(),
                                    (unsigned char *)g_tx_va + 4096,
                                    elem)) {
                    unsigned long n = elem[0];
                    if (n > SERIAL_TX_RING_ESZ - 1)
                        n = SERIAL_TX_RING_ESZ - 1;
                    for (unsigned long i = 0; i < n; i++) {
                        if (serial_pd_uart_putc(elem[1 + i]) != 0) {
                            rep.status = (uint16_t)(uint16_t)-11;
                            break;
                        }
                    }
                    if (rep.status != 0)
                        break;
                }
            }
            if (rep.status == 0)
                rep.arg0 = (uint64_t)1;
            break;
        }
        default:
            rep.status = (uint16_t)(uint16_t)-38;
            break;
        }
        ipc_send(dest, MSG_TYPE_REPLY, &rep, sizeof(rep), 0);
    }
    return 0;
}
