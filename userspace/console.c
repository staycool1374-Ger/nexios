/* Console PD: sole framebuffer / terminal / console owner (#476 S2).
 *
 * Receives tagged BIND_CAP descriptors (parsed by DRV_CAP_TAG_*, never
 * fixed row indices):
 *   CONSOLE_RING   SHM text ring (kernel producer, {len, char[7]} wire;
 *                  len==0 control element: byte1 = DRV console cmd)
 *   CONSOLE_STATUS DMA_REGION render/status counters
 *   SCANOUT x1..4  scanout chunks (x86 LFB MMIO; off-x86 FRAME pins over
 *                  the SDF-minted contiguous PMM backing)
 *   x86_64 LFB: no transport caps.
 *   aarch64/riscv64 virtio-gpu: VIRTIO_MMIO (0x200 slot region, page
 *                  mapped with intra-page offset) + DMA_REGION (2 pages,
 *                  polled completion; no IRQ cap).
 *   aarch64/riscv64 ramfb: FWCFG_MMIO (0x09020000/0x10100000, 4KiB) +
 *                  DMA_REGION (2 pages, fw_cfg DMA staging).
 * The kernel only discovered topology and minted frames; this PD owns
 * all device programming, queues, text/scroll/status/render, and the
 * bounded per-pass drain (CONSOLE_CELLS_PER_PASS).  Degraded binds (no
 * scanout/transport cap) fail closed: the kernel falls back to
 * serial-only text.
 */
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
#include <string.h>
#include <syscall.h>
#include <cap/nexios_cap.h>
#include "driver_pd.h"
#include "font8x16.h"

#define CONSOLE_PAGE 4096UL

/* Display backend selected from the conveyed caps. */
#define CONSOLE_BACKEND_NONE 0
#define CONSOLE_BACKEND_LFB 1
#define CONSOLE_BACKEND_VIRTIO_GPU 2
#define CONSOLE_BACKEND_RAMFB 3

#define CONSOLE_MAX_BACKING_BYTES (1280UL * 800UL * 4UL)

struct scanout_chunk {
    unsigned long handle;
    unsigned long phys;
    unsigned long size;
    unsigned long va;
    int mapped;
};

static inline void cpu_relax(void) {
#if defined(__x86_64__)
    __asm__ volatile("pause" ::: "memory");
#elif defined(__aarch64__)
    __asm__ volatile("yield" ::: "memory");
#else
    __asm__ volatile("" ::: "memory");
#endif
}

static uint32_t bswap32_u(uint32_t v) {
    return ((v & 0x000000FFU) << 24) | ((v & 0x0000FF00U) << 8) |
           ((v & 0x00FF0000U) >> 8) | ((v & 0xFF000000U) >> 24);
}

static uint64_t bswap64_u(uint64_t v) {
    return ((uint64_t)bswap32_u((uint32_t)v) << 32) |
           (uint64_t)bswap32_u((uint32_t)(v >> 32));
}

static uint64_t g_my_id;
static int g_backend;
static int g_device_ready;

static struct scanout_chunk g_scan[CONSOLE_MAX_SCANOUT_CHUNKS];
static unsigned g_scan_count;
static unsigned long g_scan_total;

static unsigned long g_ring_handle;
static unsigned long g_ring_va;
static unsigned long g_ring_pages;
static int g_ring_mapped;

static unsigned long g_status_handle;
static unsigned long g_status_va;
static unsigned long g_status_pages;
static int g_status_mapped;

static unsigned long g_virtio_handle;
static unsigned long g_virtio_va;
static unsigned long g_virtio_phys;
static unsigned long g_virtio_size;
static int g_virtio_mapped;

static unsigned long g_virtio_irq_handle;
static int g_virtio_irq_armed;

static unsigned long g_fwcfg_handle;
static unsigned long g_fwcfg_va;
static unsigned long g_fwcfg_phys;
static unsigned long g_fwcfg_size;
static int g_fwcfg_mapped;

static unsigned long g_dma_handle;
static unsigned long g_dma_va;
static unsigned long g_dma_phys;
static unsigned long g_dma_size;
static int g_dma_mapped;

/* Text grid + geometry. */
static uint32_t g_width;
static uint32_t g_height;
static uint32_t g_pitch;
static uint32_t g_cols;
static uint32_t g_rows;
static uint32_t g_bpp;
static uint32_t g_cursor_x;
static uint32_t g_cursor_row;
static uint32_t g_top_row;
static uint32_t g_fg = CONSOLE_FG;
static uint32_t g_bg = CONSOLE_BG;
static int g_fb_enabled = 1;
static int g_cursor_visible;
static int g_dirty;
static uint32_t g_dirty_y0;
static uint32_t g_dirty_y1;

static char g_status_left[96];
static char g_status_right[128];
static uint32_t g_status_left_len;
static uint32_t g_status_right_len;

static uint64_t g_cells_total;
static uint64_t g_cells_pass_max;
static uint64_t g_passes;
static uint64_t g_rejected;

static struct console_status *status_ptr(void) {
    return (struct console_status *)g_status_va;
}

static void publish_geometry(void) {
    if (!g_status_mapped || g_cols == 0 || g_rows == 0) {
        return;
    }
    struct console_status *st = status_ptr();
    __atomic_store_n(&st->mode_w, (uint64_t)g_width, __ATOMIC_RELEASE);
    __atomic_store_n(&st->mode_h, (uint64_t)g_height, __ATOMIC_RELEASE);
    __atomic_store_n(&st->pitch, (uint64_t)g_pitch, __ATOMIC_RELEASE);
    __atomic_store_n(&st->bpp, (uint64_t)g_bpp, __ATOMIC_RELEASE);
    __atomic_store_n(&st->cols, (uint64_t)g_cols, __ATOMIC_RELEASE);
    __atomic_store_n(&st->rows, (uint64_t)g_rows, __ATOMIC_RELEASE);
}

static void publish_map_state(void) {
    if (!g_status_mapped) {
        return;
    }
    struct console_status *st = status_ptr();
    int scan_mapped = g_scan_count > 0 && g_scan[0].mapped;
    __atomic_store_n(&st->scanout_mapped, (uint64_t)(scan_mapped ? 1 : 0),
                     __ATOMIC_RELEASE);
    __atomic_store_n(&st->ring_mapped, (uint64_t)(g_ring_mapped ? 1 : 0),
                     __ATOMIC_RELEASE);
    __atomic_store_n(&st->status_mapped, 1ULL, __ATOMIC_RELEASE);
}

static void publish_counters(uint64_t cells, int started) {
    if (!g_status_mapped) {
        return;
    }
    struct console_status *st = status_ptr();
    g_cells_total += cells;
    __atomic_store_n(&st->rendered_cells, g_cells_total, __ATOMIC_RELEASE);
    if (cells > g_cells_pass_max) {
        g_cells_pass_max = cells;
        __atomic_store_n(&st->pass_max_cells, g_cells_pass_max,
                         __ATOMIC_RELEASE);
    }
    if (started) {
        ++g_passes;
        __atomic_store_n(&st->passes, g_passes, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&st->cursor_row, (uint64_t)g_cursor_row,
                     __ATOMIC_RELEASE);
    __atomic_store_n(&st->rejected, g_rejected, __ATOMIC_RELEASE);
}

static void mark_dirty(uint32_t y0, uint32_t y1) {
    if (!g_device_ready || y1 <= y0) {
        return;
    }
    if (y0 > g_height) {
        y0 = g_height;
    }
    if (y1 > g_height) {
        y1 = g_height;
    }
    if (!g_dirty) {
        g_dirty_y0 = y0;
        g_dirty_y1 = y1;
        g_dirty = 1;
    } else {
        if (y0 < g_dirty_y0) {
            g_dirty_y0 = y0;
        }
        if (y1 > g_dirty_y1) {
            g_dirty_y1 = y1;
        }
    }
}

/* --- scanout pixel access (chunk-addressed, per-byte, fail-closed) --- */

static int fb_chunk_for(unsigned long off, unsigned long *chunk_out,
                        unsigned long *local_out) {
    unsigned long chunk = off / CONSOLE_MMIO_CHUNK;
    unsigned long local = off % CONSOLE_MMIO_CHUNK;
    if (chunk >= g_scan_count) {
        return 0;
    }
    if (!g_scan[chunk].mapped || g_scan[chunk].va == 0) {
        return 0;
    }
    if (local >= g_scan[chunk].size) {
        return 0;
    }
    *chunk_out = chunk;
    *local_out = local;
    return 1;
}

static void fb_put(unsigned long off, unsigned char value) {
    if (!g_fb_enabled) {
        return;
    }
    unsigned long chunk;
    unsigned long local;
    if (!fb_chunk_for(off, &chunk, &local)) {
        return;
    }
    ((volatile unsigned char *)g_scan[chunk].va)[local] = value;
}

static void fb_store_pixel(unsigned long off, uint32_t color) {
    uint32_t bytes = g_bpp / 8U;
    if (bytes < 3) {
        return;
    }
    fb_put(off + 0, (unsigned char)(color & 0xFF));
    fb_put(off + 1, (unsigned char)((color >> 8) & 0xFF));
    fb_put(off + 2, (unsigned char)((color >> 16) & 0xFF));
    if (bytes > 3) {
        fb_put(off + 3, 0xFF); /* alpha for >24bpp (LEARNINGS) */
    }
}

static void fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                      uint32_t color) {
    if (!g_device_ready || x >= g_width || y >= g_height) {
        return;
    }
    if (x + w > g_width) {
        w = g_width - x;
    }
    if (y + h > g_height) {
        h = g_height - y;
    }
    uint32_t bpp_bytes = g_bpp / 8U;
    if (bpp_bytes == 0) {
        return;
    }
    for (uint32_t row = 0; row < h; ++row) {
        unsigned long base = (unsigned long)(y + row) * g_pitch +
                             (unsigned long)x * bpp_bytes;
        for (uint32_t col = 0; col < w; ++col) {
            fb_store_pixel(base + (unsigned long)col * bpp_bytes, color);
        }
    }
    mark_dirty(y, y + h);
}

static void draw_glyph(uint32_t cx, uint32_t cy, unsigned char ch,
                       uint32_t fg, uint32_t bg) {
    if (!g_device_ready) {
        return;
    }
    if (ch < 0x20 || ch > 0x7E) {
        ch = '?';
    }
    const uint8_t *glyph = font8x16[ch - 0x20];
    uint32_t bpp_bytes = g_bpp / 8U;
    if (bpp_bytes < 3) {
        return;
    }
    uint32_t px0 = cx * FONT_WIDTH;
    uint32_t py0 = cy * FONT_HEIGHT;
    if (px0 + FONT_WIDTH > g_width || py0 + FONT_HEIGHT > g_height) {
        return;
    }
    for (uint32_t row = 0; row < FONT_HEIGHT; ++row) {
        uint8_t bits = glyph[row];
        unsigned long base =
            (unsigned long)(py0 + row) * g_pitch +
            (unsigned long)px0 * bpp_bytes;
        for (uint32_t col = 0; col < FONT_WIDTH; ++col) {
            uint32_t color =
                (bits & (0x80u >> col)) ? fg : bg;
            fb_store_pixel(base + (unsigned long)col * bpp_bytes, color);
        }
    }
    mark_dirty(py0, py0 + FONT_HEIGHT);
}

static uint32_t phys_row(uint32_t logical) {
    if (g_rows == 0) {
        return 0;
    }
    return (g_top_row + logical) % g_rows;
}

static void clear_row(uint32_t logical) {
    if (g_rows == 0) {
        return;
    }
    fill_rect(0, phys_row(logical) * FONT_HEIGHT, g_width, FONT_HEIGHT, g_bg);
}

static void clear_text_area(void) {
    if (!g_device_ready || g_rows == 0) {
        return;
    }
    fill_rect(0, 0, g_width, g_rows * FONT_HEIGHT, g_bg);
    g_cursor_x = 0;
    g_cursor_row = 0;
    g_top_row = 0;
}

static void scroll_one(void) {
    if (g_rows == 0) {
        return;
    }
    g_top_row = (g_top_row + 1) % g_rows;
    g_cursor_row = g_rows - 1;
    clear_row(g_rows - 1);
}

static void newline(void) {
    g_cursor_x = 0;
    if (g_cursor_row + 1 >= g_rows) {
        scroll_one();
    } else {
        ++g_cursor_row;
        clear_row(g_cursor_row);
    }
}

/* Render one character; returns 1 when a glyph cell was drawn. */
static int put_char(unsigned char ch) {
    if (!g_fb_enabled) {
        return 0;
    }
    if (ch == '\n') {
        newline();
        return 0;
    }
    if (ch == '\r') {
        g_cursor_x = 0;
        return 0;
    }
    if (ch == '\b') {
        if (g_cursor_x > 0) {
            --g_cursor_x;
        }
        draw_glyph(g_cursor_x, phys_row(g_cursor_row), ' ', g_fg, g_bg);
        return 1;
    }
    if (g_cols == 0) {
        return 0;
    }
    draw_glyph(g_cursor_x, phys_row(g_cursor_row), ch, g_fg, g_bg);
    ++g_cursor_x;
    if (g_cursor_x >= g_cols) {
        newline();
    }
    return 1;
}

static void draw_cursor(void) {
    if (!g_device_ready || g_rows == 0 || !g_fb_enabled) {
        return;
    }
    uint32_t color = g_cursor_visible ? g_fg : g_bg;
    fill_rect(g_cursor_x * FONT_WIDTH,
              phys_row(g_cursor_row) * FONT_HEIGHT, FONT_WIDTH,
              FONT_HEIGHT, color);
}

static void draw_status_bar(void) {
    if (!g_device_ready || g_rows == 0 || !g_fb_enabled) {
        return;
    }
    uint32_t sb_y = g_rows * FONT_HEIGHT;
    uint32_t sb_h = CONSOLE_STATUS_BAR_ROWS * FONT_HEIGHT;
    if (sb_y + sb_h > g_height) {
        return;
    }
    fill_rect(0, sb_y, g_width, sb_h, 0x0D1117);
    fill_rect(0, sb_y, g_width, 2, 0x30363D);
    uint32_t text_y = sb_y + FONT_HEIGHT;
    uint32_t x = 2 * FONT_WIDTH;
    for (uint32_t i = 0; i < g_status_left_len; ++i) {
        if (x + FONT_WIDTH > g_width) {
            break;
        }
        draw_glyph(x / FONT_WIDTH, text_y / FONT_HEIGHT, g_status_left[i],
                   0xC0C0C0, 0x0D1117);
        x += FONT_WIDTH;
    }
    if (g_status_right_len > 0) {
        uint32_t rx = 0;
        if ((g_status_right_len + 2) * FONT_WIDTH < g_width) {
            rx = g_width - (g_status_right_len + 2) * FONT_WIDTH;
        }
        for (uint32_t i = 0; i < g_status_right_len; ++i) {
            if (rx + FONT_WIDTH > g_width) {
                break;
            }
            draw_glyph(rx / FONT_WIDTH, text_y / FONT_HEIGHT,
                       g_status_right[i], 0x00AAFF, 0x0D1117);
            rx += FONT_WIDTH;
        }
    }
}

static void draw_splash(void) {
    if (!g_device_ready || !g_fb_enabled) {
        return;
    }
    clear_text_area();
    fill_rect(0, 0, g_width, g_rows * FONT_HEIGHT, 0x0A0A10);
    static const char title[] = "NexIOS RTOS";
    static const char hint[] = "Type 'help' for available commands";
    uint32_t total_rows = g_height / FONT_HEIGHT;
    uint32_t title_row = total_rows > 4 ? total_rows / 2 - 2 : 0;
    uint32_t title_x = (g_cols > (sizeof(title) - 1))
                           ? (g_cols - (sizeof(title) - 1)) / 2
                           : 0;
    for (uint32_t i = 0; i < sizeof(title) - 1; ++i) {
        draw_glyph(title_x + i, title_row, (unsigned char)title[i],
                   0x00FF00, 0x0A0A10);
    }
    uint32_t hint_row = title_row + 2;
    if (hint_row < g_rows) {
        uint32_t hint_x = (g_cols > (sizeof(hint) - 1))
                              ? (g_cols - (sizeof(hint) - 1)) / 2
                              : 0;
        for (uint32_t i = 0; i < sizeof(hint) - 1; ++i) {
            draw_glyph(hint_x + i, hint_row, (unsigned char)hint[i],
                       0x606060, 0x0A0A10);
        }
    }
    g_cursor_x = 0;
    g_cursor_row = 0;
    g_top_row = 0;
}

/* --- control element handling --- */

static void status_append(char *buf, uint32_t *len, uint32_t cap,
                          const unsigned char *chunk, uint32_t n) {
    for (uint32_t i = 0; i < n && *len + 1 < cap; ++i) {
        if (chunk[i] == 0) {
            break;
        }
        buf[(*len)++] = (char)chunk[i];
    }
    buf[*len] = '\0';
}

static void handle_control(const unsigned char *elem) {
    /* elem points at the 8-byte element: elem[0]==0, elem[1]=cmd,
     * elem[2..7]=payload. */
    const unsigned char cmd = elem[1];
    const unsigned char *p = &elem[2];
    switch (cmd) {
    case CONSOLE_CMD_SET_FG:
        g_fg = ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
        break;
    case CONSOLE_CMD_SET_BG:
        g_bg = ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
        break;
    case CONSOLE_CMD_CLEAR:
        clear_text_area();
        draw_status_bar();
        break;
    case CONSOLE_CMD_CURSOR_VISIBLE:
        g_cursor_visible = p[0] != 0;
        draw_cursor();
        break;
    case CONSOLE_CMD_FB_ENABLED:
        g_fb_enabled = p[0] != 0;
        break;
    case CONSOLE_CMD_SCROLL:
        scroll_one();
        break;
    case CONSOLE_CMD_STATUS_CLEAR_L:
        g_status_left_len = 0;
        g_status_left[0] = '\0';
        break;
    case CONSOLE_CMD_STATUS_CHUNK_L:
        status_append(g_status_left, &g_status_left_len,
                      sizeof(g_status_left), p, 5);
        break;
    case CONSOLE_CMD_STATUS_CLEAR_R:
        g_status_right_len = 0;
        g_status_right[0] = '\0';
        break;
    case CONSOLE_CMD_STATUS_CHUNK_R:
        status_append(g_status_right, &g_status_right_len,
                      sizeof(g_status_right), p, 5);
        break;
    case CONSOLE_CMD_STATUS_DRAW:
        draw_status_bar();
        break;
    case CONSOLE_CMD_SPLASH:
        draw_splash();
        break;
    default:
        ++g_rejected;
        break;
    }
}

/* --- ring drain (bounded by CONSOLE_CELLS_PER_PASS, peek-before-pop) --- */

static int ring_valid(void) {
    if (!g_ring_mapped || g_ring_va == 0) {
        return 0;
    }
    return drv_ring_valid((struct drv_ring_header *)g_ring_va,
                          CONSOLE_RING_ESZ);
}

static long ring_peek_len(void) {
    if (!ring_valid()) {
        return -1;
    }
    struct drv_ring_header *h = (struct drv_ring_header *)g_ring_va;
    uint64_t cap = __atomic_load_n(&h->capacity, __ATOMIC_ACQUIRE);
    uint64_t esz = __atomic_load_n(&h->element_size, __ATOMIC_ACQUIRE);
    if (cap == 0 || esz == 0) {
        return -1;
    }
    uint64_t head = __atomic_load_n(&h->head, __ATOMIC_ACQUIRE);
    uint64_t tail = __atomic_load_n(&h->tail, __ATOMIC_RELAXED);
    if (head == tail) {
        return -1;
    }
    const unsigned char *base =
        (const unsigned char *)g_ring_va + CONSOLE_PAGE;
    unsigned long off =
        (unsigned long)(((tail / esz) * esz) & (cap - 1));
    unsigned long n = base[off];
    if (n > esz - 1) {
        n = esz - 1;
    }
    return (long)n;
}

static void console_drain(void) {
    unsigned char elem[CONSOLE_RING_ESZ];
    uint64_t cells = 0;
    uint64_t ops = 0;
    int started = 0;
    int touched = 0;
    if (!g_device_ready || !ring_valid() || g_rows == 0) {
        return;
    }
    if (__atomic_load_n(&((struct drv_ring_header *)g_ring_va)->drain_hold,
                        __ATOMIC_ACQUIRE) != 0) {
        return;
    }
    while (cells < CONSOLE_CELLS_PER_PASS &&
           ops < CONSOLE_CELLS_PER_PASS) {
        long n = ring_peek_len();
        if (n < 0) {
            break;
        }
        if (n == 0) {
            if (!drv_ring_pop((struct drv_ring_header *)g_ring_va,
                              (unsigned char *)g_ring_va + CONSOLE_PAGE,
                              elem)) {
                break;
            }
            if (elem[0] != 0) {
                ++g_rejected;
                break;
            }
            handle_control(elem);
            touched = 1;
            ++ops;
            continue;
        }
        if ((uint64_t)n > CONSOLE_CELLS_PER_PASS - cells) {
            break; /* would cross the pass budget: next pass takes it */
        }
        if (!drv_ring_pop((struct drv_ring_header *)g_ring_va,
                          (unsigned char *)g_ring_va + CONSOLE_PAGE,
                          elem)) {
            break;
        }
        if ((long)elem[0] != n) {
            ++g_rejected;
            break;
        }
        started = 1;
        touched = 1;
        for (long i = 0; i < n; ++i) {
            cells += (uint64_t)put_char(elem[1 + i]);
        }
        ++ops;
    }
    if (started || touched) {
        publish_counters(cells, started);
    }
}

/* --- fw_cfg MMIO helpers (ramfb path, aarch64/riscv64 only) --- */

static inline void fwcfg_barrier(void) {
    __asm__ volatile("" ::: "memory");
}

static void fwcfg_select(uint16_t selector) {
    volatile uint16_t *sel =
        (volatile uint16_t *)(g_fwcfg_va + 0x08UL);
    *sel = (uint16_t)((selector << 8) | (selector >> 8));
    fwcfg_barrier();
}

static uint8_t fwcfg_read_byte(void) {
    volatile uint8_t *data = (volatile uint8_t *)(g_fwcfg_va + 0x00UL);
    uint8_t v = *data;
    fwcfg_barrier();
    return v;
}

static void fwcfg_read_bytes(void *dst, uint32_t len) {
    uint8_t *out = (uint8_t *)dst;
    for (uint32_t i = 0; i < len; ++i) {
        out[i] = fwcfg_read_byte();
    }
}

static uint32_t fwcfg_read_be32(void) {
    uint8_t b[4];
    fwcfg_read_bytes(b, 4);
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
           ((uint32_t)b[2] << 8) | (uint32_t)b[3];
}

static int fwcfg_probe(void) {
    if (!g_fwcfg_mapped || g_fwcfg_va == 0) {
        return -1;
    }
    fwcfg_select(0x0000U);
    char sig[5] = {};
    fwcfg_read_bytes(sig, 4);
    if (sig[0] != 'Q' || sig[1] != 'E' || sig[2] != 'M' || sig[3] != 'U') {
        return -1;
    }
    return 0;
}

static int fwcfg_find_file(const char *name, uint16_t *selector_out) {
    if (name == NULL || selector_out == NULL) {
        return -1;
    }
    unsigned long want = 0;
    while (want < 56 && name[want] != '\0') {
        ++want;
    }
    if (want == 0 || want >= 56 || name[want] != '\0') {
        return -1;
    }
    fwcfg_select(0x0019U);
    uint32_t count = fwcfg_read_be32();
    if (count == 0 || count > 128) {
        return -1;
    }
    for (uint32_t i = 0; i < count; ++i) {
        uint8_t e[64];
        fwcfg_read_bytes(e, 64);
        uint16_t sel = (uint16_t)(((uint16_t)e[4] << 8) | e[5]);
        if (sel == 0) {
            continue;
        }
        unsigned long j = 0;
        while (j < want && e[8 + j] == (uint8_t)name[j]) {
            ++j;
        }
        if (j == want && e[8 + j] == '\0') {
            *selector_out = sel;
            return 0;
        }
    }
    return -1;
}

static int fwcfg_dma_write(uint16_t selector, const void *src,
                           uint32_t len) {
    const unsigned long acc_off = 0x1100UL;
    const unsigned long payload_off = 0x1120UL;
    if (!g_dma_mapped || g_dma_va == 0 || g_dma_phys == 0 ||
        selector == 0 || src == NULL || len == 0 ||
        payload_off + len > g_dma_size) {
        return -1;
    }
    uint8_t *acc = (uint8_t *)(g_dma_va + acc_off);
    memcpy((void *)(g_dma_va + payload_off), src, len);
    uint32_t control = 0x00000008UL | 0x00000010UL |
                       ((uint32_t)selector << 16);
    uint64_t payload_phys = (uint64_t)g_dma_phys + payload_off;
    /* Access struct wire order is big-endian. */
    acc[0] = (uint8_t)(control >> 24);
    acc[1] = (uint8_t)(control >> 16);
    acc[2] = (uint8_t)(control >> 8);
    acc[3] = (uint8_t)control;
    acc[4] = (uint8_t)(len >> 24);
    acc[5] = (uint8_t)(len >> 16);
    acc[6] = (uint8_t)(len >> 8);
    acc[7] = (uint8_t)len;
    acc[8] = (uint8_t)(payload_phys >> 56);
    acc[9] = (uint8_t)(payload_phys >> 48);
    acc[10] = (uint8_t)(payload_phys >> 40);
    acc[11] = (uint8_t)(payload_phys >> 32);
    acc[12] = (uint8_t)(payload_phys >> 24);
    acc[13] = (uint8_t)(payload_phys >> 16);
    acc[14] = (uint8_t)(payload_phys >> 8);
    acc[15] = (uint8_t)payload_phys;
    fwcfg_barrier();
    fwcfg_select(selector);
    uint64_t acc_phys = (uint64_t)g_dma_phys + acc_off;
    volatile uint64_t *dma_reg = (volatile uint64_t *)(g_fwcfg_va + 0x10UL);
    *dma_reg = bswap64_u(acc_phys);
    fwcfg_barrier();
    volatile uint32_t *ctrl_reg = (volatile uint32_t *)acc;
    for (int timeout = 0; timeout < 1000000; ++timeout) {
        uint32_t raw = *ctrl_reg;
        uint32_t host = bswap32_u(raw);
        fwcfg_barrier();
        if (host == 0) {
            return 0;
        }
        if ((host & 1U) != 0) {
            return -1;
        }
        cpu_relax();
    }
    return -1;
}

/* --- ramfb setup (off-x86) --- */

static int ramfb_setup(uint32_t width, uint32_t height) {
    if (width == 0 || height == 0 || width > 1280 || height > 800 ||
        g_scan_count == 0 || g_scan[0].phys == 0) {
        return -1;
    }
    if (fwcfg_probe() != 0) {
        return -1;
    }
    uint16_t selector = 0;
    if (fwcfg_find_file("etc/ramfb", &selector) != 0) {
        return -1;
    }
    struct {
        uint64_t addr_be;
        uint32_t fourcc_be;
        uint32_t flags_be;
        uint32_t width_be;
        uint32_t height_be;
        uint32_t stride_be;
    } __attribute__((packed)) cfg;
    cfg.addr_be = bswap64_u((uint64_t)g_scan[0].phys);
    cfg.fourcc_be = bswap32_u(0x34325258U); /* XR24 */
    cfg.flags_be = 0;
    cfg.width_be = bswap32_u(width);
    cfg.height_be = bswap32_u(height);
    cfg.stride_be = bswap32_u(width * 4U);
    if (fwcfg_dma_write(selector, &cfg, (uint32_t)sizeof(cfg)) != 0) {
        return -1;
    }
    g_width = width;
    g_height = height;
    g_pitch = width * 4U;
    g_bpp = 32;
    return 0;
}

/* --- virtio-gpu MMIO transport (off-x86) --- */

#define VIO_MMIO_MAGIC 0x000
#define VIO_MMIO_VERSION 0x004
#define VIO_MMIO_DEVICE_ID 0x008
#define VIO_MMIO_DEVICE_FEATURES 0x010
#define VIO_MMIO_DEVICE_FEATURES_SEL 0x014
#define VIO_MMIO_DRIVER_FEATURES 0x020
#define VIO_MMIO_DRIVER_FEATURES_SEL 0x024
#define VIO_MMIO_GUEST_PAGE_SIZE 0x028
#define VIO_MMIO_QUEUE_SEL 0x030
#define VIO_MMIO_QUEUE_NUM_MAX 0x034
#define VIO_MMIO_QUEUE_NUM 0x038
#define VIO_MMIO_QUEUE_ALIGN 0x03c
#define VIO_MMIO_QUEUE_PFN 0x040
#define VIO_MMIO_QUEUE_READY 0x044
#define VIO_MMIO_QUEUE_NOTIFY 0x050
#define VIO_MMIO_INTERRUPT_STATUS 0x060
#define VIO_MMIO_INTERRUPT_ACK 0x064
#define VIO_MMIO_STATUS 0x070
#define VIO_MMIO_QUEUE_DESC_LOW 0x080
#define VIO_MMIO_QUEUE_DESC_HIGH 0x084
#define VIO_MMIO_QUEUE_DRIVER_LOW 0x090
#define VIO_MMIO_QUEUE_DRIVER_HIGH 0x094
#define VIO_MMIO_QUEUE_DEVICE_LOW 0x0a0
#define VIO_MMIO_QUEUE_DEVICE_HIGH 0x0a4

#define VIO_MAGIC_VALUE 0x74726976U
#define VIO_STATUS_RESET 0x00
#define VIO_STATUS_ACK 0x01
#define VIO_STATUS_DRIVER 0x02
#define VIO_STATUS_DRIVER_OK 0x04
#define VIO_STATUS_FEATURES_OK 0x08
#define VIO_F_VERSION_1 (1ULL << 32)

#define VIO_QUEUE_SIZE 8U
#define VIO_DMA_QUEUE_DESC_OFF 0x0000UL
#define VIO_DMA_QUEUE_AVAIL_OFF 0x0080UL
#define VIO_DMA_QUEUE_USED_OFF 0x1000UL
#define VIO_DMA_CMD_OFF 0x1100UL
#define VIO_DMA_RESP_OFF 0x1500UL

static uint32_t vread32(unsigned long off) {
    return *(volatile uint32_t *)(g_virtio_va + off);
}

static void vwrite32(unsigned long off, uint32_t value) {
    *(volatile uint32_t *)(g_virtio_va + off) = value;
    fwcfg_barrier();
}

static uint32_t g_vq_avail_idx;
static uint32_t g_vq_used_last;
static int g_virtio_irq_seen;

struct vio_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} __attribute__((packed));

struct vio_ctrl_hdr {
    uint32_t type;
    uint32_t flags;
    uint64_t fence_id;
    uint32_t ctx_id;
    uint32_t padding;
} __attribute__((packed));

struct vio_rect {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
} __attribute__((packed));

struct vio_display_one {
    struct vio_rect rect;
    uint32_t enabled;
    uint32_t flags;
} __attribute__((packed));

struct vio_display_info {
    struct vio_ctrl_hdr hdr;
    struct vio_display_one pmodes[16];
} __attribute__((packed));

struct vio_create_2d {
    struct vio_ctrl_hdr hdr;
    uint32_t resource_id;
    uint32_t format;
    uint32_t width;
    uint32_t height;
} __attribute__((packed));

struct vio_attach_backing {
    struct vio_ctrl_hdr hdr;
    uint32_t resource_id;
    uint32_t nr_entries;
} __attribute__((packed));

struct vio_mem_entry {
    uint64_t addr;
    uint32_t length;
    uint32_t padding;
} __attribute__((packed));

struct vio_set_scanout {
    struct vio_ctrl_hdr hdr;
    struct vio_rect rect;
    uint32_t scanout_id;
    uint32_t resource_id;
} __attribute__((packed));

struct vio_transfer {
    struct vio_ctrl_hdr hdr;
    struct vio_rect rect;
    uint64_t offset;
    uint32_t resource_id;
    uint32_t padding;
} __attribute__((packed));

struct vio_flush {
    struct vio_ctrl_hdr hdr;
    struct vio_rect rect;
    uint32_t resource_id;
    uint32_t padding;
} __attribute__((packed));

#define VIO_CMD_GET_DISPLAY_INFO 0x0100U
#define VIO_CMD_RESOURCE_CREATE_2D 0x0101U
#define VIO_CMD_SET_SCANOUT 0x0103U
#define VIO_CMD_RESOURCE_FLUSH 0x0104U
#define VIO_CMD_TRANSFER_TO_HOST_2D 0x0105U
#define VIO_CMD_RESOURCE_ATTACH_BACKING 0x0106U
#define VIO_RESP_OK_NODATA 0x1100U
#define VIO_RESP_OK_DISPLAY_INFO 0x1101U
#define VIO_FORMAT_B8G8R8X8_UNORM 2U
#define VIO_RESOURCE_ID 1U

static int vio_submit(const void *req, uint32_t req_len, uint32_t resp_len,
                      uint32_t expected_type) {
    if (!g_dma_mapped || g_dma_va == 0 || g_dma_phys == 0 || req == NULL ||
        req_len == 0 || req_len > 1024 || resp_len < 4 ||
        resp_len > 1024) {
        return -1;
    }
    uint8_t *cmd = (uint8_t *)(g_dma_va + VIO_DMA_CMD_OFF);
    uint8_t *resp = (uint8_t *)(g_dma_va + VIO_DMA_RESP_OFF);
    memcpy(cmd, req, req_len);
    memset(resp, 0, resp_len);
    struct vio_desc *desc =
        (struct vio_desc *)(g_dma_va + VIO_DMA_QUEUE_DESC_OFF);
    desc[0].addr = (uint64_t)g_dma_phys + VIO_DMA_CMD_OFF;
    desc[0].len = req_len;
    desc[0].flags = 1; /* NEXT */
    desc[0].next = 1;
    desc[1].addr = (uint64_t)g_dma_phys + VIO_DMA_RESP_OFF;
    desc[1].len = resp_len;
    desc[1].flags = 2; /* WRITE */
    desc[1].next = 0;
    uint8_t *avail = (uint8_t *)(g_dma_va + VIO_DMA_QUEUE_AVAIL_OFF);
    *(volatile uint16_t *)(avail + 0) = 0; /* flags */
    uint16_t *ring = (uint16_t *)(avail + 4);
    volatile uint16_t *avail_idx = (volatile uint16_t *)(avail + 2);
    /* #774: snapshot_restore rewinds the console PD .data while the shared
     * DMA frame and QEMU queue keep their indices; read the live ring idx
     * instead of a cached global so the queue never moves backwards. */
    uint16_t cur_avail = *avail_idx;
    ring[cur_avail % VIO_QUEUE_SIZE] = 0;
    fwcfg_barrier();
    *avail_idx = (uint16_t)(cur_avail + 1);
    g_vq_avail_idx = (uint32_t)(cur_avail + 1);
    fwcfg_barrier();
    volatile uint16_t *used_idx =
        (volatile uint16_t *)(g_dma_va + VIO_DMA_QUEUE_USED_OFF + 2);
    uint16_t wait_last = *used_idx;
    vwrite32(VIO_MMIO_QUEUE_NOTIFY, 0);
    int timeout = 1000000;
    while (timeout-- > 0 && *used_idx == wait_last) {
        cpu_relax();
    }
    if (timeout <= 0) {
        return -1;
    }
    g_vq_used_last = (uint32_t)(*used_idx);
    uint32_t isr = vread32(VIO_MMIO_INTERRUPT_STATUS);
    if (isr != 0) {
        vwrite32(VIO_MMIO_INTERRUPT_ACK, isr);
        g_virtio_irq_seen = 1;
    }
    uint32_t type = 0;
    memcpy(&type, resp, 4);
    if (type != expected_type) {
        return -1;
    }
    return 0;
}

static int virtio_gpu_setup(void) {
    if (!g_virtio_mapped || g_virtio_va == 0 || !g_dma_mapped ||
        g_dma_size < 0x2000UL) {
        return -1;
    }
    if (vread32(VIO_MMIO_MAGIC) != VIO_MAGIC_VALUE) {
        return -1;
    }
    uint32_t version = vread32(VIO_MMIO_VERSION);
    if (version != 1U && version != 2U) {
        return -1;
    }
    if (vread32(VIO_MMIO_DEVICE_ID) != 16U) {
        return -1;
    }
    vwrite32(VIO_MMIO_STATUS, VIO_STATUS_RESET);
    for (int i = 0; i < 100; ++i) {
        if (vread32(VIO_MMIO_STATUS) == VIO_STATUS_RESET) {
            break;
        }
        cpu_relax();
    }
    vwrite32(VIO_MMIO_STATUS, VIO_STATUS_ACK);
    vwrite32(VIO_MMIO_STATUS, VIO_STATUS_ACK | VIO_STATUS_DRIVER);
    vwrite32(VIO_MMIO_DEVICE_FEATURES_SEL, 0);
    uint64_t dev_lo = vread32(VIO_MMIO_DEVICE_FEATURES);
    vwrite32(VIO_MMIO_DEVICE_FEATURES_SEL, 1);
    uint64_t dev_hi = vread32(VIO_MMIO_DEVICE_FEATURES);
    uint64_t accepted = VIO_F_VERSION_1 & ((dev_hi << 32) | dev_lo);
    vwrite32(VIO_MMIO_DRIVER_FEATURES_SEL, 0);
    vwrite32(VIO_MMIO_DRIVER_FEATURES, (uint32_t)(accepted & 0xFFFFFFFFULL));
    vwrite32(VIO_MMIO_DRIVER_FEATURES_SEL, 1);
    vwrite32(VIO_MMIO_DRIVER_FEATURES, (uint32_t)(accepted >> 32));
    vwrite32(VIO_MMIO_STATUS, VIO_STATUS_ACK | VIO_STATUS_DRIVER |
                                 VIO_STATUS_FEATURES_OK);
    if ((vread32(VIO_MMIO_STATUS) & VIO_STATUS_FEATURES_OK) == 0) {
        return -1;
    }
    memset((void *)g_dma_va, 0, 0x2000UL);
    if (version == 1U) {
        vwrite32(VIO_MMIO_GUEST_PAGE_SIZE, 4096U);
        vwrite32(VIO_MMIO_QUEUE_SEL, 0);
        fwcfg_barrier();
        if (vread32(VIO_MMIO_QUEUE_NUM_MAX) == 0) {
            return -1;
        }
        vwrite32(VIO_MMIO_QUEUE_NUM, VIO_QUEUE_SIZE);
        vwrite32(VIO_MMIO_QUEUE_ALIGN, 4096U);
        vwrite32(VIO_MMIO_QUEUE_PFN, (uint32_t)(g_dma_phys / 4096UL));
    } else {
        vwrite32(VIO_MMIO_QUEUE_SEL, 0);
        fwcfg_barrier();
        if (vread32(VIO_MMIO_QUEUE_NUM_MAX) == 0) {
            return -1;
        }
        vwrite32(VIO_MMIO_QUEUE_NUM, VIO_QUEUE_SIZE);
        uint64_t desc_phys = (uint64_t)g_dma_phys + VIO_DMA_QUEUE_DESC_OFF;
        uint64_t avail_phys = (uint64_t)g_dma_phys + VIO_DMA_QUEUE_AVAIL_OFF;
        uint64_t used_phys = (uint64_t)g_dma_phys + VIO_DMA_QUEUE_USED_OFF;
        vwrite32(VIO_MMIO_QUEUE_DESC_LOW, (uint32_t)(desc_phys & 0xFFFFFFFFULL));
        vwrite32(VIO_MMIO_QUEUE_DESC_HIGH, (uint32_t)(desc_phys >> 32));
        vwrite32(VIO_MMIO_QUEUE_DRIVER_LOW,
                 (uint32_t)(avail_phys & 0xFFFFFFFFULL));
        vwrite32(VIO_MMIO_QUEUE_DRIVER_HIGH, (uint32_t)(avail_phys >> 32));
        vwrite32(VIO_MMIO_QUEUE_DEVICE_LOW,
                 (uint32_t)(used_phys & 0xFFFFFFFFULL));
        vwrite32(VIO_MMIO_QUEUE_DEVICE_HIGH, (uint32_t)(used_phys >> 32));
        vwrite32(VIO_MMIO_QUEUE_READY, 1);
        if ((vread32(VIO_MMIO_QUEUE_READY) & 1U) == 0) {
            return -1;
        }
    }
    vwrite32(VIO_MMIO_STATUS, VIO_STATUS_ACK | VIO_STATUS_DRIVER |
                                 VIO_STATUS_FEATURES_OK | VIO_STATUS_DRIVER_OK);
    g_vq_avail_idx = 0;
    g_vq_used_last = 0;

    struct vio_ctrl_hdr get_display = {VIO_CMD_GET_DISPLAY_INFO, 0, 0, 0, 0};
    if (vio_submit(&get_display, sizeof(get_display),
                   sizeof(struct vio_display_info),
                   VIO_RESP_OK_DISPLAY_INFO) != 0) {
        return -1;
    }
    const struct vio_display_info *info =
        (const struct vio_display_info *)(g_dma_va + VIO_DMA_RESP_OFF);
    uint32_t width = info->pmodes[0].rect.width;
    uint32_t height = info->pmodes[0].rect.height;
    if (!info->pmodes[0].enabled || width == 0 || height == 0 ||
        width > 1280 || height > 800 ||
        (uint64_t)width * height * 4ULL > g_scan_total) {
        return -1;
    }
    uint32_t span = width * height * 4U;
    if (g_scan_count == 0 || g_scan[0].phys == 0) {
        return -1;
    }
    struct vio_create_2d create = {
        {VIO_CMD_RESOURCE_CREATE_2D, 0, 0, 0, 0},
        VIO_RESOURCE_ID, VIO_FORMAT_B8G8R8X8_UNORM, width, height};
    if (vio_submit(&create, sizeof(create), sizeof(struct vio_ctrl_hdr),
                   VIO_RESP_OK_NODATA) != 0) {
        return -1;
    }
    struct {
        struct vio_attach_backing attach;
        struct vio_mem_entry entry;
    } __attribute__((packed)) attach;
    memset(&attach, 0, sizeof(attach));
    attach.attach.hdr.type = VIO_CMD_RESOURCE_ATTACH_BACKING;
    attach.attach.resource_id = VIO_RESOURCE_ID;
    attach.attach.nr_entries = 1;
    attach.entry.addr = (uint64_t)g_scan[0].phys;
    attach.entry.length = span;
    attach.entry.padding = 0;
    if (vio_submit(&attach, (uint32_t)sizeof(attach),
                   sizeof(struct vio_ctrl_hdr), VIO_RESP_OK_NODATA) != 0) {
        return -1;
    }
    struct vio_set_scanout scan;
    memset(&scan, 0, sizeof(scan));
    scan.hdr.type = VIO_CMD_SET_SCANOUT;
    scan.rect.x = 0;
    scan.rect.y = 0;
    scan.rect.width = width;
    scan.rect.height = height;
    scan.scanout_id = 0;
    scan.resource_id = VIO_RESOURCE_ID;
    if (vio_submit(&scan, sizeof(scan), sizeof(struct vio_ctrl_hdr),
                   VIO_RESP_OK_NODATA) != 0) {
        return -1;
    }
    g_width = width;
    g_height = height;
    g_pitch = width * 4U;
    g_bpp = 32;
    return 0;
}

static int virtio_gpu_present(void) {
    if (g_backend != CONSOLE_BACKEND_VIRTIO_GPU || !g_dirty ||
        g_dirty_y1 <= g_dirty_y0 || g_pitch == 0) {
        return 0;
    }
    uint32_t y0 = g_dirty_y0;
    uint32_t y1 = g_dirty_y1;
    if (y1 > g_height) {
        y1 = g_height;
    }
    struct vio_transfer xfer;
    memset(&xfer, 0, sizeof(xfer));
    xfer.hdr.type = VIO_CMD_TRANSFER_TO_HOST_2D;
    xfer.rect.x = 0;
    xfer.rect.y = y0;
    xfer.rect.width = g_width;
    xfer.rect.height = y1 - y0;
    xfer.offset = (uint64_t)y0 * g_pitch;
    xfer.resource_id = VIO_RESOURCE_ID;
    if (vio_submit(&xfer, sizeof(xfer), sizeof(struct vio_ctrl_hdr),
                   VIO_RESP_OK_NODATA) != 0) {
        return -1;
    }
    struct vio_flush flush;
    memset(&flush, 0, sizeof(flush));
    flush.hdr.type = VIO_CMD_RESOURCE_FLUSH;
    flush.rect = xfer.rect;
    flush.resource_id = VIO_RESOURCE_ID;
    if (vio_submit(&flush, sizeof(flush), sizeof(struct vio_ctrl_hdr),
                   VIO_RESP_OK_NODATA) != 0) {
        return -1;
    }
    g_dirty = 0;
    return 0;
}

/* --- cap mapping / bind --- */

static int map_frame(unsigned long handle, unsigned long *va_out,
                     unsigned long *size_out) {
    long va = __syscall5(SYS_FRAME_MAP, (long)handle, 0, 0, 0);
    if (va == 0 || va == -1) {
        return -5;
    }
    *va_out = (unsigned long)va;
    if (size_out != NULL) {
        *size_out = 0;
    }
    return 0;
}

static int map_mmio(unsigned long handle, unsigned long *va_out) {
    long va = __syscall5(SYS_MMIO_MAP, (long)handle, 0, 0, 0);
    if (va == 0 || va == -1) {
        return -5;
    }
    *va_out = (unsigned long)va;
    return 0;
}

static int bind_ring_cap(const struct DriverCapDesc *desc) {
    if (g_ring_mapped && desc->handle == g_ring_handle) {
        return 0;
    }
    if (g_ring_mapped) {
        return -16; /* changed handle: fail closed, never double-map */
    }
    unsigned long va = 0;
    int rc = map_frame((unsigned long)desc->handle, &va, NULL);
    if (rc != 0) {
        return rc;
    }
    if (!drv_ring_valid((const struct drv_ring_header *)va,
                        CONSOLE_RING_ESZ)) {
        __syscall5(SYS_FRAME_UNMAP, (long)va, 0, 0, 0);
        return -5;
    }
    g_ring_va = va;
    g_ring_handle = (unsigned long)desc->handle;
    g_ring_pages = (unsigned long)(desc->size / CONSOLE_PAGE);
    g_ring_mapped = 1;
    return 0;
}

static int bind_status_cap(const struct DriverCapDesc *desc) {
    if (g_status_mapped && desc->handle == g_status_handle) {
        return 0;
    }
    if (g_status_mapped) {
        return -16;
    }
    unsigned long va = 0;
    int rc = map_frame((unsigned long)desc->handle, &va, NULL);
    if (rc != 0) {
        return rc;
    }
    unsigned long size = (unsigned long)desc->size;
    if (size == 0) {
        size = CONSOLE_PAGE;
    }
    memset((void *)va, 0, (size + CONSOLE_PAGE - 1) & ~(CONSOLE_PAGE - 1));
    g_status_va = va;
    g_status_handle = (unsigned long)desc->handle;
    g_status_pages = (size + CONSOLE_PAGE - 1) / CONSOLE_PAGE;
    g_status_mapped = 1;
    return 0;
}

static int bind_scanout_cap(const struct DriverCapDesc *desc) {
    for (unsigned i = 0; i < g_scan_count; ++i) {
        if (g_scan[i].handle == (unsigned long)desc->handle) {
            return 0; /* idempotent re-BIND */
        }
    }
    if (g_scan_count >= CONSOLE_MAX_SCANOUT_CHUNKS) {
        return -22;
    }
    unsigned long va = 0;
    int rc;
    if (desc->kind == DRV_CAP_KIND_MMIO) {
        rc = map_mmio((unsigned long)desc->handle, &va);
    } else if (desc->kind == DRV_CAP_KIND_FRAME) {
        rc = map_frame((unsigned long)desc->handle, &va, NULL);
    } else {
        return -22;
    }
    if (rc != 0) {
        return rc;
    }
    if (desc->size == 0) {
        __syscall5(desc->kind == DRV_CAP_KIND_MMIO ? SYS_MMIO_UNMAP
                                                   : SYS_FRAME_UNMAP,
                   (long)va, 0, 0, 0);
        return -22;
    }
    g_scan[g_scan_count].handle = (unsigned long)desc->handle;
    g_scan[g_scan_count].phys = (unsigned long)desc->phys;
    g_scan[g_scan_count].size = (unsigned long)desc->size;
    g_scan[g_scan_count].va = va;
    g_scan[g_scan_count].mapped = 1;
    ++g_scan_count;
    g_scan_total += (unsigned long)desc->size;
    return 0;
}

static int bind_transport_cap(const struct DriverCapDesc *desc) {
    switch (desc->tag) {
    case DRV_CAP_TAG_VIRTIO_MMIO: {
        if (g_virtio_mapped) {
            return desc->handle == g_virtio_handle ? 0 : -16;
        }
        if (desc->kind != DRV_CAP_KIND_MMIO || desc->phys == 0 ||
            desc->size == 0) {
            return -22;
        }
        unsigned long va = 0;
        int rc = map_mmio((unsigned long)desc->handle, &va);
        if (rc != 0) {
            return rc;
        }
        g_virtio_va = va + ((unsigned long)desc->phys & (CONSOLE_PAGE - 1));
        g_virtio_phys = (unsigned long)desc->phys;
        g_virtio_size = (unsigned long)desc->size;
        g_virtio_handle = (unsigned long)desc->handle;
        g_virtio_mapped = 1;
        return 0;
    }
    case DRV_CAP_TAG_VIRTIO_IRQ: {
        if (g_virtio_irq_armed) {
            return desc->handle == g_virtio_irq_handle ? 0 : -16;
        }
        if (nexios_cap_irq_register((nexios_cap_t)desc->handle,
                                    NEXIOS_IRQ_WAIT) != 0) {
            return -5;
        }
        g_virtio_irq_handle = (unsigned long)desc->handle;
        g_virtio_irq_armed = 1;
        return 0;
    }
    case DRV_CAP_TAG_FWCFG_MMIO: {
        if (g_fwcfg_mapped) {
            return desc->handle == g_fwcfg_handle ? 0 : -16;
        }
        if (desc->kind != DRV_CAP_KIND_MMIO || desc->phys == 0 ||
            desc->size == 0) {
            return -22;
        }
        unsigned long va = 0;
        int rc = map_mmio((unsigned long)desc->handle, &va);
        if (rc != 0) {
            return rc;
        }
        g_fwcfg_va = va + ((unsigned long)desc->phys & (CONSOLE_PAGE - 1));
        g_fwcfg_phys = (unsigned long)desc->phys;
        g_fwcfg_size = (unsigned long)desc->size;
        g_fwcfg_handle = (unsigned long)desc->handle;
        g_fwcfg_mapped = 1;
        return 0;
    }
    case DRV_CAP_TAG_DMA_REGION: {
        if (g_dma_mapped) {
            return desc->handle == g_dma_handle ? 0 : -16;
        }
        unsigned long va = 0;
        int rc = map_frame((unsigned long)desc->handle, &va, NULL);
        if (rc != 0) {
            return rc;
        }
        g_dma_va = va;
        g_dma_phys = (unsigned long)desc->phys;
        g_dma_size = (unsigned long)desc->size;
        g_dma_handle = (unsigned long)desc->handle;
        g_dma_mapped = 1;
        return 0;
    }
    default:
        return -38;
    }
}

static int bind_cap(const struct DriverCapDesc *desc) {
    switch (desc->tag) {
    case DRV_CAP_TAG_CONSOLE_RING:
        return bind_ring_cap(desc);
    case DRV_CAP_TAG_CONSOLE_STATUS:
        return bind_status_cap(desc);
    case DRV_CAP_TAG_SCANOUT:
        return bind_scanout_cap(desc);
    case DRV_CAP_TAG_VIRTIO_MMIO:
        return bind_transport_cap(desc);
    case DRV_CAP_TAG_VIRTIO_IRQ:
        return bind_transport_cap(desc);
    case DRV_CAP_TAG_FWCFG_MMIO:
        return bind_transport_cap(desc);
    case DRV_CAP_TAG_DMA_REGION:
        return bind_transport_cap(desc);
    default:
        return -38;
    }
}

static int console_mode(uint32_t pitch, uint32_t width, uint32_t height,
                        uint32_t bpp) {
    if (!g_device_ready) {
        if (g_virtio_mapped) {
            g_backend = CONSOLE_BACKEND_VIRTIO_GPU;
            if (virtio_gpu_setup() != 0) {
                return -5;
            }
        } else if (g_fwcfg_mapped) {
            g_backend = CONSOLE_BACKEND_RAMFB;
            uint32_t rw = width != 0 ? width : 1280U;
            uint32_t rh = height != 0 ? height : 800U;
            if (ramfb_setup(rw, rh) != 0) {
                return -5;
            }
        } else if (g_scan_count > 0) {
            g_backend = CONSOLE_BACKEND_LFB;
            if (width == 0 || height == 0 || pitch == 0 || bpp < 8) {
                return -22;
            }
            g_width = width;
            g_height = height;
            g_pitch = pitch;
            g_bpp = bpp;
        } else {
            return -19; /* no scanout cap: degraded bind refused */
        }
        if (g_cols == 0) {
            uint32_t cols = g_width / FONT_WIDTH;
            uint32_t full_rows = g_height / FONT_HEIGHT;
            uint32_t rows = full_rows > CONSOLE_STATUS_BAR_ROWS
                                ? full_rows - CONSOLE_STATUS_BAR_ROWS
                                : full_rows;
            if (cols > CONSOLE_MAX_COLS) {
                cols = CONSOLE_MAX_COLS;
            }
            if (rows > CONSOLE_MAX_ROWS) {
                rows = CONSOLE_MAX_ROWS;
            }
            if (cols == 0 || rows == 0) {
                return -22;
            }
            g_cols = cols;
            g_rows = rows;
        }
        g_cursor_x = 0;
        g_cursor_row = 0;
        g_top_row = 0;
        g_device_ready = 1;
        clear_text_area();
        publish_geometry();
        publish_map_state();
        g_dirty = 0;
    } else if (g_backend == CONSOLE_BACKEND_VIRTIO_GPU) {
        /* #774: snapshot_restore/handle-rebind may rewind host ring state
         * while QEMU keeps its queue; re-reset/reprogram before reuse. */
        if (virtio_gpu_setup() != 0) {
            return -5;
        }
    } else if (width != 0 && height != 0 && g_backend == CONSOLE_BACKEND_LFB) {
        /* idempotent re-bind truth check */
        if (pitch != g_pitch || width != g_width || height != g_height ||
            bpp != g_bpp) {
            return -22;
        }
    }
    publish_map_state();
    return 0;
}

int main(void) {
    drv_assert_shape();
    g_my_id = (uint64_t)getpid();
    ipc_send(1, MSG_DAEMON_READY, NULL, 0, 0);

    static unsigned char rbuf[64];
    for (;;) {
        /* #750: clear console ring wake latch before draining. */
        if (g_ring_mapped && g_ring_va != 0) {
            drv_ring_wake_clear(
                (struct drv_ring_header *)g_ring_va);
        }
        console_drain();
        if (g_backend == CONSOLE_BACKEND_VIRTIO_GPU) {
            (void)virtio_gpu_present();
        }
        if (g_virtio_irq_armed && g_virtio_irq_seen) {
            (void)nexios_cap_irq_wait_timeout(
                (nexios_cap_t)g_virtio_irq_handle, DRV_IRQ_POLL_TICKS);
            g_virtio_irq_seen = 0;
        }
        int rc = drv_recv(rbuf, sizeof(rbuf),
                          (g_ring_mapped || g_virtio_irq_armed)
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
            int brc = bind_cap(&desc);
            if (brc != 0) {
                rep.status = (uint16_t)(int16_t)brc;
                break;
            }
            publish_map_state();
            rep.arg0 = 1;
            break;
        }
        case DRV_OP_CONSOLE_MODE: {
            int mrc = console_mode((uint32_t)req.arg0, (uint32_t)req.arg1,
                                   (uint32_t)req.arg2, (uint32_t)req.flags);
            if (mrc != 0) {
                rep.status = (uint16_t)(int16_t)mrc;
                break;
            }
            rep.arg0 = 1;
            break;
        }
        case DRV_OP_PRESENT:
            console_drain();
            if (g_backend == CONSOLE_BACKEND_VIRTIO_GPU &&
                virtio_gpu_present() != 0) {
                rep.status = (uint16_t)(uint16_t)-5;
                break;
            }
            rep.arg0 = 1;
            break;
        case DRV_OP_FLUSH:
            console_drain();
            if (g_backend == CONSOLE_BACKEND_VIRTIO_GPU &&
                virtio_gpu_present() != 0) {
                rep.status = (uint16_t)(uint16_t)-5;
                break;
            }
            rep.arg0 = 1;
            break;
        case DRV_OP_BIND:
            rep.arg0 = 1; /* legacy compatibility ack */
            break;
        default:
            rep.status = (uint16_t)(uint16_t)-38;
            break;
        }
        ipc_send(dest, MSG_TYPE_REPLY, &rep, sizeof(rep), 0);
    }
    return 0;
}
