# Console PD — emulation policy (issue #51 items 2/4)

`userspace/console.c` (+ `font8x16.h`, `driver_pd.h` console section; the
legacy `userspace/fb-pd.c` is retired and pending S5 deletion) is
the framebuffer **emulation** PD: #48 owns the device cap, #51 owns
what the pixels mean. Zero IRQ on all arches (bounded 99-tick recv wait +
ring wake; polled virtio-gpu transport; #750 clear wake_flag before
console_drain) ring is mapped, block-forever before MAP).

## Wire (`DriverRpc`, same 48 B budget as the serial PD)

| Op | Payload | Effect |
|---|---|---|
| `BIND` (0) | arg0 = scanout MmioCap handle, arg1 = phys, arg2 = bytes, flags = chunk index | `SYS_MMIO_MAP` once per chunk (idempotent re-BIND, changed handle fails closed) |
| `BIND_FRAME` (9) | same shape, frame handle | `SYS_FRAME_MAP` once per chunk (RAM-backed scanouts) |
| `CONSOLE_MODE` (8) | arg0 = pitch, arg1 = width, arg2 = height, flags = bpp | geometry + clamped text grid + clear; re-publishes on MAP_STATUS too (bind order is a non-contract) |
| `MAP_SHM` (6) | arg0 = ring FrameCap handle, arg1 = pages, arg2 = 8 (element size) | `SYS_FRAME_MAP` + v2 header validation (magic/version/pow2/esz), idempotent re-MAP |
| `MAP_STATUS` (7) | arg0 = status FrameCap handle, arg1 = pages | `SYS_FRAME_MAP`, zeroed (no stale counters), then geometry + map flags published |
| `PRESENT` (5) | — | bounded ack (host flush stays kernel-side) |

Replies mirror the serial PD (`op`/`epoch`/`owner` echoed, `arg0 = 1`
on success, typed `-E*` status on failure, sent to `req.owner_id`).

## Render loop

`console_drain` runs before every recv: pop while `cells <
CONSOLE_CELLS_PER_PASS` (320), `put_char` per byte (`\n`/`\r`/`\b`
handled, circular text grid — scroll repaints only the recycled
band, never a full-screen copy), then publish `rendered_cells` /
`pass_max_cells` / `passes` / cursor. The bound is enforced by
**peeking**: `ring_peek_len` reads the pending length without
consuming; an element that would cross the budget stays queued for
the next pass (pop-first would silently drop the element tail —
convicted by `fb_bounded_render` at 896/900 before the fix). Quiesce
(`drain_hold` nonzero) skips the drain entirely so producer drop
accounting stays exact.

Chunk math: `off / CONSOLE_MMIO_CHUNK` (== `CONSOLE_FRAME_CHUNK` ==
2 MiB; both mirror their kernel window constants with static_asserts
in `boot_sdf.hpp`) selects the chunk, `off % CHUNK` the intra-chunk
offset — per-byte resolution, so no pixel ever straddles a boundary
wrong. Out-of-range bytes are dropped (fail-closed render).

## Status page (`struct console_status`, 15 × `u64`)

`rendered_cells`, `pass_max_cells`, `passes`, `rejected`,
`dropped_full`, `mode_w/h`, `pitch`, `bpp`, `cols`, `rows`,
`cursor_row`, `scanout_mapped`, `status_mapped`, `ring_mapped`.
Header-free (zeroed at MAP); the kernel reads it through the HHDM
alias with acquire loads. `pass_max_cells` is the exact
bounded-operation evidence (`fb_bounded_render` asserts it never
exceeds `CONSOLE_CELLS_PER_PASS`).

## Non-ownership

FRAME pins (`FrameCap::create_pinned`) wrap boot-lifetime backing:
dispose revokes the dead PD's mappings but never frees the frames
(the device stays programmed to them; the next epoch re-wraps). The
mint fails closed on any non-user page in the span — wrapping kernel
RAM would hand the PD supervisor memory.

## #476 S0 console closure contract (planned; no default change)

Approved `audits/plan-476.md` (r8): `userspace/console.c` becomes the single
console/terminal/framebuffer PD on `PdRole::FB`, parsing tagged caps
(`TAG_CONSOLE_RING`, `TAG_CONSOLE_STATUS`, `TAG_SCANOUT`, and per-arch transport:
x86 scanout MMIO only; aarch64/riscv virtio-gpu `TAG_VIRTIO_MMIO`/`TAG_VIRTIO_IRQ`/
`TAG_DMA_REGION`, or ramfb `TAG_FWCFG_MMIO` at 0x09020000/0x10100000 + DMA region;
no fw_cfg I/O-port caps, x86 has no fw_cfg/ramfb). Kernel only discovers topology (retained read-only discovery home
`arch/boot_discovery.cpp`: virtio transport metadata + fw_cfg signature/
`etc/ramfb` directory probe; no fw_cfg DMA/device programming in the kernel)
and mints PMM FRAME scanout caps; console PD owns all device programming/render/text/status
and a capture seam for UI tests. `CONFIG_DRIVER_PD_MAX_CAPS` rises 8→16 in S2 with
`test_sdf_bounds` migration; no-SMMU aarch64/riscv degrade to serial-only console
text. `CONFIG_DRIVER_PD_FB` stays 0 in S0; legacy fb-pd/term-srv/parity artifacts are
retired after console gates (S2/S5).

## #476 S2 landed — console PD contract

Owner is `userspace/console.c` on `PdRole::FB` (`bin/console.c.elf`).
FB SDF row tagged caps: `CONSOLE_RING`, `CONSOLE_STATUS`, `SCANOUT`
chunks 1..4 (slots 2..5). x86_64: scanout LFB MMIO only. aarch64/riscv64:
virtio-gpu `VIRTIO_MMIO` (0x200 region, page-mapped with intra-page
offset applied by the PD) + `DMA_REGION` (2 pages), or ramfb `FWCFG_MMIO`
(0x09020000 aarch64 / 0x10100000 riscv64, 4 KiB) + `DMA_REGION`; no
`VIRTIO_IRQ` cap off-x86 (polled transport; keeps off-x86 IRQ-delivery
baseline empty), no fw_cfg I/O-port caps, no x86 fw_cfg/ramfb.  The FB row
is discovery-gated off-x86 (#774 owner-approved policy delta: no-SMMU
display device DMA accepted; MMIO cap is page-granular covering
co-located virtio-mmio slots; #168/#577 tracked). SDF mint allocates
contiguous PMM scanout backing; kernel `console_client` provides ring
text/control (`len==0`, byte1 command, bytes2..7 payload),
geometry/status and test capture seam. Undiscovered backends degrade to
serial-only console text. Legacy `Framebuffer`/`Terminal` path stays only
when `CONFIG_DRIVER_PD_FB=0`; `CONFIG_DRIVER_PD_FB=1` default since #750.

## #476 S5-A console closure (landed; defaults OFF)

`userspace/console.c` (PdRole::FB) is the single console/terminal/
framebuffer PD when `CONFIG_DRIVER_PD_FB=1`.  The kernel-side Terminal/
Framebuffer/urc engine is deleted; `log/console_tx.cpp` always compiles the
kernel capture buffer, async URC queue, SHM TX ring and raw emergency/debug
paths, reporting `display_available=false`/backend `none` in OFF builds.
S5-A keeps `CONFIG_DRIVER_PD_FB=0` default; ON-override runs the console PD
path.  Console capture/status and `s5a_console_async_queue` provide the
replacement evidence.
