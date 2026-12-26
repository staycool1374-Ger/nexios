# Driver PDs — Static SDF + Supervision Contract (issue #48)

Strangler step a (flipped ON in #750 S5-C): userspace driver PDs behind
per-role `CONFIG_DRIVER_PD_*` (default 1; `KBD` x86_64-only). Kernel keeps
routing slots only.

## Roles and caps (SDF rows in `task/boot_sdf.cpp`)

| Role | PD ELF | Caps (exact) | Notes |
|---|---|---|---|
| cap-broker | cap-broker.c.elf | (none — policy-only, empty SDF row by structural rule) | delegation/authorize policy store (#515); kernel enforces a cached word; reply echoes target_id/target_gen, status is 16-bit two's-complement (sign-extended); INV-MK-2 sums unchanged; an unreachable broker denies, never allows (#656) |
| serial | serial-pd.c.elf | Mmio COM1 (io_port) | TX+RX owned (#51 step-c); kernel keeps panic raw_write fallback only |
| kbd | kbd-pd.c.elf | IRQ 33 + IOPORT 0x60–0x64 (x86) | arch stub off-x86 (decoder stays UART) |
| rtc | rtc-pd.c.elf | CMOS ports / PL031 / Goldfish (per arch) | no IRQ; feeds timer-srv (#241) |
| fb | console.c.elf | tagged SHM text ring + status page + 1..4 scanout chunks (sole console PD; § #476 S2) | zero IRQ all arches; off-x86 discovery-gated virtio-gpu VIRTIO_MMIO (0x200) + DMA_REGION or ramfb FWCFG_MMIO + DMA_REGION (polled, #774); emulation = #51/#476 |
| block | block-pd.c.elf (retired) | — (sole owner: `block-srv.c.elf` on `PdRole::BLOCK_SRV`) | `CONFIG_DRIVER_PD_BLOCK`/`drv-block` retired (#476 S3); legacy files pending S5 deletion |
| net | net-pd.c.elf | tagged `NET_MMIO` + `NET_IRQ` + `NET_DMA` + `NET_RX_RING` + `NET_TX_RING` + `NET_SHARED_WINDOW` (#476 S3) | real virtio-net PD on x86_64; zero caps explicit degraded/no-device row; off-x86 no caps until SMMU #168 / IOMMU #577 |

Rules: no ambient authority (fail-closed at claim/arm/map); one owner per
device (compile-time gate); restart re-derives via `sdf_rebind` (never
inherits domain/vector/mapping); in-flight I/O error-replies (never hangs);
kill/restart ×3 keeps ResourceTracker delta-0; serial-log fault artifacts.

## Serial TX flip (issue #51 step-c)

Kernel→PD BIND conveys the PD's composed cap handles (arg0 = encoded
MmioCap handle, arg1 = phys base, arg2 = size, flags = cap count;
single-cap roles only — multi-cap BIND is a second-round follow-up).
serial-pd maps once at BIND (x86 `SYS_IOPORT_GRANT`, aa64/rv64
`SYS_MMIO_MAP`) and serves polled `DRV_OP_WRITE` (arg0 = byte, bounded
LSR poll, fail-closed `-EAGAIN` on stall), replying to `req.owner_id`
(the send_sync requester queue; reply-to-1 is a dead letter, #441).
Kernel TX attempts the RPC only when safe to block (task context,
ISR-nesting 0, PD alive); every other context — and any RPC failure —
takes the raw path. `Logger::raw_write` bypasses Terminal entirely, so
panic never reaches the PD. IRQ4 stays kernel-side until the step-d
input flip (no dead caps in step-c).

## Wire

48 B `DriverRpc` (`userspace/driver_pd.h`, mirrors `TimerRpc`): op/flags/
epoch/owner id+gen/args/status. Control via `send_sync` (+FAST ≤48B);
bulk via SPSC SHM. Bounded wait (`send_sync_bounded`, `kRpcGuardTicks`);
epoch+gen-validated replies; tombstone drain for dead owners.

### Serial TX ring (issue #51 step-c-prime, option A)

Sync per-char `DRV_OP_WRITE` does not survive boot flood (1 IPC/char at
SS(1,10) PD budget + unmutexed PD/raw UART sharing garbles; convicted
live, 51c HELD UNMERGED). The TX path is a kernel SPSC ring drained by
the PD instead:

- SDF row: SERIAL carries the UART cap (index 0) + one SHM CapSpec
  (index 1, `kSerialTxRingPages` pages, `CONFIG_SERIAL_TX_SHM`-gated).
  `mint_one` allocates fresh user frames per compose/rebind (never
  inherited), pins them in a `FrameCap`, installs it in the PD CSpace,
  initialises the header via the HHDM alias, and records (phys, pages)
  for the producer. Rollback/compose-failure clears the record —
  fail-closed to the raw path.
- Conveyance: BIND (index 0, UART) then MAP_SHM (index 1: arg0 =
  encoded FrameCap handle, arg1 = pages, arg2 = 8 B elements). The PD
  `SYS_FRAME_MAP`s once, validates the header (magic/version/pow2
  capacity/element size — torn/hostile headers unmap + refuse), and
  re-maps on a changed handle (unmap-then-map, never double-map).
- Producer (kernel `serial_tx_write`): packs 7 bytes per 8 B element,
  drops + counts past a full ring (the print path never blocks),
  NOTIFYs the PD on empty→nonempty. Returns live-channel-true even on
  drops: counted loss is the documented backpressure, a raw-path
  fallback would duplicate bytes (the 51c garble).
- Consumer (serial-pd drain loop): pops all → `uart_putc` per byte
  (reused bounded poll; stops fail-closed on stall, remainder next
  round — no duplication, order preserved). #750: clears the ring
  `wake_flag` at loop head, drains, then waits bounded
  `DRV_RECV_IDLE_WAIT_TICKS=99` once mapped (block-forever before MAP);
  kernel task-context `MSG_TYPE_PD_WAKE` (0x40000010) posted on
  wake_flag 0→1, with the bounded wait as liveness backstop. The drain loop
  skips entirely while the header `drain_hold` word is nonzero
  (kernel test quiesce hook — see below).
- Quiesce hook (QE finding #51, exact producer tests): `SharedRingHeader`
  carries a third cache line `drain_hold` (v2 wire, zero = drain).
  `serial_tx_test_hold(bool)` sets/clears it on the producer-resolved
  live ring; `serial_tx_test_phys()` exposes the producer's phys so
  tests address the same ring the producer writes (the SDF record may
  move under an in-test fixture compose). The PD honors the hold in
  its drain loop; `shm_ring_push/pop` primitives are hold-agnostic.
  Test discipline: hold → measure → pop-all discard (no console
  garbage) → release BEFORE asserting (a held drain across a failure
  wedges the console for every later test).
- Refcount discipline (QE finding #51, `mint_one` leak): `CNode::install`
  takes the slot's own reference — every call site must drop the
  creator ref after a successful install (and on every failure leg),
  or the cap survives its task and pins user frames past teardown
  (+Cap/+MemPool/+PMM leak, convicted by `serial_tx_sdf_compose_shm`
  ON: +4 PMM/+2 Cap/+2 MemPool).
- Epochs: PD restart bumps `pd_epoch`; the producer re-resolves phys
  per epoch, BIND+MAP re-run once per epoch. Panic/ISR keep the raw
  path (`Logger::raw_write` bypasses Terminal entirely).
- Reversibility: `CONFIG_SERIAL_TX_SHM` (default 1, #750 S5-C). OFF =
  51c behavior (per-char WRITE RPC when `CONFIG_DRIVER_PD_SERIAL`, else
  raw). Zero new syscalls (NOTIFY + `SYS_FRAME_MAP` exist).

## Console PD flip (issue #51 items 2/4)

Kernel→console-PD BIND conveys the scanout in slot-sized chunks (one
user mapping slot holds 2 MiB; a 1024x768x32 scanout is 3 MiB): row
index 0 = SHM text ring (`kConsoleRingPages` pages, same v2
`{len, char[7]}` element wire as the serial TX ring), index 1 =
DMA_REGION status page (`kConsoleStatusPages` pages, raw counters, no
ring header), indices 2..N = scanout. Chunk kind follows the backing:
MMIO chunks (`DRV_OP_BIND`) for true device memory (x86 VGA VRAM),
FRAME pins (`DRV_OP_BIND_FRAME`) for RAM-backed scanouts
(virtio-gpu/ramfb — `SYS_MMIO_MAP` refuses RAM, `SYS_FRAME_MAP`
refuses kernel pages, so the kernel backing is allocated user-owned
under the knob and the mint fails closed unless the whole span is
user pages). `Framebuffer::init` always probes (geometry + scanout
phys feed the row) but every render path is a no-op under
`device_owned()` — the kernel keeps the probe + a read-only pixel
oracle, never writes. Bind order BIND→CONSOLE_MODE→MAP_SHM→MAP_STATUS
is a non-contract (MODE and STATUS each re-publish geometry).
Fail-closed: no scanout cap (degraded compose) or a truncated row (>
`kConsoleMaxScanoutChunks`) never binds — a blind console sink is
refused, the kernel keeps its own path.

Kernel client (`driver_pds`, `CONFIG_DRIVER_PD_FB`): `pd_bind_console`
(all RPCs idempotent per epoch, changed handle fails closed),
`console_write` (7 B/element packs, drop-counted backpressure, never
blocks), `console_status` (HHDM read of the PD-published counters),
`console_test_hold`/`console_test_ring_phys`/`console_test_pump`
(test-only: quiesce, producer-resolved phys, one forced bounded pass).
The channel is warm-bound before the test suite so the one-time
MMIO/frame page-table pages never land inside a test snapshot.

Proof (`fb_bounded_render`, ON only): 900 bytes render exactly
(`rendered_cells` == pushed), no pass exceeds `CONSOLE_CELLS_PER_PASS`
(the PD peeks the element length and leaves over-budget elements
queued — popping first would drop the element tail), the glyph is
pixel-visible through the kernel mapping (device-cap proof, not a
kernel shortcut), and a held drain renders nothing. Degraded builds
(no backend) assert the bind fails closed. Green x86_64 (MMIO) +
aarch64 (FRAME); riscv64 blocked by a platform scheduler/timer issue
(see #51 notes), tracked separately — link-green on all three.

## Boundaries (no double ownership)

- #48 owns device caps + PD isolation; #51 owns emulation policy.
- #192 owns irq-mux policy; this lane uses route-only delivery.
- #241/#194 timer-srv consumes RTC reads; #193 supervises restarts.
- #168 SMMU keeps ARM DMA honest; legacy ATA PIO stays non-DMA.

## VFS/block rows (#47, issue #47 PDs share this SDF)

- `VFS_SRV` (vfs-srv PD, issue #47 b3 + #517 Option C): one 4-page
  staging window (`CapKind::DMA_REGION`, claim-serialized control-plane
  bytes, kernel HHDM alias) + dynamic per-open REMOTE channels: up to 4
  slots (`kVfsMaxChannels=4` / `VFS_MAX_CHANNELS=4`), each a 4-page
  user-contiguous frame wrapped in a `FrameCap` and installed into the
  PD CSpace on `CHANNEL_BIND` (FrameUserMap slot; released on close/
  revoke/task death; TMPFS only; LOCAL backends use a kernel-private
  4 KiB stage with no cap). No MMIO/IRQ/DMA-device caps:
  `sdf_policy_only` still holds; device kinds are rejected for policy
  roles. `CONFIG_VFS_SRV=1` requires `13 <= CONFIG_CAP_MAX_FRAME_MAPS
  <= 16` (4 channels + 1 staging + 8 ramdiskd reserve) and the SHM VA
  window end `CONFIG_USER_SHM_VA_BASE + CONFIG_CAP_MAX_FRAME_MAPS *
  CONFIG_USER_SHM_REGION_SIZE <= CONFIG_USER_THREAD_STACK_BASE`; the ON
  gate recipe uses `-DCONFIG_CAP_MAX_FRAME_MAPS=16` (32 MiB, ends at
  `0x64000000 == CONFIG_USER_THREAD_STACK_BASE <= mem::STACK_VADDR
  0x70000000`, 3 spares). `task.cpp` pins the derived disjointness
  bounds (no hardcoded `0x63000000`).
  Details in `vfs-srv.md` §#517 Option C.
- `BLOCK_SRV` (block-srv PD, issue #47 step-b1/b2): static
  arch-switched row + one 4-page shared window (`CapKind::DMA_REGION`,
  raw sector/queue area, kernel HHDM alias) + IRQ caps (step-b2:
  WAIT_ACK delivery, mask-on-delivery, bounded wait + poll fallback;
  stats window at offset 0x1400). x86_64: two IO-port caps
  (0x1F0/0x170 × 8 ports, exact ranges — never page-widened, the
  grant ledger stays least-privilege) + control blocks (0x3F6/0x376,
  nIEN writes: masked during probe, enabled after arming) + IRQ caps
  (IRQ14→46, IRQ15→47, phys names the channel). aarch64/riscv64:
  first captured virtio transport window + IRQ cap (transport phys,
  captured INTID/source) + 4-page window. Window phys is conveyed
  EXACT (virtio slots stride 0x200 inside a page): the cap covers
  whole pages from the aligned base and the PD applies the
  intra-page offset itself (mapping an aligned truncation made the
  PD probe the wrong slot — device 0 instead of blk). AHCI MSI is
  conveyance-only (`CONFIG_BLOCK_SRV_AHCI_MSI`, default 0).
  Degraded off-x86 (transport window without a frame is never
  composed) starts capless with a logged warning — allowed, never
  silent. Slot/frame persistence covers all roles (`kPdRoleCount`).
  See `docs/specs/block-srv.md`.
- Single device owner: `CONFIG_DRIVER_PD_BLOCK` is retired (#476 S3;
  enabling it hard-errors directing to `CONFIG_BLOCK_SRV`); `block-srv.c`
  is the sole block owner and the legacy `drv-block` TaskDef is not
  registered/spawned (files pending S5 deletion).

## Term/log PDs (issue #51, share this table)

TERM_SRV (term-srv.c.elf) + LOG_SRV (log-srv.c.elf) are policy-only
rows: `sdf_policy_only()` is true, `sdf_compose` rejects any non-empty
variant, and `pd_owns_device` is unconditionally false for both. The
#48 SDF boundary test asserts this: no device cap may name a term/log
role. See `docs/specs/term-srv.md` for the wire/lifecycle contract.

#476 S2: the FB row is owned by `userspace/console.c` (`console.c.elf`);
`TERM_SRV` TaskDef/hooks are retired; shell `termprobe`/`termfault` are
console diagnostics (`CONFIG_DRIVER_PD_FB`); `fb-pd.c`/`term-srv.c` legacy
artifacts are retired and pending S5 deletion. `CONFIG_DRIVER_PD_MAX_CAPS`
remains 8 pending the `test_sdf_bounds` 8→16 migration; `CONFIG_DRIVER_PD_FB`
is 1 by default since #750 S5-C (explicit 0 override retained).

## #476 S3 NET PD row/caps and net_client (#476 S3, default 1 since #750 S5-C)

`PdRole::NET` (role 5) row order/tags: `NET_MMIO`, `NET_IRQ`, `NET_DMA`,
`NET_RX_RING`, `NET_TX_RING`, `NET_SHARED_WINDOW` (maximum 6 caps; parsed by
tag, never fixed index). `capture_net_topology()` in `task/boot_sdf.cpp` is
HAL-only discovery (`arch::virtio_find_device_topology`, PCI/DTB/MMIO
metadata only — no device reset, feature negotiation or queue programming).
`arch/pci.{hpp,cpp}` adds a read-only vendor/device scan-cache query;
`arch/virtio.hpp` publishes `VirtioTopology`/`virtio_find_device_topology`.
Legacy `driver/virtio_pci.cpp`/`virtio_mmio.cpp` programming helpers remain
for non-net consumers until S5; `driver/virtio_net.cpp` compiles to
fail-closed stubs under `CONFIG_DRIVER_PD_NET=1` (no kernel probe/queue under
the flip; old files pending S5 deletion). `taskdefs.cpp` keeps `drv-net`
under `CONFIG_DRIVER_PD_NET` (role 5, restart hooks via `pd_registry`) and
retires `drv-block` registration/spawn.

`userspace/driver_lib.h` provides static-inline bounded mapping/IRQ/MMIO
helpers and the net packet-window wire mirror (`kernel/ipc/net_client.hpp`).
`userspace/net-pd.c` maps the tagged caps, programs virtio queues (RX/TX
size 8), exchanges packet descriptors through the two 2-page SHM rings, and
publishes the MAC/status header in the 27-page shared window; missing/wrong
caps or failed init/feature handshake fail the bind closed. The kernel
temporary consumer (`kernel/ipc/ipc.cpp` `net_client` + `net/net.cpp`
`net_client_attach`) binds in task context, validates epochs/headers, bounds
in-flight frames to 8 and never touches registers; `kernel.cpp` calls
`driver_client::boot_probe_virtio_net()` (legacy probe retained in
`driver/virtio_net.cpp` and gated OFF under `CONFIG_DRIVER_PD_NET=1`).

Zero caps is the explicit degraded row (no NIC discovered or no DMA gate;
`sdf_zero_caps_allowed(NET)`). The x86_64 VT-d gate (and pending aarch64
SMMU #168 / riscv64 IOMMU #577 gates) is checked in `sdf_row(NET)`: when the
gate is absent the row returns zero caps so the PD runs degraded with no
device; when it is present the x86_64 row carries `NET_DMA` (IOMMU DMA cap)
and no DMA/IRQ/MMIO device caps are emitted off-x86.

## #476 S0 per-role closure contract (planned; no default change)

The approved `#476` plan (`audits/plan-476.md` r8) keeps the per-role PD family
(no consolidated driver-pd binary), with `CONFIG_DRIVER_PD_KBD` compile-guarded
x86_64-only and all-arch serial RX/input as the arch-equivalent off-x86 path
(historical parity reference #355). Per-cap semantic tags are published in
`src/kernel/task/boot_sdf.hpp` (`CapTag`) and mirrored in `userspace/driver_pd.h`
(`DRV_CAP_TAG_*`); BIND_CAP descriptors carry tags in S1-S4. `userspace/iocd.c`
keeps policy/registration plus synthetic compatibility; kernel iocd protocol/PID
moves to `ipc/iocd_client.hpp` + `pd_registry`; `DriverRegistry` is
accessed via `ipc/driver_client.hpp` facade and retires in S5.
DMA-owning PDs on aarch64/riscv stay fail-closed/degraded until SMMU (#168) /
RISC-V IOMMU (#577), except block-srv which emits its captured virtio-blk
MMIO+IRQ pair under the documented BLOCK_SRV-only trusted-QEMU exception
(#773), and the discovery-gated FB display row (#774 owner-approved
display-DMA exception; page-granular MMIO). S0 changes no runtime knob/default.
Per-role cap order/tag contract is in `src/kernel/task/boot_sdf.hpp`;
mirrored tags (`DRV_CAP_TAG_*`, values 0..26): NONE, SERIAL_UART/SERIAL_TX/
SERIAL_RX, KBD_IRQ/KBD_MMIO/KBD_INPUT, RTC_MMIO/RTC_IRQ, CONSOLE_RING/
CONSOLE_STATUS/SCANOUT, VIRTIO_MMIO/VIRTIO_IRQ/FWCFG_MMIO, DMA_REGION,
VFS_CONTROL/VFS_INITRD_CHUNK, BLOCK_SHARED/BLOCK_MMIO/BLOCK_IRQ, NET_MMIO/
NET_IRQ/NET_DMA/NET_RX_RING/NET_TX_RING/NET_SHARED_WINDOW.
`CONFIG_DRIVER_PD_MAX_CAPS=8` in S0 (S2 raises to 16 with `test_sdf_bounds`
migration) bounds `kMaxCapsPerRole`/`RowBounds`; S0 publishes no runtime flip.

## #476 S5-A driver/terminal closure (landed; defaults OFF)

Legacy `src/kernel/driver`, `src/kernel/term`, `src/kernel/console`,
`src/services/terminal` and retired `fb-pd`/`block-pd`/`term-srv` userspace/
parity artifacts are deleted.  Retained driver PDs are `serial-pd.c`,
`kbd-pd.c`, `rtc-pd.c`, `console.c`, `net-pd.c`, `block-srv.c`; the kernel
keeps only the SDF role registry/client wrappers in `ipc/pd_registry.cpp`,
`ipc/driver_client.hpp`, `serial_client` and `console_client` raw/emergency
paths.  S5-A kept driver-PD knobs OFF by default; #750 S5-B/C implements
bounded idle backoff (recv wait 99 ticks; two-wait console/kbd loops 1-tick
IRQ wait + 99-tick recv wait = <=100 ticks total) plus task-context ring wake
messages (console TX, serial TX/RX demand, net TX), and S5-C flips the final
driver-PD defaults ON (`SERIAL/RTC/FB/NET=1`, `KBD=1` x86_64, `SERIAL_TX_SHM=1`).
The post-flip 2x3 matrix is the QE gate.
