/* Driver PD: kbd (issue #48 + #476 S1 real owner, x86_64 only).
 *
 * BIND_CAP tagged descriptors:
 *   DRV_CAP_TAG_KBD_IRQ   (IRQ): arm the keyboard IRQ for this PD;
 *   DRV_CAP_TAG_KBD_MMIO  (IO-port 0x60..0x64): grant and init i8042;
 *   DRV_CAP_TAG_KBD_INPUT (SHM): input ring (PD produces decoded keys).
 * The PD owns the PS/2 controller after bind; it polls the output buffer
 * and consumes the IRQ cap (bounded), decodes set-1 scancodes and pushes
 * decoded bytes into the input ring.  Legacy BIND is acknowledged as a
 * compatibility no-op.
 */
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
#include <string.h>
#include <syscall.h>
#include <cap/nexios_cap.h>
#include "driver_pd.h"

static uint64_t g_my_id;
static unsigned long g_irq_handle = 0;
static int g_irq_armed = 0;
static unsigned long g_kbd_phys = 0;
static unsigned long g_kbd_handle = 0;
static int g_kbd_mapped = 0;

static unsigned long g_ring_handle = 0;
static unsigned long g_ring_va = 0;
static int g_ring_mapped = 0;

#define KBD_DATA_OFF 0
#define KBD_STATUS_OFF 4
#define KBD_STATUS_OBF 0x01
#define KBD_STATUS_IBF 0x02

static const char kbd_lower[128] = {
    0,   0,   '1', '2', '3', '4', '5', '6', '7', '8', '9',  '0', '-', '=',  0,
    0,   'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p',  '[', ']', 0,    0,
    'a', 's', 'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'', '`', 0,   '\\', 'z',
    'x', 'c', 'v', 'b', 'n', 'm', ',', '.', '/', 0,   '*',  0,   ' ', 0,    0,
    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,    0,   0,   0,    0,
    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,    0,   0,   0,    0,
    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,    0,   0,   0,    0,
    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,    0,   0,   0,    0,
    0,   0,   0,   0,   0,   0,   0,   0,
};

static const char kbd_upper[128] = {
    0,   0,   '!', '@', '#', '$', '%', '^', '&', '*', '(', ')', '_', '+', 0,
    0,   'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', '{', '}', 0,   0,
    'A', 'S', 'D', 'F', 'G', 'H', 'J', 'K', 'L', ':', '"', '~', 0,   '|', 'Z',
    'X', 'C', 'V', 'B', 'N', 'M', '<', '>', '?', 0,   0,   0,   0,   0,   0,
    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
    0,   0,   0,   0,   0,   0,   0,   0,
};

static int kbd_shift = 0;
static int kbd_caps = 0;

#if defined(__x86_64__)
static inline void port_outb(unsigned long port, unsigned char val) {
    __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"((uint16_t)port));
}
static inline unsigned char port_inb(unsigned long port) {
    unsigned char val;
    __asm__ volatile("inb %1, %0" : "=a"(val) : "Nd"((uint16_t)port));
    return val;
}
#endif

static int ring_push_byte(unsigned char byte) {
    unsigned char elem[SERIAL_TX_RING_ESZ];
    if (!g_ring_mapped)
        return 0;
    memset(elem, 0, sizeof(elem));
    elem[0] = 1;
    elem[1] = byte;
    return drv_ring_push((struct drv_ring_header *)g_ring_va,
                         (unsigned char *)g_ring_va + 4096, elem);
}

static void kbd_decode_and_emit(uint8_t scancode) {
    int pressed = !(scancode & 0x80);
    uint8_t code = scancode & 0x7F;
    if (code == 0x2A || code == 0x36) {
        kbd_shift = pressed;
        return;
    }
    if (code == 0x3A && pressed) {
        kbd_caps = !kbd_caps;
        return;
    }
    if (!pressed)
        return;
    if (code == 0x1C) {
        (void)ring_push_byte('\n');
        return;
    }
    if (code == 0x0E) {
        (void)ring_push_byte('\b');
        return;
    }
    if (code == 0x0F) {
        (void)ring_push_byte('\t');
        return;
    }
    if (code >= 128)
        return;
    {
        int use_shift = (!!kbd_shift) != (!!kbd_caps);
        char c = use_shift ? kbd_upper[code] : kbd_lower[code];
        if (c)
            (void)ring_push_byte((unsigned char)c);
    }
}

static void kbd_drain_controller(void) {
#if defined(__x86_64__)
    if (!g_kbd_mapped)
        return;
    for (int i = 0; i < 16; i++) {
        unsigned char st = port_inb(g_kbd_phys + KBD_STATUS_OFF);
        if (!(st & KBD_STATUS_OBF))
            break;
        kbd_decode_and_emit(port_inb(g_kbd_phys + KBD_DATA_OFF));
    }
#endif
}

static int kbd_map_port(unsigned long handle, unsigned long phys,
                        unsigned long size) {
    if (g_kbd_mapped && handle == g_kbd_handle)
        return 0;
    if (g_kbd_mapped)
        return -1;
#if defined(__x86_64__)
    if (size == 0)
        return -1;
    g_kbd_phys = phys;
    {
        long rc = __syscall5(SYS_IOPORT_GRANT, (long)handle,
                             (long)phys, (long)size, 0);
        if (rc != 0)
            return -1;
    }
    g_kbd_handle = handle;
    /* Enable keyboard interface + scanning (bounded drain of ACK bytes). */
    {
        unsigned long bound = 100000;
        while (port_inb(g_kbd_phys + KBD_STATUS_OFF) & KBD_STATUS_IBF) {
            if (--bound == 0)
                return -1;
        }
        port_outb(g_kbd_phys + KBD_STATUS_OFF, 0xAE);
        for (int i = 0; i < 16; i++) {
            if ((port_inb(g_kbd_phys + KBD_STATUS_OFF) & KBD_STATUS_OBF) == 0)
                break;
            (void)port_inb(g_kbd_phys + KBD_DATA_OFF);
        }
        port_outb(g_kbd_phys + KBD_DATA_OFF, 0xF4);
        for (int i = 0; i < 4; i++) {
            if ((port_inb(g_kbd_phys + KBD_STATUS_OFF) & KBD_STATUS_OBF) == 0)
                break;
            (void)port_inb(g_kbd_phys + KBD_DATA_OFF);
        }
    }
    g_kbd_handle = handle;
    g_kbd_mapped = 1;
    return 0;
#else
    (void)handle;
    (void)phys;
    (void)size;
    return -38;
#endif
}

static int kbd_map_ring(unsigned long handle, unsigned long size) {
    if (g_ring_mapped && handle == g_ring_handle)
        return 0;
    if (g_ring_mapped) {
        __syscall5(SYS_FRAME_UNMAP, (long)g_ring_va, 0, 0, 0);
        g_ring_mapped = 0;
        g_ring_handle = 0;
        g_ring_va = 0;
    }
    (void)size;
    long va = __syscall5(SYS_FRAME_MAP, (long)handle, 0, 0, 0);
    if (va == 0 || va == -1)
        return -5;
    g_ring_va = (unsigned long)va;
    if (!drv_ring_valid((struct drv_ring_header *)g_ring_va,
                        SERIAL_TX_RING_ESZ)) {
        __syscall5(SYS_FRAME_UNMAP, (long)g_ring_va, 0, 0, 0);
        g_ring_va = 0;
        return -5;
    }
    g_ring_handle = handle;
    g_ring_mapped = 1;
    return 0;
}

static int kbd_arm_irq(unsigned long handle) {
    if (g_irq_armed && handle == g_irq_handle)
        return 0;
    if (handle == 0)
        return -1;
    g_irq_handle = handle;
    if (nexios_cap_irq_register((nexios_cap_t)handle, NEXIOS_IRQ_WAIT) != 0)
        return -1;
    g_irq_armed = 1;
    return 0;
}

int main(void) {
    drv_assert_shape();
    g_my_id = (uint64_t)getpid();
    ipc_send(1, MSG_DAEMON_READY, NULL, 0, 0);

    static unsigned char rbuf[64];
    for (;;) {
        kbd_drain_controller();
        if (g_irq_armed) {
            (void)nexios_cap_irq_wait_timeout((nexios_cap_t)g_irq_handle,
                                              DRV_IRQ_POLL_TICKS);
            kbd_drain_controller();
        }
        int rc = drv_recv(rbuf, sizeof(rbuf),
                          (g_ring_mapped || g_kbd_mapped)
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
        switch (req.op) {
        case DRV_OP_BIND:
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
            if (desc.op != DRV_OP_BIND_CAP) {
                rep.status = (uint16_t)(uint16_t)-22;
                break;
            }
            if (desc.tag == DRV_CAP_TAG_KBD_IRQ) {
                if (kbd_arm_irq((unsigned long)desc.handle) != 0) {
                    rep.status = (uint16_t)(uint16_t)-5;
                    break;
                }
            } else if (desc.tag == DRV_CAP_TAG_KBD_MMIO) {
                if (kbd_map_port((unsigned long)desc.handle,
                                 (unsigned long)desc.phys,
                                 (unsigned long)desc.size) != 0) {
                    rep.status = (uint16_t)(uint16_t)-5;
                    break;
                }
            } else if (desc.tag == DRV_CAP_TAG_KBD_INPUT) {
                int mr = kbd_map_ring((unsigned long)desc.handle,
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
        default:
            rep.status = (uint16_t)(uint16_t)-38;
            break;
        }
        ipc_send(rep.owner_id != 0 ? rep.owner_id : 1, MSG_TYPE_REPLY, &rep,
                 sizeof(rep), 0);
    }
    return 0;
}
