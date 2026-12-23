# PLAN: #476 S5-A — real legacy directory closure (vfs/driver/term/console/services-terminal)

> Slice S5-A (first slow slice of the #476 S5 rework). Parent contract:
> `audits/plan-476.md` r8 (S5), correction requirements in
> `audits/report-20261222T230359Z-476-S5-code.md` (rejected old S5), and
> `audits/report-20261222T230359Z-plan-pd-idle-block.md`. S5-A excludes driver-PD
> idle-wake changes, config default flips (driver PDs/VFS_SRV/BLOCK_SRV/budget),
> snapshot_reset policy changes and any new wake ABI (those are S5-B/S5-C).
>
> **OWNER DECISIONS (recorded; no blocker alternatives remain):**
> B1 = APPROVE option (a): extend S5-A so VFSD owns LOCAL backends (INITRD cpio
> parser over mapped TAG_VFS_INITRD_CHUNK chunks, FAT32/RAMDISK via approved
> block-srv/ramdiskd wiring, kernel-side Vnode-free procfs renderer), then delete
> `src/kernel/vfs/**`. B2 = keep config defaults OFF in S5-A (default-OFF
> compile/link all arches + ON-override runtime). B3 = APPROVE relocating only
> S4-named client/protocol functions into existing `ipc/ipc.cpp` and
> `ipc/pd_registry.cpp` (no new production `.cpp`, no legacy engine).

## RETRIEVAL ARTIFACTS (audit check 7)

- `graphify query_graph("legacy kernel vfs driver terminal directories deletion #476 S5 closure callers of kernel::vfs", bfs, depth=3)` (project `/Users/arnold/jarvis-s5-rework`) — 668 nodes; USED: confirmed legacy symbols/consumers (`Terminal`/`write`/`putchar` in `src/services/terminal/terminal.hpp`, `vfsd.c`, `kernel.cpp`, `iocd.c`, HAL headers); no hidden production include beyond the measured 62-test/legacy-retained set.
- `graphify query_graph("vfsd_live block_srv_live servers_vfsd_auth test migration legacy vfs headers", bfs, depth=2)` — 20 nodes; USED: `run_block_srv_live_group`, `run_servers_vfsd_auth_group`, `docs/specs/vfs.md`; confirms `vfsd_live` is **not** yet a registered class and `vfs_srv_live` still is (S4 did not land the replacement).
- `graphify query_graph("DriverRegistry iocd cpp keyboard.cpp serial_input.cpp boot_sdf.cpp console_tx.cpp", bfs, depth=2)` — 655 nodes; USED: relocation boundaries for `DriverRegistry` (`driver.hpp`), `console_tx.cpp`/`serial_input.cpp`/`boot_sdf.cpp`; confirms driver registry + iocd are the only non-test driver consumers outside the deleted dirs.
- `graphify shortest_path("vfs_client", "vfs_srv")` — no node match (labels are not graph node names); NEGATIVE disposition: client/route implementation adjacency was read from files directly.
- Vault `jarvis`, `obsidian_search_vault("vfs-srv")` — 10 matches incl. `audits/plan-476.md`, `specs/microkernel-transition-udpate.md`, prior design reviews; USED: r8 S5 deletion/footprint contract and vfs-srv spec; no newer S5-A precedent.
- Vault `jarvis`, `obsidian_search_vault("microkernel transition")` — matches in plan-194/554/561/564 etc.; USED: retrieval-record format/precedent and spec pointers; no extra S5-A constraints.
- Vault `jarvis`, `obsidian_search_vault("476")` — matches `audits/plan-476.md`, `audits/plan-476-pd-idle-block.md`; USED: keeps S5-B/C idle wake/default-flip scope out of S5-A.
- Tree reads (all in worktree HEAD `c461e514f`): `src/kernel/nexios_config.h` (defaults all 0: VFS_SRV/BLOCK_SRV/driver PDs/TERM_SRV; frame maps 8; thread base 0x64000000), `src/kernel/vfs/vfs.cpp:720-1665` (S4 wrappers + local_* facade implemented over legacy engine), `src/kernel/vfs/vfs_route.cpp:417-589,720-869` and `vfs_backend_io.cpp:147-404` (LOCAL backend staging still kernel-side), `userspace/vfsd.c:31-68,311-355,1889-1974,2132` (VFSD parses kernel-staged backends; VFS_OP_READ for INITRD/FAT32/RAMDISK only length-acks), `userspace/block-srv.c:29-116,332-435,1144-1239` and `userspace/ramdiskd.c:10-183` (peer wire/mapping/window contracts), `src/kernel/task/boot_sdf.hpp:44-127` and `boot_sdf.cpp:260-486,591-875,1053-1229` (CapKind/CapTag/mint_one FRAME pinned pin + DMA_REGION fresh frames + VFSD row compose), `src/kernel/ipc/block_client.hpp` and moved `driver/block_srv.cpp:263-512` (CAP_GET/BIND/shared window), `src/kernel/ipc/vfs_types.hpp` (kVfsHdrOffset 0x3080 reserved 64 B before stats), `src/kernel/cap/{fd_table.hpp,cap.cpp,cwd.hpp}`, `src/kernel/log/console_tx.cpp:45-47,1000-1769`, `src/kernel/syscall/syscall_handlers_fs.cpp:66-960`, `src/kernel/elf/{elf.cpp,elf_loader.cpp,elf_shared.cpp}`, `src/kernel/proc/proc_svc.cpp:510-594`, `src/kernel/input/serial_input.cpp:358-380`, `src/kernel/arch/x86_64/keyboard.cpp:133-190`, `src/services/shell.cpp:541-550,2588-2617,3050-3055`, `src/initrd/initrd.cpp` (retained cpio parser outside vfs), `src/libc/ipc.c/ipc.h` + `src/kernel/syscall/syscall_handlers_ipc.cpp` (send_sync reply contract), `src/meson.build`, `tools/meson/build.sh`, `tools/validate_style.py`, `tools/sched_lock_scan.py`.

## AFFECTED FILES

### DELETE — production legacy trees + stale legacy tooling (genuine removal; no .inl/.inc, no re-home)
- `src/kernel/vfs/**` (all 31 files): `vfs.cpp/.hpp`, `vfs_route.cpp/.hpp`, `vfs_chan.cpp/.hpp`, `vfs_srv.cpp/.hpp`, `vfs_backend_io.cpp/.hpp`, `vfsd.cpp/.hpp`, `vfs_errors.hpp`, `fat32.cpp/.hpp`, `fat32_fs.cpp/.hpp`, `initrd_fs.cpp/.hpp`, `ramdisk_fs.cpp/.hpp`, `tmpfs.cpp/.hpp`, `devfs.cpp/.hpp`, `procfs.cpp/.hpp`, `procfs_srv.cpp/.hpp`, `pipe.cpp/.hpp`.
- `src/kernel/driver/**` (all 31 files): `driver.cpp/.hpp`, `driver_pds.cpp/.hpp`, `iocd.cpp/.hpp`, `block_srv.cpp/.hpp`, `block_device.cpp/.hpp`, `ahci.cpp/.hpp`, `ahci_protocol.hpp`, `ata_pio.cpp/.hpp`, `virtio_blk.cpp/.hpp`, `virtio_net.cpp/.hpp`, `virtio_mmio.cpp`, `virtio_pci.cpp`, `virtio_gpu.cpp/.hpp`, `ramfb.cpp/.hpp`, `fw_cfg.cpp/.hpp`, `fb_backing.cpp/.hpp`, `dma.cpp/.hpp`.
- `src/kernel/term/term_srv.cpp/.hpp`; `src/kernel/console/urc.cpp/.hpp`.
- `src/services/terminal/**` (5 files): `terminal.cpp/.hpp`, `framebuffer.cpp/.hpp`, `font.hpp`.
- `src/programs/demo/demo.cpp/.hpp`.
- `userspace/vfs-srv.c`, `userspace/vfs-srv-parity.c`, `userspace/block-pd.c`, `userspace/fb-pd.c`, `userspace/term-srv.c`, `userspace/term-srv-parity.c`.
- `tools/term-srv-parity.sh`, `tools/term-srv-parity.exp`, `tools/term-srv-fault-mon.sh`, `tools/vfs-srv-parity.sh` (compatibility stub) — legacy parity/fault tooling for deleted PD binaries.
- Test files retired/renamed per TEST STRATEGY (e.g. `test_vfs_srv.cpp` → `test_vfsd_live.cpp`; legacy backend/driver unit files removed as listed there).

### MODIFY / ADD — retained homes and callers
- `src/kernel/ipc/ipc.cpp` — relocation home for the S4-named client/protocol implementations (also adapted for FRAME shared window and bounded header publish): `vfs_client` lifecycle wrappers (`set_pid/get_pid/alive/epoch/bump_epoch/on_restart/on_pd_death/note_dead_owner/bind/backend_mask/backend_available/rpc/fault_corrupt/capture_identity/restore_identity/snapshot_reset/route_stats/route_stats_reset/test_drop_pd_window`), `vfs_channel_client` route/channel wrappers, `vfs_route` path/channel routing (LOCAL read/write through VFSD control-window READ/WRITE, no kernel backend staging; non-bound `g_vfs_control_phys/pages` cell for header publish; bound `(phys,pages,live,epoch)` only after BIND success; every bind-failure path clears bound/control cells), `vfs_chan` channel state machine + QE seams, `vfs_srv` bind/identity/RPC/close-async/resolve/open_meta/stat_meta/readdir_meta/mutate/channel_bind/test seams plus the pure client probe wrappers `vfs_srv_open/close/read/write/stat/readdir/create/unlink/backend_status/fault_backend` re-homed **without any `vfs_backend_io`/kernel backend staging** (name/bytes staged only to the control window; VFSD supplies/fetches backend data; used by vfsd_live per-backend tests), `block_srv` full client from `driver/block_srv.cpp` — **every** shared-window site adapted: `encode_row_handle` (FRAME/BLOCK_SHARED uses `sdf_role_cap` handle; `sdf_role_frame` only for DMA_REGION if retained), `block_srv_bind` CAP_GET loop (FRAME uses `specs[i].addr/size`; no `sdf_role_frame`), shared-window resolution loop (accept `CapKind::FRAME` with tag `BLOCK_SHARED`, derive phys/pages from specs/record; keep DMA_REGION compatibility), `transfer_sector` unchanged; `clear_bound()` is called on **every** `block_srv_bind()` failure path and by `block_srv_on_restart()` before header publication (stale backend/sectors/phys never leak); `procfs_srv` proxy client from `vfs/procfs_srv.cpp`, `net_client` unchanged. No wake_flag/wake-message/IRQ-event additions. Add single publish helper `bool publish_control_header(uint64_t control_phys) noexcept` + VFSD-local READ/WRITE staging helpers per A2b.
- `src/kernel/ipc/pd_registry.cpp` — remove S4 VFS_SRV forwarding special-case (`pd_registry.cpp:30-37,72-77,86-90,311-320,352-355`); VFS_SRV PID/epoch lives in pd_registry directly; extend `get_role_frame()` to accept `CapKind::FRAME` as well as `DMA_REGION`; add `driver_client` implementation body from `driver/driver_pds.cpp` (`set/get_pd_pid,pd_alive,pd_epoch,pd_bump_epoch,pd_on_restart,pd_note_dead_owner,pd_rpc,pd_bind_caps,pd_bind,pd_bind_rtc,pd_rtc_push_epoch,pd_bind_shm`, serial/console wrappers); keep `iocd::` symbols here. **BLOCK_SRV PID cell decision:** authoritative storage remains `block_srv::get_block_srv_pid()` (moved to `ipc/ipc.cpp`, fed by taskdefs `pd_set_block_srv`); header sources pid from `block_srv::get_block_srv_pid()` and generation from `Scheduler::find_task(pid)->generation` (0 if invalid/dead); do **not** read `pd_registry::role_pid(BLOCK_SRV)` (currently 0).
- `src/kernel/ipc/vfs_client.hpp` — delete `struct LocalNode` and every `local_*` declaration; doc impl in `ipc/ipc.cpp`.
- `src/kernel/ipc/vfs_channel_client.hpp`, `block_client.hpp`, `driver_client.hpp`, `iocd_client.hpp`, `procfs_client.hpp` — doc/API cleanup; `driver_client.hpp` remove `boot_init_driver_registry/boot_probe_block_and_mount_fat32/boot_probe_virtio_net/driver_count/driver_name/driver_description/driver_state/driver_load/driver_loaded_name` (shell `driver`/modlist moves to pd_registry); no legacy includes.
- `src/kernel/ipc/vfs_types.hpp` — remove `struct Vnode;` forward decl/stale comments; add exact 64 B `VfsControlHeader` + `kVfsControlHeaderMagic=0x56464354484C4431ULL`/`kVfsControlHeaderVersion=1` at `kVfsHdrOffset=0x3080` (below); keep VfsRpc/channel ABI/layout unchanged.
- `src/kernel/task/boot_sdf.hpp` — add `CapTag::VFS_BLOCK_SHARED = 27` (mirror `DRV_CAP_TAG_VFS_BLOCK_SHARED = 27` in `userspace/driver_pd.h`); declare `bool ensure_block_shared_backing() noexcept;` (boot-lifetime backing owner; idempotent); update row-order comments: BLOCK_SRV `[BLOCK_SHARED (FRAME pinned 4-page boot-lifetime backing), BLOCK_MMIO?, BLOCK_IRQ?]`; VFS_SRV `[VFS_CONTROL (DMA_REGION idx0), VFS_INITRD_CHUNK x1..3 (DMA_REGION), VFS_BLOCK_SHARED (FRAME pinned 1-page alias to `block_phys + BLK_DATA_OFF`, static_assert `BLK_DATA_OFF == PAGE_SIZE`)]`.
- `src/kernel/task/boot_sdf.cpp` — implement `ensure_block_shared_backing()` as the single initialization owner: idempotent, guarded `#if CONFIG_BLOCK_SRV` only, allocates 4 zeroed user pages `PMM::alloc_user_contiguous(kBlockRegionPages)` once, static phys/pages never freed; failure sets phys/pages=0 and returns false. Call sites (all guarded `#if CONFIG_BLOCK_SRV`; no symbol/call exists when BLOCK_SRV=0): `kernel.cpp` boot before `task::reboot_from_table()`; `sdf_compose()` for BLOCK_SRV/VFS_SRV before `sdf_row`; `vfs_srv_bind()`/`block_srv_bind()` before row query if not yet ensured; `sdf_row()` remains a pure query (never allocates): `sdf_row(BLOCK_SRV)` with backing absent returns 0 caps (capless degraded row allowed by `sdf_zero_caps_allowed(BLOCK_SRV)`; block I/O fail-closed); `sdf_row(VFS_SRV)` with backing absent omits `VFS_BLOCK_SHARED` and keeps control+initrd row (FAT32 live bit cleared). Backing present: `sdf_row(BLOCK_SRV)` first cap `CapSpec{FRAME, block_phys, 4*PAGE_SIZE, ..., BLOCK_SHARED}` always when backing exists, even if device caps are zero/degraded (off-x86 no-IOMMU/no-controller/backend NONE/sectors 0); `sdf_row(VFS_SRV)` appends `CapSpec{FRAME, block_phys + BLK_DATA_OFF, PAGE_SIZE, ..., VFS_BLOCK_SHARED}` (1-page data-page alias; static_assert `BLK_DATA_OFF == arch::PAGE_SIZE`); `mint_one(FRAME)` create_pinned non-owning; publish FRAME `rec.addr = specs.addr`, `rec.pages = ceil(size/PAGE_SIZE)`; `pd_registry::get_role_frame` accepts FRAME. VFS_SRV initrd copy loop unchanged; policy-only allows FRAME; row max 5 <= kMaxCapsPerRole (8).
- `src/kernel/cap/fd_table.hpp`, `src/kernel/cap/cap.cpp` — remove `vfs::Vnode*` field/type; keep 32 B layout/offsets with scalar/object id in first 8 bytes; keep `FdKind`; replace `fd_install_kernel` with `fd_install_special(FileDescription&, FdKind, uint64_t flags)`; implement special-fd read/write/lseek/fstat/fcntl/dup/dup2/fork for DEV_NULL/DEV_TTY/DEV_CONSOLE/DEV_KBD/DEV_RANDOM/PIPE_CHANNEL/TIMERFD using `console_client`/`serial_client`/`input_clients`/`kernel::random_fill` (devfs semantics migrated from `vfs/devfs.cpp` without VnodeOps); remove every `vfs_client::local_*` call; remove cwd vnode side table.
- `src/kernel/cap/cwd.hpp` + `cap.cpp` — drop `cwd_legacy_vnode/cwd_legacy_set` and vnode param from `cwd_set`; keep path/handle/epoch; update `task.cpp`, `proc_fork_carve.cpp`, `elf_loader.cpp`, `syscall_handlers_fs.cpp`, `shell.cpp`.
- `src/kernel/syscall/syscall_handlers_fs.cpp` — remove `resolve_then_authorize`/`resolve_parent_then_authorize` LocalNode paths and all `local_*` fallbacks; path ops route solely through `vfs_channel_client` (open/stat/readdir/mkdir/unlink/rmdir) when `CONFIG_VFS_SRV`, fail closed otherwise; `/dev/*` opens install fd special kinds after broker/vfsd authorize; `sys_pipe` uses fd_table PIPE_CHANNEL; cwd uses `cwd_set_handle`; keep fd-op authorize IPC and typed errors.
- `src/kernel/syscall/syscall.cpp`, `syscall_handlers_process.cpp`, `syscall_handlers_posix_time.cpp`, `syscall_handlers_misc.cpp`, `syscall_handlers_sync.cpp`, `syscall_helpers.hpp` — replace `vfs::` includes with `ipc/vfs_types.hpp` as needed; remove `local_create_err/local_resolve/local_node_open`; `syscall_path_open` uses fd special or channel route; timerfd fd special; sync keeps `vfs_channel_client::notify_pulse`.
- `src/kernel/elf/elf.cpp` — replace `local_open_std_fds/local_prepare_exec_std_fds` with fd_table DEV_TTY std-fd setup helper (0..2, same refcount discipline).
- `src/kernel/elf/elf_loader.cpp`, `elf_shared.cpp` — replace `local_resolve/local_size/local_has_read/local_read/local_release` with image reads via `initrd::find` + `boot_image::copy_initrd` for initrd paths and `vfs_channel_client` control read for VFSD paths; fail closed typedly; remove LocalNode; preserve size/segment bounds checks.
- `src/kernel/proc/proc_svc.cpp` + `proc_svc.hpp` — exec reads ELF image via boot_image/initrd or vfs_channel_client; add Vnode-free bounded procfs renderer/lookup/readdir API rewritten from `vfs/procfs.cpp` (node table + live meminfo/stat/health/pci/self/pid rendering; renders stay kernel-side per vfs-srv.md:52-53) replacing VnodeOps; kernel VFS route calls it to stage PROCFS into control window.
- `src/kernel/proc/proc_fork_carve.cpp` — fd/cwd copy API updates only; remove vfs comments/includes.
- `src/kernel/kernel.cpp` — remove `local_init/local_mount_*/local_mount_named/local_mount_ramdisk` calls, `boot_init_driver_registry`, `boot_probe_block_and_mount_fat32`, `boot_probe_virtio_net`; call `sdf::ensure_block_shared_backing()` once at boot before `task::reboot_from_table()` under `#if CONFIG_BLOCK_SRV` (no-op/absent when BLOCK_SRV=0); boot relies on VFSD/initrd/boot_image; no default flip.
- `src/kernel/log/console_tx.cpp` + `console_client.hpp` — delete `kernel/console/urc.hpp`, `services/terminal/*` includes and every `service::Terminal/Framebuffer` + `urc::` `#else` branch; make existing kernel-side capture/async-queue/ring implementation unconditional (OFF: display_available false/backend "none", kernel-side capture+async queue+serial wire still work); call `display_topology::capture()` in `init()`; preserve #718 lock-free ring/emergency/verdict paths.
- `src/kernel/input/serial_input.cpp` — remove `driver/iocd.hpp`/legacy IOCD keyboard IPC read; implement `input_clients` via `serial_client::rx_poll_byte` + kbd-pd input ring when `CONFIG_DRIVER_PD_KBD`, else retained `arch::Keyboard` decode/ring seam.
- `src/kernel/arch/x86_64/keyboard.cpp` — remove `iocd.hpp` and IOCD_IRQ_EVENT/keyboard-read forwarding; gate IRQ33/port ownership under `CONFIG_DRIVER_PD_KBD`; keep pure decode helper/ring seam.
- `src/kernel/task/boot_sdf.cpp` — also delete `services/terminal/framebuffer.hpp` include and legacy Framebuffer FB-row `#else` branch; use `display_topology` (captured before row compose) for FB row in both configs; keep SDF/TaskDef rows/caps and scanout mint.
- `src/kernel/task/taskdefs.cpp` — swap `driver/iocd.hpp`/`driver/driver_pds.hpp`/`driver/block_srv.hpp` to `ipc/iocd_client.hpp`/`ipc/driver_client.hpp`/`ipc/block_client.hpp`; remove `CONFIG_TERM_SRV` token from config guard; keep single `"vfsd"` row and block-srv row; hooks resolve in ipc.cpp/pd_registry.cpp; `pd_restart_block_srv` sequence: `sdf_rebind(BLOCK_SRV)` → `block_srv::block_srv_on_restart(pid)` → `vfs_client::bind()` (re-conveys VFSD caps/header; no VFS epoch bump).
- `src/kernel/task/task.cpp` — fd_table init without vnode (helper/zero); cwd API signatures; comments.
- `src/kernel/core/global_state.hpp/.cpp` — remove deleted Fat32Partition accessors/member (`get_fat32_partition/try_set_fat32_partition`); VfsState holds no fs object.
- `src/kernel/nexios_config.h` — remove `CONFIG_TERM_SRV`/`CONFIG_TERM_SRV_FAULT_INJECT` definitions/guards (retired feature); keep driver-PD/VFS_SRV/BLOCK_SRV/frame-map/thread-base defaults unchanged in S5-A; update comments (S5-B/C owns flips).
- `src/services/shell.cpp` (+ `shell.hpp`) — replace local_write/Vnode redirect with `vfs_channel_client`/fd special writes; replace cwd_legacy with handle-based cwd; replace DriverRegistry `driver`/`modlist` helpers with `pd_registry` role enumeration/liveness (bounded, read-only).
- `src/kernel/ramdisk/ramdiskd.cpp/.hpp` — retained; no wire change; VFSD uses its existing 400/401/402 opcodes via IPC (see A2b).
- `userspace/vfsd.c` — A2b owner implementation: control-header mirror/validation; CAP_GET kind 4/6 mapping (control/initrd/block alias); PD-owned INITRD cpio-newc parser over chunks; FAT32 over block-srv client RPC + mapped block shared window; RAMDISK over ramdiskd chunked IPC; PROCFS validation unchanged; bounds/fail-closed/epoch purge (exact contract below).
- `userspace/driver_pd.h` — add `DRV_CAP_TAG_VFS_BLOCK_SHARED = 27` (mirror boot_sdf.hpp CapTag); document VFSD row order; no BlockRpc duplicate change (block-srv/vfsd mirrors remain byte-identical to block_client.hpp).
- `userspace/block-srv.c` — `blk_map_cap` and all shared-window checks accept `BLK_CAP_FRAME` (4) as well as legacy `BLK_CAP_DMA_REGION` (6): `blk_unmap_all` unmaps FRAME window VA; `blk_map_cap` stale-handle replacement unmaps FRAME; `blk_map_cap` frame-map branch uses SYS_FRAME_MAP for kind 4; `blk_probe` virtio shared-window scan accepts FRAME; CAP_GET shared-window publication (`g_frame_va/_phys`) accepts FRAME; BIND/GEOMETRY/READ_BLOCK/IRQ/ATA/virtio behavior unchanged; update comments/static asserts.
- `tools/meson/check_footprint.py` (NEW host tool) + `tools/meson/footprint-manifest.txt` (NEW manifest, **anchored before deletion**): scope = ALL production source extensions `.cpp/.cc/.cxx/.hpp/.h/.inl/.inc/.S/.asm` under `src/kernel` (excluding `src/kernel/test/**`) + `src/services/**` + `src/programs/**`. **Measured baseline at c461e514f:** 573 files / 168,480 lines; **deleted: 73 files / 22,749 lines** (71 legacy-dir files 22,551 lines + `src/programs/demo/{demo.cpp,demo.hpp}` 198 lines); **planned relocation allowance: 9,000 incremental lines** (deltas over baseline; absolute per-file ceilings = baseline + delta): `ipc.cpp` baseline 2,610 + delta 5,800 = ceiling 8,410 (moved lines budget 5,439 from vfs.cpp:720-1354 635 + vfs_srv 1,436 + vfs_route 1,017 + vfs_chan 1,651 + block_srv 517 + procfs_srv 183 + adaptation 300 = 5,739 ≤5,800); `pd_registry.cpp` baseline 383 + delta 450 = 833 (driver_pds 368 + adaptation ≤82); `cap.cpp` baseline 1,413 + delta 450 = 1,863; `proc_svc.cpp` baseline 767 + delta 1,150 = 1,917 (covers procfs.cpp 1,022 rewritten Vnode-free ≤1,150); `boot_sdf.cpp` baseline 1,493 + delta 300 = 1,793; `console_tx.cpp` baseline 1,830 + delta 200 = 2,030; all other allowed retained files combined delta ≤650 (each manifest entry pins absolute baseline + approved delta; unlisted files exact baseline). Delta sum = 5,800+450+450+1,150+300+200+650 = 9,000. **Pinned ceiling: 500 files / 154,731 lines** (145,731 post-deletion baseline + 9,000 = 154,731; file count 573 − 73 = 500). Gate computes expected ceiling `baseline_file_lines + delta` and rejects any file over its absolute per-file ceiling or total >154,731. Gate rejects: forbidden dirs; any `.inl` **or `.inc`** under `src/kernel`/`src/services`; any file not in exact manifest; any file exceeding its pinned line budget; total source lines >154,731; canonical production `.cpp` count ≠153 (baseline 186 − 33 deleted =15 vfs+16 driver+1 term+1 console; 7 post-S0 TUs accounted: `pd_registry.cpp`, `vfs_backend_io.cpp`, `vfs_chan.cpp`, `vfs_route.cpp`, `sched_context.cpp`, `syscall_handlers_schedctx.cpp`, `scheduler_schedctx.cpp`; parent r8 150 arithmetic superseded by measured 153); content scan for legacy identities (`struct VnodeOps`, `namespace kernel::vfs` engine defs, `Terminal::`, `Framebuffer::`, `DriverRegistry::`, `urc::emit`, `term_srv_`, `fat32_mount`, `ahci_`, `ata_pio_`, `virtio_blk_`, `virtio_net_`, `virtio_gpu_`, `ramfb_`, `fw_cfg_`, `fb_backing_`, `vfs_backend_io::`, `local_resolve`, plus renamed variants `VnodeOps`/`Vnode::`/`fat32fs` etc.) against an **explicit retained-client symbol allowlist** (function names listed in AFFECTED FILES ipc.cpp/pd_registry.cpp/cap.cpp/proc_svc.cpp only); prints canonical `.cpp` + all-source totals.
- `tools/meson/build.sh` — invoke footprint gate on every build (all arches/builddirs) after style/sched-lock; fail closed. (Host test wiring is in `tests/meson.build` host_tests list, not under a new `tests/meson/` directory.)
- `tools/validate_style.py`, `tools/sched_lock_scan.py` — remove deleted-path allowlist entries `src/services/terminal/font.hpp` (line 590) and `src/kernel/vfs/{vfs.hpp,devfs.cpp,initrd_fs.cpp,pipe.cpp,procfs.cpp}` (lines 645-649); ensure no `.inl`/`.inc` source admission and no `Terminal::init`/`boot_probe_block_and_mount_fat32` boot-alloc exemptions; no blanket exemptions; do not re-baseline `audits/sched-lock-baseline-722.txt` without approval.
- `tools/srv-pd-fault-mon.py` — remove `termfault`/`vfs-srv` probe references from help/validation/default probe docs; default probe path `/bin/vfsd.c.elf`, vfsd parity uses `tools/vfsd-parity.sh`/`vfsd_live`; keep log-srv/block-srv usage.
- `tools/vfsd-parity.sh` — update stale `vfs-srv-probe` wording and the line-2 rename comment (`vfs-srv-parity.sh` string) to vfsd probe/ramdisk pattern; no deleted binary/script references.
- `packaging/meson.build` — remove the `vfs-srv.c.elf`/`vfs-srv-parity.c.elf`/`block-pd.c.elf` skip filter (lines 109-112) after source deletion; assert packaging auto-glob stages no deleted legacy ELF; update comments.
- `src/services/shell.cpp` — replace `vfsfault` vfs-srv wording (line 383) with VFSD/vfsd_live wording; update driver/modlist/cwd/redirect per A1.
- `src/meson.build` — update `selftest_infra_rel/selftest_tests_rel` (drop `test_block_device.cpp`, `test_fat32.cpp`, `test_vfs_fat32.cpp`; add retained replacements if required); auto-glob handles source deletion; remove explicit legacy names.
- `src/kernel/test/test_registry.cpp`, `test_weak_stubs.cpp`, `test_expected_counts.hpp`, `tools/test-policy.tsv`, `tools/meson/list_tests.py` — remove retired registrations/stubs/class rows; replace `vfs_srv_live`→`vfsd_live`; add `kernel_footprint_no_vfs_driver_terminal` test registration/class row (parent r8 name retained; host `tools/meson/tests/test_footprint_gate.py` is the supplementary filesystem/manifest proof); update aggregate groups and counts from measured `--dump-counts` actual registrations.
- `tests/meson.build` — register `host/test_footprint_gate` in `host_tests` (`tools/meson/tests/test_footprint_gate.py`, args builddir/arch) so `meson test -C <builddir> --suite host` executes it; keep style host test.
- `tools/meson/tests/test_footprint_gate.py` (NEW host test) — negative tests: synthetic `.inl`/`.inc` under src/kernel rejected; forbidden-dir file/manifest mismatch rejected; header/TU absorption and renamed-symbol re-home into existing allowed file beyond per-file line budget rejected; total ceiling exceeded rejected; clean tree accepted; also source-checks `userspace/vfsd.c` for no stores through `g_block_win_va` (rejects subscript/`*`-deref LHS; allows mapping/unmap assignments `g_block_win_va = va;` / `= 0;`) (block-window capability boundary).
- `src/kernel/test/test_config_checks.cpp` — add kernel test `kernel_footprint_no_vfs_driver_terminal` (`__has_include` for every removed legacy header category + static asserts; parent r8 name retained, supersedes planned `s5a_footprint_headers_absent`; host gate covers zero-dir/manifest).
- `docs/specs/{microkernel-transition,vfs-srv,block-srv,driver-pds,console-pd,term-srv,configuration}.md` — record S5-A closure boundary, retained client homes, VFSD control header handshake/row order/backend ownership/peer wire, FRAME shared-window capability boundary/limited-review contract, transitional default-OFF runtime matrix, owner decisions, and parent r8 test-name traceability (`kernel_footprint_no_vfs_driver_terminal` retained; `host/test_footprint_gate` supplementary); no S5 final default flips.

## INVARIANTS & CONCURRENCY BOUNDARIES

- **No .inl absorption / no new production .cpp**: no file under `src/kernel/**/*.inl`; no new production `.cpp`; client/protocol code moves only into existing S4 homes named by plan-476 (`ipc/ipc.cpp`, `ipc/pd_registry.cpp`, `cap/cap.cpp`, `log/console_tx.cpp`, `input/serial_input.cpp`, `time/posix_time.cpp`, `elf/elf_loader.cpp`, `proc/proc_svc.cpp`). Every moved function is listed; total-production-source line ceiling gate proves no legacy engine/driver/terminal code survives.
- **Zero legacy directories**: no `src/kernel/vfs`, `src/kernel/driver`, `src/kernel/term`, `src/kernel/console`, `src/services/terminal` after S5-A; no production include of those paths.
- **Single owner**: VFSD owns namespace/backends/procfs validation/open/policy and now LOCAL backend data reads; kernel `cap/fd_table` owns fd→channel cap/ref/flags/offset + special fd semantics (`CHANNEL, PIPE_CHANNEL, DEV_NULL/TTY/CONSOLE/KBD/RANDOM, TIMERFD`); console PD owns display; serial/kbd/rtc/block/net PDs own hardware; kernel keeps initrd/boot_image cpio parser for boot ELF/rc/fstab, kernel-side Vnode-free procfs renderer (spec-permitted), PMM frame mint, cap/IRQ routing, panic/raw emergency only.
- **VFSD backend ownership/ABI (tracked)**: VFSD row order `[VFS_CONTROL DMA_REGION, VFS_INITRD_CHUNK DMA_REGION x1..3, VFS_BLOCK_SHARED FRAME?]`; `CapTag::VFS_BLOCK_SHARED = 27` mirrored in `userspace/driver_pd.h`; `VfsControlHeader` 64 B at `kVfsHdrOffset=0x3080` (see A2b) mirrored byte-for-byte in `ipc/vfs_types.hpp` and `userspace/vfsd.c` with static asserts/includes; all peer RPCs use existing `BlockRpc` 48 B (mirror `ipc/block_client.hpp`), existing `RAMDISK_*` 56 B request/40 B reply chunk protocol, existing `VfsRpc` 48 B; no other ABI additions.
- **VFSD window/mapping bounds**: control window 4 pages/0x3000 data + name 64 B + header 64 B + stats; mapped via CAP_GET kind 6 idx0; initrd chunks kind 6 idx>=1 each <=2 MiB; block backing is one boot-lifetime 4-page pinned FRAME shared by BLOCK_SRV (`TAG_BLOCK_SHARED`, 4 pages) and VFS_SRV (`TAG_VFS_BLOCK_SHARED`, 1-page alias at `block_phys + BLK_DATA_OFF`, static_assert `BLK_DATA_OFF == PAGE_SIZE`); both non-owning `create_pinned` caps, never freed on PD restart => no dangling alias/UAF; VFSD maps only the `BLK_DATA_OFF` page via SYS_FRAME_MAP (data at alias offset 0; page co-locates block-srv header/status/IRQ-stats at 0x200/0x300/0x400; queue page excluded), never writes through it (source gate + runtime digest of co-located metadata/queue; RW mapping required by SYS_FRAME_MAP's WRITE-right rule, documented limited-review contract in docs/specs/vfs-srv.md/block-srv.md); all reads bounded by mapped va/size; missing/mismatched cap/header magic/version/epoch/phys => fail closed -ENOSYS/-EIO; no dereference of unmapped VA; CAP_GET re-convey unmaps stale VA first.
- **VFSD backend bounds/fail-closed**: INITRD cpio parser bounded 128 entries, name <=63, fields validated, data range <= 6 MiB/3 chunks, trailer required; FAT32 root-only (as S4 vfsd), BPB/MBR validated (512 B sector, cluster 1..128 sectors, FAT32 signatures, sectors <= header block_sectors), chain loop <=64 clusters, 1 sector RPC per step, 1 in-flight peer RPC, stale/mismatched reply rejected; RAMDISK 512 B block = 16x32 B IPC chunks (`sender_pid=getpid()` populated), super/dir block cache 11 blocks, span <=32 blocks per 12 KiB read, NOGRANT/NOMEM/mismatch -> -EIO; PROCFS window validated digest/prefix as today; TMPFS/PIPE/DEVFS unchanged. **Bounded peer RPC:** all VFSD→block-srv/ramdiskd calls use `vfsd_peer_rpc()` = `ipc_send` + `ipc_recv_timeout(..., 1000 ticks)` loop with bounded `8×64 B` pending inbox, one attempt, timeout/peer-hang -> typed -EIO fail-closed (no unbounded `ipc_send_sync` in VFSD); every op returns typed -ENOSYS/-EIO/-EROFS/-EINVAL.
- **Locking**: `pd_registry` state only under `IrqGuard` + `LockRank::Leaf`; no PMM/cap/IPC/find_task/reschedule under Leaf; `vfs_route`/`vfs_chan` claim serialization unchanged (bounded claim, no blocking RPC under kernel spinlocks); VFSD window header published under claim immediately before every send with release fence; VFSD itself single-threaded event loop (one VfsRpc at a time; acquire fence after recv; peer RPC uses bounded `ipc_recv_timeout` 1000 ticks + bounded pending inbox, never unbounded); `fd_table`/`cwd` under existing task/IRQ discipline; `console_tx` keeps #718 lock-free ring + safe-point drain; no wire I/O under locks.
- **S4 client APIs only**: production callers include only `ipc/vfs_client.hpp`, `ipc/vfs_types.hpp`, `ipc/vfs_channel_client.hpp`, `ipc/block_client.hpp`, `ipc/driver_client.hpp`, `ipc/iocd_client.hpp`, `ipc/procfs_client.hpp`, `cap/fd_table.hpp`, `cap/cwd.hpp`, `log/console_client.hpp`, `ipc/serial_client.hpp`, `input/input_clients.hpp`, `time/rtc_client.hpp`, `ipc/pd_registry.hpp`, `elf/boot_image.hpp`, `proc/proc_svc.hpp` (procfs renderer), `initrd/initrd.hpp`.
- **No dynamic allocation on RT paths** (CODING_STYLE §4): all new special-fd/procfs/VFSD backend paths use fixed buffers/static tables; no `new/delete/MemPool` on syscall/ISR/panic paths; no new boot-alloc exemption; MemoryChecker Errors 0 with no widened exemption list.
- **No verdict/panic change**: raw emergency/boot/PD-dead and x86 debugcon sync path preserved; removing Terminal/Framebuffer must not change serial bytes/verdict output; capture seam preserved.
- **Config defaults unchanged in S5-A**: VFS_SRV=0, BLOCK_SRV=0, driver-PD defaults 0, frame maps 8, SHM rings 8, thread base 0x64000000, TERM_SRV removed; default-OFF compile/link all arches; ON-override builddirs exercise VFSD/PD paths; **independent-knob matrix** includes `CONFIG_VFS_SRV=1, CONFIG_BLOCK_SRV=0` compile/link (all arches debug) where header publication compiles with block fields zero/NONE/0 (no block-client symbols) and FAT32 live bit is 0; BLOCK_SRV row absent backing returns capless degraded row (fail-closed). No default flip, no wake ABI, no snapshot_reset policy change.
- **ResourceTracker**: no new resource types; deleted legacy fds/vnodes reduce counts; passing classes keep tracker delta 0.

## STEP-BY-STEP CHANGES

Strict order: A0 gates → A1 non-VFS closure → A2a client relocation → A2b VFSD LOCAL ownership (owner-approved option a) → A2c VFS delete + callers → A3 tests/counts → A4 docs/verification. Do not delete a legacy dir before callers/client impls compile clean; no code before plan audit approval.

1. **A0 — footprint/style gate repair (tools only):**
   - Add `tools/meson/check_footprint.py` implementing the invariant checks above; hardcode the pre-anchored baseline in the tool (573 files/168,480 lines, deleted 73/22,749 incl. demo, incremental allowance 9,000 with absolute ceilings: ipc 8,410 / pd_registry 833 / cap 1,863 / proc_svc 1,917 / boot_sdf 1,793 / console_tx 2,030 / other combined +650, total ceiling 500 files/154,731 lines, canonical `.cpp` 153) and add `tools/meson/footprint-manifest.txt` listing the exact **500** expected production files with `baseline_lines + delta = absolute_ceiling`; host test asserts relocation-budget arithmetic (5,439 moved + 300 adaptation ≤5,800; procfs rewrite ≤1,150; sums =9,000) fits pinned budgets. Fail on forbidden dirs, any `.inl`/`.inc` under `src/kernel`/`src/services`, source not in manifest, absorbed-legacy identity outside explicit retained-client allowlist (`vfs_srv_*`/`vfs_client::*`/`vfs_channel_client::*`/`vfs_route::*`/`vfs_chan::*`/`block_srv::*`/`procfs_srv::*`/`driver_client::*`/`iocd::*`/`procfs_render_path`/`procfs_lookup`/`procfs_readdir`/`fd_*` in the allowed files only), total source lines >154,731, any file over its absolute per-file ceiling, or canonical production `.cpp` !=153 (baseline 186 − 33; 7 post-S0 TUs enumerated).
   - Wire `tools/meson/build.sh` to run footprint gate on every build; nonzero exit fail closed.
   - Audit `tools/validate_style.py`/`tools/sched_lock_scan.py`: confirm no `.inl` admission and no `Terminal::init`/`boot_probe_block_and_mount_fat32` boot-alloc exemptions; add no blanket exemptions; do not touch `audits/sched-lock-baseline-722.txt`.
   - Add host parity test `tools/meson/tests/test_footprint_gate.py` and register `host/test_footprint_gate` in `tests/meson.build` `host_tests` (runs under `meson test -C <builddir> --suite host`); negative cases: synthetic `.inl`/`.inc`, forbidden-dir file, manifest file missing/extra, over-ceiling lines, over-per-file budget, header/TU absorption and renamed-symbol re-home into an existing allowed file, absorbed legacy symbol, plus clean-tree accept.
2. **A1 — delete driver/term/console/terminal/demo and relocate client bodies:**
   - Move `driver/block_srv.cpp` body into `ipc/ipc.cpp` (`namespace kernel::block_srv`, `#if CONFIG_BLOCK_SRV`); move `driver/driver_pds.cpp` body into `ipc/pd_registry.cpp` (keep `driver_client` namespace; no legacy includes); move `vfs/procfs_srv.cpp` body into `ipc/ipc.cpp` (`CONFIG_PROCFS_SRV`); remove `pd_registry` VFS_SRV forwarding special-case (store directly in `g_role_pids`).
   - Rewrite `log/console_tx.cpp`: delete legacy includes and every `#if CONFIG_DRIVER_PD_FB #else service::Terminal/Framebuffer/urc` branch; make kernel-side capture/async queue implementation always compiled; OFF display_available=false/backend "none"/no FB ring; init calls `display_topology::capture()`; preserve serial/emergency/debug/verdict/ring code.
   - Rewrite `task/boot_sdf.cpp` FB row using `display_topology` for both configs (remove `service::Framebuffer`), ensure capture before compose; update `kernel.cpp` drop driver probe/registry calls; remove TERM_SRV macros/guards in `nexios_config.h`; update `CONFIG_TERM_SRV` references in taskdefs/tests/docs; keep `PdRole::TERM_SRV` enum value for row-index stability.
   - Migrate `input/serial_input.cpp` and `arch/x86_64/keyboard.cpp`: remove `iocd.hpp`/legacy IOCD keyboard IPC; keep decode/ring seam and `CONFIG_DRIVER_PD_KBD` gating; input_clients API unchanged.
   - Migrate `cap/fd_table.hpp/cap.cpp`: replace Vnode storage with scalar/opaque object id preserving 32 B layout/offsets; implement special fd reads/writes/seek/fstat/fcntl/dup/fork and PIPE_CHANNEL/TIMERFD refcounts without VnodeOps (console_client/serial_client/input_clients/random); `fd_install_special` replaces `fd_install_kernel`; drop `cwd_legacy_*` side table; update `task.cpp`, `proc_fork_carve.cpp`, `elf_loader.cpp`, `syscall_handlers_fs.cpp`, `shell.cpp`.
   - Migrate `services/shell.cpp` driver/modlist to pd_registry role table; remove DriverRegistry helpers from driver_client header + implementation.
   - Delete all AFFECTED FILES deletion entries in this slice (driver/term/console/services-terminal/demo/userspace legacy); grep confirm no includes.
   - Test updates per matrix (driver/console/input tests; retire legacy DriverRegistry/DMA/AHCI/virtio/Framebuffer tests with replacements).
3. **A2a — relocate VFSD client protocol into S4 homes (before deleting vfs/):**
   - `vfs/vfs.cpp` lines 53-718 (Vnode engine/mount/resolve/readdir/mkdir/unlink) and 1356-1665 (local_* facade) are DELETED; only lines 720-1354 (vfs_client/vfs_channel_client wrappers) move to `ipc/ipc.cpp`.
   - Move `vfs/vfs_srv.cpp` identity/bind/claim/RPC/close-async/control-meta/channel/snapshot/test-seam implementation plus pure client probe wrappers (`vfs_srv_open/close/read/write/stat/readdir/create/unlink/backend_status/fault_backend`) **stripped of `vfs_backend_io`/kernel backend staging** (stage name/bytes only; VFSD fills READ bytes into window); update `vfs_srv.hpp` client declarations into `ipc/vfs_client.hpp`/internal forward decls; no legacy backend includes.
   - Move `vfs/vfs_route.cpp` and `vfs/vfs_chan.cpp` into `ipc/ipc.cpp` (keep `CONFIG_VFS_SRV` guards); remove `vfs_backend_io` include and LOCAL kernel-backend staging; route LOCAL read/write via VFSD control-window READ/WRITE (A2b). Keep claim/lock ordering and test seams; adapt includes to S4 types.
   - Update client headers/docs and callers `cap.cpp`, `syscall_handlers_fs.cpp`, `syscall_handlers_sync.cpp`, `syscall_handlers_posix_time.cpp`, `timer_srv.cpp` to S4 headers only.
4. **A2b — VFSD self-sufficient LOCAL backends (owner-approved option a; exact contract):**
   - **A2b-1 SDF/backing/FRAME wiring (kernel):** `boot_sdf.hpp` adds `CapTag::VFS_BLOCK_SHARED = 27` and `bool ensure_block_shared_backing() noexcept;`; `userspace/driver_pd.h` adds `DRV_CAP_TAG_VFS_BLOCK_SHARED = 27`. `ensure_block_shared_backing()` is the single initialization owner: idempotent, guarded `#if CONFIG_BLOCK_SRV` only (BLOCK_SRV=0 => no backing/alias, header fields zero), allocates 4 zeroed user pages once (`PMM::alloc_user_contiguous(kBlockRegionPages)`), static phys/pages never freed; failure sets phys/pages=0. Called (all guarded `#if CONFIG_BLOCK_SRV`) by `kernel.cpp` at boot before `task::reboot_from_table()`, by `sdf_compose()` for BLOCK_SRV/VFS_SRV before `sdf_row`, and by `vfs_srv_bind()`/`block_srv_bind()` if not yet ensured. `sdf_row()` remains pure (never allocates): backing absent -> `sdf_row(BLOCK_SRV)` returns 0 caps only when backing allocation failed/absent (`phys=0`; capless degraded allowed by `sdf_zero_caps_allowed(BLOCK_SRV)`, block I/O fail-closed); `sdf_row(VFS_SRV)` omits the block alias in that case (control+initrd row valid, FAT32 live bit cleared, header shared phys/pages zero). **Degraded-but-allocated rule:** when backing exists and `CONFIG_BLOCK_SRV=1`, `sdf_row(BLOCK_SRV)` **always** emits `CapSpec{FRAME, block_phys, 4*PAGE_SIZE, ..., BLOCK_SHARED}` as its first cap even if device caps are zero/degraded (off-x86 no-IOMMU/no-controller/backend NONE/sectors 0), and `sdf_row(VFS_SRV)` appends `CapSpec{FRAME, block_phys + BLK_DATA_OFF, PAGE_SIZE, ..., VFS_BLOCK_SHARED}` — so header shared phys/pages and the kind-4 alias are valid, VFSD binds, and only the FAT32 live bit is 0. **Under `#if !CONFIG_BLOCK_SRV` `sdf_row(VFS_SRV)` never emits `VFS_BLOCK_SHARED`**, header block fields are zero/NONE/0/0, and VFSD CAP_GET has no kind-4 cap to validate. static_assert `BLK_DATA_OFF == arch::PAGE_SIZE`. `mint_one(FRAME)` creates non-owning `FrameCap::create_pinned` in both rows (boot-lifetime pages, no UAF across PD restart); `sdf_compose` publishes FRAME `rec.addr=specs.addr`, `rec.pages=ceil(size/PAGE_SIZE)`; `pd_registry::get_role_frame` accepts FRAME. Kernel block client (`ipc/ipc.cpp`) adapts **all** shared-window sites: `encode_row_handle` (FRAME/BLOCK_SHARED uses `sdf_role_cap`; `sdf_role_frame` only for DMA_REGION if retained), `block_srv_bind` CAP_GET loop (FRAME uses `specs[i].addr/size`), shared-window resolution loop (accept FRAME tag BLOCK_SHARED; derive phys/pages from specs/record; keep DMA_REGION compatibility), `transfer_sector` unchanged, `clear_bound()` called on every `block_srv_bind()` failure path and by `block_srv_on_restart()`. `userspace/block-srv.c` adapts **all** checks: `blk_unmap_all` (unmap FRAME window VA), `blk_map_cap` stale-handle unmap/replace (FRAME), `blk_map_cap` mapping (FRAME via SYS_FRAME_MAP), `blk_probe` virtio shared-window scan (accept FRAME), CAP_GET shared-window publication (`g_frame_va/_phys` accept FRAME). `vfs_srv_bind` CAP_GET uses `specs[i].addr/size` for FRAME; only DMA_REGION uses `sdf_role_frame`. New helper symbols: `bool publish_control_header(uint64_t control_phys) noexcept` (ipc.cpp; computes `arch::HHDM_OFFSET+control_phys+kVfsHdrOffset`, writes 64 B header, release fence; single publish API used by all sites), `vfsd_ctrl_header()`, `vfsd_map_block_cap()`, `vfsd_cpio_build()/vfsd_cpio_read()`, `vfsd_peer_rpc()`, `vfsd_block_rpc()`, `vfsd_fat32_read_sector()/vfsd_fat32_resolve()/vfsd_fat32_chain_read()`, `vfsd_ramdisk_read_block()/vfsd_ramdisk_ensure_cache()` (userspace/vfsd.c). VFS_SRV initrd copy loop only touches `DMA_REGION/VFS_INITRD_CHUNK`; policy-only allows FRAME; row max 5 <=8.
   - **Control header ABI (exact 64 B at `kVfsHdrOffset=0x3080`, `ipc/vfs_types.hpp` + mirror `userspace/vfsd.c`, static_assert size/offsets):**
     `magic u64 (0x56464354484C4431), version u32=1, vfs_epoch u32, block_srv_pid u64, block_srv_gen u32, block_srv_epoch u32, block_backend u32 (BlkBackend), block_shared_pages u32, block_shared_phys u64, block_sectors u64, ramdiskd_pid u64` (sum 64; offsets 0/8/12/16/24/28/32/36/40/48/56). Field sources: `vfs_epoch=vfs_srv_epoch()`; **`block_srv_pid=block_srv::get_block_srv_pid()`** (authoritative moved block client cell, NOT `pd_registry::role_pid(BLOCK_SRV)` which is 0), `block_srv_gen` from `Scheduler::find_task(block_srv_pid)->generation` if valid/live else 0; `block_srv_epoch=block_srv_epoch()`; `block_backend=block_srv_backend()`; `block_sectors=block_srv_sector_count()` (read only after a successful `block_srv_bind()`; every failure path/`block_srv_on_restart()` calls `clear_bound()` so values are NONE/0); shared base/pages from `ensure_block_shared_backing()` static backing phys and `kBlockRegionPages` (valid even when block-srv device caps are degraded/row has only BLOCK_SHARED; if a `BLOCK_SRV` `BLOCK_SHARED` record exists require `rec.addr/pages` match, mismatch -> zero/fail-closed; backing absent -> both 0); `ramdiskd_pid=ramdiskd::get_ramdiskd_pid()`. Under `#if !CONFIG_BLOCK_SRV` all block fields published as 0/NONE/0/0 (no block-srv client symbol references compiled). With `CONFIG_BLOCK_SRV=1, CONFIG_VFS_SRV=1`: if backing exists, header `block_shared_phys=block_phys`/`block_shared_pages=4` are published from `ensure_block_shared_backing()` (not conditioned on BLOCK_SRV device caps or pd_registry record), BLOCK_SRV row always composes `BLOCK_SHARED`, and VFS_SRV row emits `VFS_BLOCK_SHARED`; if backing allocation failed (`phys=0`), header shared phys/pages are 0 and no alias is emitted (VFSD still binds with FAT32 unavailable). **Handshake sequence (binding + send):** (1) `ensure_block_shared_backing()` when `CONFIG_BLOCK_SRV`. (2) resolve VFSD control cap `(phys,pages)` directly from SDF/pd_registry record (`sdf_role_frame(VFS_SRV, control_idx)`), not from `window_base()`; store it in a **non-bound control-window cell** `g_vfs_control_phys/g_vfs_control_pages` used only by `publish_control_header()`/HHDM; do **not** call `vfs_srv_record_bound` yet (`vfs_srv_bound_or_rebind()` must still see unbound and call bind). (3) if `CONFIG_BLOCK_SRV`, call `block_srv::block_srv_bind()` once (maps FRAME block window + device caps/probes; bounded; every failure path clears bound block fields via `clear_bound()` -> block fields zero, FAT32 live bit 0). (4) publish header via `publish_control_header(g_vfs_control_phys)` (internally `arch::HHDM_OFFSET+phys+kVfsHdrOffset` + `__atomic_thread_fence(__ATOMIC_RELEASE)`) **before the first CAP_GET**; backend/sectors read only after a successful `block_srv_bind()` (failure/restart => zero/NONE). (5) CAP_GET loop: every send goes through `vfs_srv_rpc` which re-publishes header before send; VFSD maps control cap idx0 first, then validates header magic/version/vfs_epoch; for FRAME alias kind 4 it validates `alias_phys == header.block_shared_phys + BLK_DATA_OFF`, `alias_size == PAGE_SIZE`, `header.block_shared_pages == kBlockRegionPages`; any CAP_GET status/echo mismatch, encode failure, head rejection or BIND rejection calls `vfs_route::vfs_srv_bound_clear()` (and clears `g_vfs_control_phys/pages`) before returning false — **every `vfs_srv_bind()` failure path clears bound state**, so `vfs_srv_bound_or_rebind()` remains false for retry. Retry sequence without a VFS epoch bump is allowed once (existing attempt loop) then fail-closed. (6) BIND sends with header valid; only after BIND success compute live mask (FAT32 iff header block pid/gen live/backend !=NONE/sectors>0/alias present; RAMDISK iff ramdiskd pid !=0) and call `vfs_route::vfs_srv_record_bound(control_phys, control_pages, live, epoch)`; if control window absent or BIND fails, clear bound/control cells and fail without bound publication. (7) **every** direct VFS send site in moved `ipc.cpp` calls `publish_control_header(g_vfs_control_phys)` immediately before send under claim: `vfs_srv_rpc` (all CAP_GET/BIND/probe/route RPCs), `send_noreply_close_locked` (async/teardown close), `vfs_chan` `send_service_wake` (CHANNEL_SERVICE NONBLOCK); channel bind goes via `vfs_srv_channel_bind`→`vfs_srv_rpc`; if header/control phys unavailable, skip send and return fail-closed false; no opaque-op exemptions. (8) VFSD acquire ordering: after `ipc_recv` returns op, `__atomic_thread_fence(__ATOMIC_ACQUIRE)` before reading any `VfsControlHeader` field; kernel release fence precedes IPC send; header validated on every VfsRpc op (CAP_GET exception handled in step 5 after control map; CAP_GET of non-control caps requires valid already-mapped control header; ops before control mapped -> -ENOSYS fail-closed); **legacy `vfsd::Msg` op 100..113 branch is dispatched before VfsRpc parsing and is explicitly exempt from `VfsControlHeader`/control-mapped checks (it reads no header fields); acquire-fence/header validation applies only to VfsRpc path.** **Bind-round tests required:** header absent/mismatch, block-alias CAP_GET before control map, bad magic/version/epoch, alias phys mismatch, forced CAP_GET/BIND failure clears bound cache (`vfs_srv_bound_or_rebind()` false) and subsequent bind/retry succeeds without VFS epoch bump.
   - **VFSD CAP_GET mapping (`userspace/vfsd.c`):** accept kind 6 (DMA_REGION) and kind 4 (FRAME); kind 6 idx0 = control window (`g_win_va`, `g_win_phys`); kind 6 idx>=1 = initrd chunk `g_initrd_chunk[idx-1]` (up to 3, each va/size); kind 4 = 1-page block data alias (`g_block_win_va` = mapping base = block data page; validate alias phys == header.block_shared_phys + BLK_DATA_OFF, size == PAGE_SIZE, header.block_shared_pages == kBlockRegionPages, and `BLK_DATA_OFF == PAGE_SIZE`); **absence/alias rule keyed on shared backing validity (not block_srv_pid):** absence of kind-4 is valid when `header.block_shared_phys==0 && header.block_shared_pages==0 && header.block_backend==NONE && header.block_sectors==0` (covers BLOCK_SRV-off and backing-allocation-failure; bind succeeds, FAT32 live bit 0); a kind-4 cap is valid only when `alias_phys==header.block_shared_phys+BLK_DATA_OFF && alias_size==PAGE_SIZE && header.block_shared_pages==kBlockRegionPages` (works for live degraded block-srv with nonzero pid/backend NONE); a kind-4 cap with zero header shared phys/pages, or nonzero header shared phys/pages with no kind-4 cap -> reject CAP_GET -EINVAL/-EIO**. duplicate/misordered/unmapped/mismatch -> reject CAP_GET -EINVAL/-EIO; re-convey unmaps stale VA first; CAP_GET clears backend caches when row changes; VFSD never writes through `g_block_win_va` (contract below).
   - **INITRD (`userspace/vfsd.c` only; no kernel staging):** bounded cpio-newc parser over logical concatenated chunk VAs (offset -> chunk index = off/0x200000, within chunk; total <= 3*2 MiB): validate `070701`, 13 hex fields, namesize 1..63, data alignment, data within image, trailer `TRAILER!!!`; cache static table max 128 entries `{name[64], data_off u32, size u32, mode u32}` per `vfs_epoch` (clear on epoch change/CAP_GET); RESOLVE/OPEN/READ/READDIR/STAT use PD index; READ copies from chunk VA to `win_data()` bounded by `VFS_DATA_SIZE` and file size/offset; missing chunk/out-of-range/oversize -> -EIO/-ENOENT; no heap.
   - **FAT32 (`userspace/vfsd.c` + existing block-srv; no kernel FAT32 staging):** mirror `BlockRpc` 48 B/op constants from `ipc/block_client.hpp` with static_asserts; **bounded peer RPC helper `vfsd_peer_rpc(dest, req_type, req, req_len, reply, reply_len, expected_reply_type, timeout_ticks)`** implemented with `ipc_send` + `ipc_recv_timeout(buf, 64, 1000)` loop (timeout `kVfsdPeerRpcTimeoutTicks = 1000` ticks matching block-srv `BLK_IRQ_WAIT_TICKS`; one attempt, no infinite retry; `int rc = ipc_recv_timeout(...)`; **signedness-safe**: compare `(uint32_t)rc == expected_reply_type` FIRST (block `MSG_TYPE_REPLY = 0xF0000002U` arrives as negative int; must be accepted), then treat `rc == -1` (`SYS_ERR_GENERIC_FAIL`) as timeout/fail-closed; non-matching/non-timeout messages stored in a bounded pending inbox `8×64 B` for later dispatch; inbox full or timeout -> -EIO fail-closed; VFSD single-threaded claim invariant means no other kernel VfsRpc is in flight during a peer wait); BlockRpc request `op=2 (READ_BLOCK), epoch=header.block_srv_epoch, owner_id=(uint32_t)getpid(), owner_gen=0, lba, arg=monotonic seq` sent to `header.block_srv_pid`; `int rc` compared as `(uint32_t)rc == expected_reply_type` with `expected_reply_type=0xF0000002U` (asserted in tests with real block-srv reply type; not `rc<0`); timeout is `rc == -1`; validate payload `op==2, epoch, owner_id==own, owner_gen==0, arg==seq, status_op==2, status==0` and header `block_srv_pid != 0`, `g_block_win_va != 0`, header shared phys/pages match; one in-flight claim; read 512 B sector at `g_block_win_va + 0` (alias base = data page; kernel base was `BLK_DATA_OFF`); own bounded read-only FAT32 parser: MBR/BPB validate (signature 0x55AA, 512-byte sectors, cluster sectors 1..128 power-of-two, FAT32 sectors_per_fat>0, root_cluster 2.., total <= header.block_sectors), optional MBR partition type 0x0B/0x0C start LBA within disk else raw BPB; root-directory only (match S4 VFSD scope: paths with '/' -> -ENOTDIR), 8.3 entry scan bounded; cluster-chain walk <=64 clusters, loop/EOF-missing/out-of-range -> -EIO; reads copy to `win_data()` clamped `VFS_DATA_SIZE`; writes/mutators -> -EROFS; missing/changed block epoch/pid/header or block window absent => FAT32 live bit 0 and typed fail-closed; kernel no `Fat32Partition`, no `fat32.cpp`. **Capability boundary:** 1-page alias at `BLK_DATA_OFF=0x1000` covers `0x1000..0x1FFF`, which **includes** `BLK_HDR_OFF=0x1200`, `BLK_STATUS_OFF=0x1300`, `BLK_IRQ_STATS_OFF=0x1400` in the same page; only the block-srv queue/descriptor page `0x0000..0x0FFF` is excluded. VFSD pointer is `const volatile unsigned char *` and code contains no stores through `g_block_win_va`; host source check `tools/meson/tests/test_footprint_gate.py` rejects stores **through** `g_block_win_va` (subscript/`*`-deref LHS) while explicitly allowing mapping/unmap assignments `g_block_win_va = va;` / `= 0;`; `vfsd_live_block_window_boundary` digests the co-located header/status/IRQ-stats bytes (0x1200..0x14FF) and queue page before/after VFSD FAT32 ops to prove unchanged; mapping is RW because SYS_FRAME_MAP requires WRITE cap right + maps RW — documented limited-review contract in docs/specs/vfs-srv.md/block-srv.md (metadata co-location explicitly acknowledged).
   - **RAMDISK (`userspace/vfsd.c` + existing ramdiskd 400/401/402 wire; no kernel ramdisk_fs):** mirror `RamdiskdMsg` 56 B / `RamdiskdReply` 40 B / constants (512 B block, 16×32 B chunks, 32768 blocks, error codes) with static_asserts; each chunk request is zeroed then populated `sender_pid = (uint64_t)getpid()`, `block_no`, `chunk_idx`, `data[32] = 0` for read; use **bounded `vfsd_peer_rpc(header.ramdiskd_pid, 400, &req56, 56, reply56, 56, 0U, 1000)`** (reply buffer 56 >= request 56; timeout 1000 ticks; no unbounded `ipc_send_sync`); `ipc_recv_timeout` returns only message type (ramdiskd reply expected type 0; pass `expected_reply_type=0U`; `(uint32_t)rc==0` accepted, `rc==-1` timeout), so accept only in ramdisk wait (kernel VFS send claim excludes concurrent VFS RPC); validate `reply.result == RAMDISK_OK (0)`; map `RAMDISK_ERR_RANGE/-1 -> -EINVAL`, `NOGRANT/-2`/`NOMEM/-3`/`UNKNOWN/-4`/IPC timeout -> `-EIO`; no userspace sender-id check is possible (`ipc_recv_timeout` returns only message type); isolation relies on the single-in-flight VFSD claim + expected reply type 0 + reply-result validation + pending-inbox queueing of unexpected messages; cache superblock block0 + dir blocks1..10 (11×512 B static) per `(ramdiskd_pid,vfs_epoch)`; validate magic/version/entry flags; resolve root entries; extent read span <=32 blocks/12 KiB per window chunk; writes -> -EROFS; ramdiskd pid 0/stale/NOGRANT => RAMDISK unavailable fail-closed; tests malformed/stale reply, NOGRANT, peer hang/timeout/restart.
   - **PROCFS (`proc/proc_svc.cpp` retained renderer + kernel staging):** move `vfs/procfs.cpp` node table/render logic into `proc_svc.cpp` rewritten as Vnode-free bounded API (`procfs_render_path(path, buf, cap, out_len)`, `procfs_lookup/readdir` for tests); kernel `ipc/ipc.cpp` routing stages PROCFS render into `win_data()` for RESOLVE/STAT/READ as today (spec: renders stay in-kernel); VFSD validates existing prefix/digest rules; no Vnode/Vfs engine.
   - **Kernel route LOCAL read/write (ipc.cpp):** remove `stage_local_chunk`/`vfs_backend_io` calls; for INITRD/FAT32/RAMDISK/PIPE LOCAL opens call claim-serialized `VfsRpc READ/WRITE` with handle/offset/size <= `kVfsDataSize` (0x3000 control-window data bound; one chunk per RPC), copy via existing window helpers (`stage_bytes_in`/`fetch_bytes_out`), verify `reply.size <= want`; PROCFS uses retained `procfs_render_path` into local stage; TMPFS REMOTE ring unchanged; all failures typed -EIO/-ENOSYS; no kernel backend reads.
   - **Snapshot/restart reconciliation (only what S5-A needs):** VFSD epoch purge (`req.epoch != g_epoch`) and CAP_GET re-convey clear initrd index, FAT32 BPB/chain cache, ramdisk super/dir cache, open table/channels (existing); header vfs_epoch/peer pid/epoch changes clear peer caches; kernel `sdf_rebind(VFS_SRV)` re-composes row on rebind (extend bind retry path when block alias handle/phys changed); `pd_restart_block_srv` sequence `sdf_rebind(BLOCK_SRV)` → `block_srv::block_srv_on_restart(pid)` (clears bound block fields before next bind/header publish) → `vfs_client::bind()` (task context) re-conveys VFSD row caps/header with new block pid/gen/epoch (shared FRAME backing phys stays boot-lifetime so no dangling alias/UAF); every `vfs_srv_bind()` failure path clears bound state/control cell so route sees unbound and retries; VFSD CAP_GET re-convey/header validation detects the changed block peer/epoch, clears FAT32 BPB/chain cache and invalidates only FAT32 open handles (-EIO typed) while TMPFS channels stay live; `vfs_route` bound cache is refreshed by `vfs_srv_bind` (no VFS epoch bump; no snapshot_reset policy change); `pd_restart_vfs_srv` already rebinds VFS_SRV; `test_isolate` uses existing snapshot/restore hooks; S5-A adds no new snapshot_reset policy or wake ABI.
5. **A2c — delete vfs tree and migrate callers:**
   - Delete all 31 `src/kernel/vfs/**` files; use `errors::VfsError` from `ipc/vfs_types.hpp`; move procfs renderer rewritten Vnode-free into `proc/proc_svc.cpp` + `proc_svc.hpp`; retain `src/initrd/initrd.cpp` and boot_image.
   - `syscall_handlers_fs.cpp`: final special-fd/dev semantics, channel route only, remove all LocalNode/local_* branches; /dev special open parsing/authorization via broker+vfsd; sys_pipe fd special; chdir/getcwd cwd handle/path; O_CREAT via vfs_channel_client::open; default-OFF fail-closed typed error.
   - `syscall.cpp`, `syscall_handlers_process.cpp`, `syscall_handlers_posix_time.cpp`, `syscall_handlers_misc.cpp`, `syscall_handlers_sync.cpp`, `syscall_helpers.hpp`: remove local VFS calls/includes; vfs_types + fd special + clients; timerfd special; no local vnode.
   - `elf.cpp`, `elf_loader.cpp`, `elf_shared.cpp`, `proc_svc.cpp`: DEV_TTY special std fds; image reads via `initrd::find`+`boot_image::copy_initrd` for initrd and `vfs_channel_client` control read when VFS_SRV on; fail closed default-OFF; remove LocalNode; preserve VULN-H2 size/bounds and load semantics.
   - `kernel.cpp`: remove local_init/local_mount_*; boot initrd parser stays; VFSD owns namespace/mounts; remove boot driver probes.
   - `global_state`: remove Fat32Partition accessor/member; retarget/remove `global_fat32_range_checked` test.
   - `shell.cpp`: remove VFS local_write/Vnode redirect; use vfs_channel_client/fd special; cwd handle API; driver role list via pd_registry.
6. **A3 — tests and counts:**
   - Apply TEST STRATEGY disposition: migrate all compile-needed tests incl. `test_vfsd.cpp`/`test_vfsd_auth.cpp`, delete retired legacy engine/driver tests with per-contract replacements, add `test_vfsd_live.cpp` class `vfsd_live` (rewrite `test_vfs_srv.cpp` using S4 clients + userspace VFSD) covering each backend/peer/boundary case per matrix, `s5a_devfs_special_fd_semantics`, `s5a_pipe_channel_fd`, `s5a_procfs_render`, `kernel_footprint_no_vfs_driver_terminal` (parent r8 name; compile-time `__has_include`; host `tools/meson/tests/test_footprint_gate.py` supplementary), migrate `test_driver.cpp` retained SDF/serial/console rows.
   - Update `test_registry.cpp` groups/decls, `test_weak_stubs.cpp`, `src/meson.build` selftest lists, `tools/test-policy.tsv`, `tools/meson/list_tests.py`; derive `test_expected_counts.hpp` rows/aggregates from actual `--dump-counts` per arch/build (no hand guesses); retire rows only with replacement coverage named in test comments; no assertion weakening (live ring/drain and digest assertions preserved).
7. **A4 — docs + final verification:** update listed specs for S5-A closure/transitional defaults/retained homes/backend ABI/owner decisions; run commands below; post evidence on #476; do not close #476.

## TEST STRATEGY

### Disposition of the 62-entry scan (all compile in S5-A; retired entries carry named replacement)
- **Retire with per-contract replacement (no vague buckets):**
  - `test_vfs.cpp` (vfs_core → vfsd_live route/channel tests + servers_vfsd_auth), `test_tmpfs.cpp`, `test_tmpfs_invalid_mount.cpp`, `test_tmpfs_mount_unmount_failure.cpp` (vfs_tmpfs → vfsd_live TMPFS remote channel/mutation/guards), `test_vfs_tmpfs_corrupt.cpp` (→ vfsd_live/servers_vfsd_auth corrupt+overflow), `test_initrd_fs.cpp` (vfs_initrd_fs → vfsd_live INITRD parser/read/readdir + initrd_parser), `test_ramdisk_fs.cpp` (→ vfsd_live RAMDISK IPC/cache/extent + test_ramdisk), `test_vfs_srv.cpp` (vfs_srv_live → rewritten test_vfsd_live.cpp/vfsd_live), `test_block_device.cpp` (drivers_block → block_srv_live), `test_virtio.cpp` (drivers_virtio → network_core/block_srv_live PD paths), `test_virtio_blk_req.cpp` (→ block_srv_live), `test_ahci_deep.cpp` (→ block_srv_live/ahci_live), `test_dma.cpp` (drivers_dma → block_srv_live/network_core/console PD DMA; kernel DMA engine retired), `test_framebuffer.cpp` (ui_framebuffer → console_client capture/status + console PD live rows), legacy DriverRegistry/IOCD-hardware/hardware-driver rows in `test_driver.cpp` (retired; SDF/serial/console/SHM rows retained).
  - **`test_fat32.cpp` (40 tests) contract mapping (VFSD FAT32 read-only):** (a) MBR/BPB validation (`fat32_mbr_*`, `fat32_bpb_*`, 11 tests) → `vfsd_live_fat32_mbr_bpb_valid` + `vfsd_live_fat32_bpb_malformed_rejected` (bad signature/sector size/cluster size/reserved/fat_count/root_cluster/fat_size/total_sectors each negative); (b) FAT/chain (`fat32_fat_*` x4, `fat32_chain_traverse_*` x2, `fat32_read_file`, `fat32_chain_corrupt_loop`, `fat32_chain_corrupt_eof_missing`, 9 tests) → `vfsd_live_fat32_root_entries/short_name/file_size/cluster`, `vfsd_live_fat32_chain_single/multi/read_file`, `vfsd_live_fat32_chain_loop_rejected` (≤64-cluster bound), `vfsd_live_fat32_chain_eof_missing_rejected`, `vfsd_live_fat32_lba_out_of_range_rejected`; (c) directory metadata (`fat32_dir_*`, 9 tests) → `vfsd_live_fat32_dir_*` (root entries, 8.3 name, size, cluster, attr read-only/hidden/directory, LFN skipped, volume label); (d) subdir lookup → `vfsd_live_fat32_subdir_rejected` (VFSD root-only `-ENOTDIR`, documented feature narrowing); (e) mutators/writes (`fat32_write_*`, `fat32_clear_cluster`, `fat32_find_free_cluster`, `fat32_alloc_cluster`, `fat32_free_cluster_chain`, `fat32_name_to_short_name`, `fat32_add/remove_dir_entry`, `fat32_mkdir_roundtrip`, 10 tests) → **feature removal explicitly documented**: VFSD FAT32 is read-only (writes/mutators return `-EROFS`); replacement assertions `vfsd_live_fat32_write_rejected_erofs` for all mutator ops; owner approval for read-only FAT32 recorded with B1 (S4 vfs_route already EROFS for non-TMPFS); docs/specs/vfs-srv.md updated; counts from actual registrations.
  - **`test_vfs_fat32.cpp` (16 tests) mapping:** `vfs_fat32_mount/open_root/open_file/read_file/fstat/readdir/nonexistent_path` → `vfsd_live_fat32_*` equivalents; `vfs_fat32_subdir`/`mkdir`/`unlink`/`mkdir_then_readdir`/`rmdir_empty`/`rmdir_nonempty_fails`/`unlink_frees_clusters` (7 write/subdir tests) → explicit read-only/root-only negative assertions (`-EROFS`/`-ENOTDIR`) with documented feature narrowing; `vfs_fat32_stable_ino`/`vfs_fat32_identity_reject_drift` → VFSD RESOLVE/OPEN precondition tests `vfsd_live_toctou_identity_match` + `vfsd_live_toctou_identity_drift_eagain` (expected object/parent ino mismatch -> -EAGAIN; no Vnode identity).
  - **`test_vfs_procfs.cpp` (9 tests) mapping:** all nine preserved in `s5a_procfs_render`: `procfs_root_is_directory`, `procfs_readdir_static_entries`, `procfs_readdir_lists_task_pids`, `procfs_meminfo_content_format`, `procfs_pci_node_readable`, `procfs_self_stat_line`, `procfs_pid_dir_stat_and_close`, `procfs_unknown_nodes_rejected`, `procfs_dir_read_invalid` (renderer API Vnode-free; includes pci/pid/unknown/dir cases).
  - **`test_devfs.cpp` (10 tests) mapping:** `s5a_devfs_special_fd_semantics` preserves all: root stable directory/byte-op rejection/readdir enumeration/lookup device contracts via VFSD DEVFS metadata API (`vfs_client`/probe) plus special-fd open matrix for null sink, console write-only, tty raw/cooked nonblock, kbd read-only, random fill, init flush keyboard; no Vnode.
- **Migrate includes/APIs (keep assertions):** `test_procfs_ops.cpp` (procfs renderer API), `test_vfs_errors.cpp` (vfs_types error table), `test_random_vfs.cpp`, `test_random_vfs_write.cpp` (DEV_RANDOM special fd), `test_services_framework.cpp`, `test_shell_interaction.cpp`, `test_shell_commands.cpp`, `test_shell_redirect.cpp`, `test_textutils.cpp` (console_client capture + VFSD/fd fixtures), `test_driver.cpp` retained rows (driver_client/serial_client/console_client; no driver_pds alias), `test_cleanup.cpp` (pd_registry reset), `test_isolate.cpp` (pd_registry/vfs_client/iocd_client/block_client includes; replace removed reset hooks only; no S5-B policy), `test_infra.cpp`, `test_idle_monitor.cpp` (pd_registry role_pid(VFS_SRV)), `test_daemon_restart_crash.cpp`, `test_iocd.cpp` (iocd_client), `test_cross_boundary.cpp`, `test_microkernel_transition.cpp`, `test_health.cpp`, `test_task_watchdog.cpp` (procfs render API), `test_shm_mgr.cpp`, `test_shm_mgr_live.cpp` (driver_client/serial_client), `test_block_srv.cpp` (ipc/block_client.hpp), `test_fstab.cpp`, `test_tls.cpp`, `test_syscall.cpp`, `test_syscall_fuzz.cpp`, `test_checked_ptr_api.cpp`, `test_elf.cpp`, `test_elf_loader.cpp`, `test_elf_shared.cpp`, `test_process.cpp`, `test_resource_exhaustion.cpp`, `test_preemption_under_syscall.cpp`, `test_libc_stdio.cpp`, `test_libc_verify.cpp`, `test_cross_arch.cpp`, `test_pipe.cpp`, `test_pipe_blocking.cpp` (PIPE_CHANNEL special-fd API), `test_ring3_vehicle.hpp`, `test_kernel_top.cpp` (remove fat32 global-state row), `test_aarch64.cpp`, `test_riscv64.cpp`, `test_config_checks.cpp`.
  - **`test_vfsd.cpp` (servers_vfsd, 18 tests) migration:** includes `kernel/vfs/vfsd.hpp`, `kernel/vfs/vfs.hpp` → `ipc/vfs_types.hpp`, `ipc/vfs_client.hpp`, `ipc/vfs_channel_client.hpp`, `ipc/pd_registry.hpp`, `cap/fd_table.hpp`. **Wire split:** legacy authorization/op-100..113 cases keep exact `vfsd::Msg` (64 B: sender_id/type/arg0/arg1/path[32]) / `vfsd::Reply` (40 B) wire via a test-local raw helper `send_legacy_vfsd_msg(pid, vfsd::Msg, vfsd::Reply&)` implemented with kernel `IPC::send_sync` (sets `Message.type = msg.type` 100..113; VFSD dispatches legacy ABI before VfsRpc; reply type 0 payload `vfsd::Reply`); modern control/route/channel cases use 48 B `VfsRpc` via `vfs_client::rpc`/`vfs_channel_client`; `vfsd::get_vfsd_pid()` → `vfs_client::get_pid()`/`pd_registry::role_pid(PdRole::VFS_SRV)`; each migrated case comment names its wire (legacy Msg/Reply vs VfsRpc); the legacy helper path is exempt from `VfsControlHeader`/control-mapped checks (VFSD legacy dispatch occurs before VfsRpc parsing/header validation). VnodeOps/mount/init tests replaced by VFSD control/route/channel assertions; keep all auth/bypass/lifecycle assertions; counts from actual registrations.
  - **`test_vfsd_auth.cpp` (servers_vfsd_auth, 27 tests) migration:** includes `vfs.hpp`,`vfsd.hpp`,`fat32.hpp`,`fat32_fs.hpp`,`block_device.hpp` → `ipc/vfs_types.hpp`,`ipc/vfs_client.hpp`,`ipc/vfs_channel_client.hpp`,`cap/fd_table.hpp`. Legacy `vfsd::Msg/Reply` authorization/deny/bypass cases (op 100..113) use the same raw `send_legacy_vfsd_msg()` helper with `vfsd::Msg`/`Reply` from `ipc/vfs_types.hpp` (NOT `vfs_client::rpc`); `get_vfsd_pid` → `vfs_client::get_pid`/`pd_registry`; `vfs::mount_fat32`/VnodeOps/vnode_identity_match fixtures → VFSD FAT32 backend via pure client probe wrappers / initrd fixtures; TOCTOU identity drift tests → VFSD RESOLVE/OPEN expected object/parent ino preconditions (VfsRpc); preserve dup/pipe/fs-handler/auth/bypass assertions and replacement assertions for Vnode identity; state exact wire per test; legacy helper path exempt from VfsControlHeader/control-mapped checks; no file retired.
- **Fixture rule:** tests using `vfs::resolve/create/unlink/read` migrate to ON-override VFSD client/syscall fixtures or initrd/boot_image fixtures; default-OFF fixtures fail closed (no fake local fallback). No deleted-header include; no silent assertion skip (retired feature carries replacement coverage above; counts derived from actual registrations).

### New/replacement tests (stub-first per PROMPT-dev.md)
- `test_vfsd_live.cpp` (class `vfsd_live`, ON-only; uses S4 `vfs_client`/`vfs_channel_client` + re-homed pure client probe wrappers, no legacy headers/kernel backend staging): **per-backend coverage**:
  - bind/cap/header rounds: control/initrd/block-alias row order + CAP_GET mapping/re-convey; header absent/mismatch/bad magic/version/epoch; header published before first CAP_GET; block-alias CAP_GET before control map rejected; alias phys/pages mismatch rejected; `#if CONFIG_BLOCK_SRV` block-srv assertions: header block_srv_pid matches live block-srv task PID (assert header field == block_srv::get_block_srv_pid()) and gen matches TCB generation; degraded block-srv (backend NONE/sectors 0, alias present) bind succeeds + FAT32 fail-closed; `#if !CONFIG_BLOCK_SRV` block-off branch: row omits kind-4, header block fields zero/NONE, bind succeeds, FAT32 tests assert degraded fail-closed (-ENOSYS/-EROFS) not success; RAMDISK/INITRD caps mapping; CAP_GET re-convey unmaps stale VA;
  - `vfsd_live_initrd_*`: cpio parse over mapped chunks, read/stat/readdir/digest, trailer/oversize/bad-field/missing-chunk fail-closed;
  - `vfsd_live_fat32_*`: block-srv FRAME-window mapping (x86 ATA and off-x86 virtio when IOMMU gate; per-arch evidence), peer RPC/FAT32 BPB/root/chain read digest; malformed BPB/chain loop/EOF-missing/LBA out-of-range negative tests; degraded/no-block-backend fail-closed (off-x86 no-IOMMU leg explicit); write/mutator EROFS; block-srv restart/epoch fail-closed+rebind; block-window boundary digest unchanged outside data page;
  - `vfsd_live_ramdisk_*`: ramdiskd IPC chunk reads with `sender_pid=getpid()`, super+dir cache/extent read digest; NOGRANT/stale pid/malformed reply fail-closed;
  - `vfsd_live_tmpfs_*`: remote channel roundtrip/guards/close/revoke;
  - `vfsd_live_procfs_*`: kernel renderer + PD validation/digest for VFSD table `g_proc_files={"meminfo","stat"}` only (indices 0/1); pci/self/pid/unknown/dir-read cases are kernel-renderer tests in `s5a_procfs_render`, not VFSD digest cases;
  - `vfsd_live_pipe_*`: pipe roundtrip/bounded;
  - `vfsd_live_devfs_*`: metadata nodes; `vfsd_live_block_window_boundary` (co-located header/status/IRQ-stats bytes 0x1200..0x14FF and queue page 0x0000..0x0FFF digests unchanged before/after VFSD FAT32 ops);
  - peer/block tests: `vfsd_live_peer_absent_failfast`, `vfsd_live_peer_timeout_bounded` (suspended/no-op peer via test fixture; must return —EIO within 1000-tick bound; no hang), `vfsd_live_peer_restart_failclosed`, `vfsd_live_block_srv_restart_rebind`, `vfsd_live_peer_reply_type_high_bit` (real block-srv `MSG_TYPE_REPLY=0xF0000002` accepted via uint32 comparison, not `rc<0`), `vfsd_live_peer_unexpected_type_inbox`, `vfsd_live_peer_timeout_no_reply`, `vfsd_live_degraded_block_no_device_bind` (backend NONE/sectors 0 but alias+header valid -> bind succeeds, FAT32 fail-closed), `vfsd_live_block_backing_absent_bind` (shared phys/pages 0/no alias -> bind succeeds, FAT32 fail-closed), `vfsd_live_bind_failure_clears_bound_cache` (forced CAP_GET/BIND failure -> `vfs_srv_bound_or_rebind()` false; retry succeeds without epoch bump), `vfsd_live_block_bind_failure_header_zero` (block_srv_bind restart/failure publishes zero backend/sectors/phys). **All block-srv-specific assertions/cases in `test_vfsd_live.cpp` (including header pid/gen == `block_srv::get_block_srv_pid()` and `vfsd_live_peer_reply_type_high_bit`) are `#if CONFIG_BLOCK_SRV`-guarded; block-off build branch asserts header block fields zero/NONE, no kind-4 cap, bind succeeds, FAT32 `-EROFS`/`-ENOSYS`.** epoch/fault/restart/TOCTOU precondition cases (`vfsd_live_toctou_identity_match`, `..._drift_eagain`); replaces `vfs_srv_live` (no legacy proxy vfs_srv_open/read tests).
- `s5a_devfs_special_fd_semantics`: /dev/null/tty/console/kbd/random via FdKind special descriptors; tty raw/cooked client path, write capture, fstat/lseek/dup/fork; no Vnode.
- `s5a_pipe_channel_fd`: PIPE_CHANNEL read/write/blocking/close/fork preserving test_pipe/test_pipe_blocking behavior.
- `s5a_procfs_render`: Vnode-free procfs renderer covering all `test_vfs_procfs`/`test_procfs_ops` contracts (root dir, static readdir, pid listing, meminfo format, pci node, self stat, pid dir stat/close, unknown rejected, dir-read invalid) + health/watchdog paths; preserves assertions.
- **`kernel_footprint_no_vfs_driver_terminal`** (parent r8 required name retained; registered in `test_config_checks.cpp` under configuration_build; **supersedes planned `s5a_footprint_headers_absent`** — traceability recorded in test comment/docs): compile-time `__has_include` probes for every deleted header category + static asserts; host `tools/meson/tests/test_footprint_gate.py` (registered in `tests/meson.build` host_tests) provides zero-dir/manifest/negative-proof teeth; host test asserts relocation budget arithmetic and fits ceilings (baseline+delta), and rejects pointer-deref stores via `g_block_win_va` while allowing mapping assignments.
- `s5a_console_async_queue` / migrated console rows: async queue always on, capture + TX sequence + ring/PD drain assertions preserved.
- Required existing backend/arch classes alongside vfsd_live: `block_srv_live` (x86_64/aarch64/riscv64; FRAME-window CAP_GET/BIND/READ evidence on each arch; arch-specific live/degraded counts from actual registrations), `ahci_live` (x86_64 q35, debug-only per policy), `iommu_live` (x86_64 VT-d, debug-only per policy).

### Existing classes to run (fixed required runtime classes)
- Build-only all arches debug+release: default-OFF + ON-override compile/link + `CONFIG_VFS_SRV=1,CONFIG_BLOCK_SRV=0` all-arch debug compile/link + x86_64 debug runtime `vfsd_live` bind on that independent-knob builddir + footprint/style/sched-lock + host suite.
- Runtime gates ON-override builddirs:
  - x86_64 debug: `vfsd_live`, `servers_vfsd`, `servers_vfsd_auth`, `block_srv_live`, `servers_iocd`, `servers_daemon_restart`, `storage`, `drivers`, `ipc`, `capability`, `core_syscall`, `proc_elf`, `shell_interaction`, `shell_commands`, `shell_redirect`, `shell_textutils`, `ui`, `hal`, `logging_debug`, `core_memory`, `selftest`, `random`, `testrunner`, `ahci_live`, `iommu_live`.
  - aarch64/riscv64 debug: `vfsd_live`, `servers_vfsd`, `servers_vfsd_auth`, `block_srv_live`, `ipc`, `drivers`, `storage`, `arch_aarch64`/`arch_riscv64`, `configuration_build`, arch selftest subset.
  - ON release: policy-gated required subset including `vfsd_live`, `servers_vfsd`, `servers_vfsd_auth`, `block_srv_live`, `ipc`, `capability`, `storage`, `drivers`, `shell_interaction`, `selftest`, per `tools/test-policy.tsv`; default-OFF release compile/link only in S5-A (default flips S5-B/C).

## EXACT VERIFICATION COMMANDS (fresh builddirs; none exist today)

```bash
# Host gates (all arches/builddirs run these via build.sh)
python3 tools/validate_style.py --quiet
python3 tools/sched_lock_scan.py --root . --gate --baseline audits/sched-lock-baseline-722.txt
python3 tools/meson/check_footprint.py --root . --manifest tools/meson/footprint-manifest.txt

# Zero-dir / no-inl/no-inc / exact count / stale-tooling checks
test ! -d src/kernel/vfs && test ! -d src/kernel/driver && test ! -d src/kernel/term \
  && test ! -d src/kernel/console && test ! -d src/services/terminal
test "$(find src/kernel -type f \( -name '*.inl' -o -name '*.inc' \) -not -path 'src/kernel/test/*' | wc -l)" -eq 0
test "$(find src/kernel -type f -name '*.cpp' -not -path 'src/kernel/test/*' -not -path 'src/kernel/arch/*' | wc -l)" -eq 153
! grep -rnE 'term-srv-parity\.c\.elf|vfs-srv\.c\.elf|vfs-srv-parity\.c\.elf|block-pd\.c\.elf|fb-pd\.c\.elf|term-srv-parity\.(sh|exp)|term-srv-fault-mon\.sh|vfs-srv-parity\.sh|src/services/terminal|src/kernel/(vfs|driver|term|console)/' \
  tools packaging scripts src/services/shell.cpp

# Default-OFF compile/link matrix: all 3 arches x debug/release
for arch in x86_64 aarch64 riscv64; do
  for bt in debug release; do
    meson setup build/meson-$arch-$bt-off-s5a --cross-file cross/$arch-elf.txt -Darch=$arch -Dbuildtype=$bt
    tools/meson/build.sh build/meson-$arch-$bt-off-s5a
  done
done

# ON-override compile/link + runtime matrix: all 3 arches x debug/release (defaults unchanged)
ON_COMMON="-DCONFIG_VFS_SRV=1,-DCONFIG_BLOCK_SRV=1,-DCONFIG_CAP_MAX_FRAME_MAPS=64,-DCONFIG_SHM_MGR_MAX_RINGS=64,-DCONFIG_USER_THREAD_STACK_BASE=0x6C000000,-DCONFIG_DRIVER_PD_SERIAL=1,-DCONFIG_DRIVER_PD_RTC=1,-DCONFIG_DRIVER_PD_FB=1,-DCONFIG_DRIVER_PD_NET=1,-DCONFIG_SERIAL_TX_SHM=1"
ON_X86="$ON_COMMON,-DCONFIG_DRIVER_PD_KBD=1"
for arch in x86_64 aarch64 riscv64; do
  defs=$ON_COMMON; [ "$arch" = x86_64 ] && defs=$ON_X86
  for bt in debug release; do
    meson setup build/meson-$arch-$bt-on-s5a --cross-file cross/$arch-elf.txt -Darch=$arch -Dbuildtype=$bt "-Dconfig_defs=$defs"
    tools/meson/build.sh build/meson-$arch-$bt-on-s5a
  done
done

# Independent-knob leg: VFS_SRV=1 + BLOCK_SRV=0 compile/link (all arches debug; no block backing/alias; header block fields zero/NONE)
for arch in x86_64 aarch64 riscv64; do
  meson setup build/meson-$arch-debug-vfson-blockoff-s5a --cross-file cross/$arch-elf.txt -Darch=$arch -Dbuildtype=debug \
    "-Dconfig_defs=-DCONFIG_VFS_SRV=1,-DCONFIG_CAP_MAX_FRAME_MAPS=64,-DCONFIG_SHM_MGR_MAX_RINGS=64,-DCONFIG_USER_THREAD_STACK_BASE=0x6C000000"
  tools/meson/build.sh build/meson-$arch-debug-vfson-blockoff-s5a
done
# Runtime bind proof on independent-knob leg (VFSD binds without block alias; FAT32 fail-closed)
python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class vfsd_live \
  --builddir build/meson-x86_64-debug-vfson-blockoff-s5a

# Host suite including negative footprint gate test (run once on a configured builddir; build.sh also runs gate)
meson test -C build/meson-x86_64-debug-on-s5a --suite host

# Mandatory runtime classes: x86_64 debug ON (all fixed required classes)
for cls in vfsd_live servers_vfsd servers_vfsd_auth block_srv_live servers_iocd \
  servers_daemon_restart storage drivers ipc capability core_syscall proc_elf \
  shell_interaction shell_commands shell_redirect shell_textutils ui hal \
  logging_debug core_memory selftest random testrunner ahci_live iommu_live; do
  python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class "$cls" \
    --builddir build/meson-x86_64-debug-on-s5a
done
# off-x86 debug ON required: vfsd_live, servers_vfsd, servers_vfsd_auth, block_srv_live, ipc, drivers, storage, arch_aarch64/arch_riscv64, configuration_build, selftest
for arch in aarch64 riscv64; do
  for cls in vfsd_live servers_vfsd servers_vfsd_auth block_srv_live ipc drivers storage arch_$arch configuration_build; do
    python3 tools/meson/qemu_test.py --arch $arch --build debug --class "$cls" \
      --builddir build/meson-$arch-debug-on-s5a
  done
done
# ON release required subset per test-policy.tsv (run with --builddir build/meson-<arch>-release-on-s5a; e.g. vfsd_live/block_srv_live/ipc/selftest)
for arch in x86_64 aarch64 riscv64; do
  for cls in vfsd_live servers_vfsd servers_vfsd_auth block_srv_live ipc capability storage drivers shell_interaction selftest; do
    # Filter only classes whose tools/test-policy.tsv scope is UNSUPPORTED for this arch/build; every scheduled class must PASS (no || true).
    python3 tools/meson/qemu_test.py --arch $arch --build release --class "$cls" \
      --builddir build/meson-$arch-release-on-s5a
  done
done
# Counts from actual registrations (update test_expected_counts.hpp; no hand guesses)
python3 tools/meson/qemu_test.py --arch x86_64 --build debug --builddir build/meson-x86_64-debug-on-s5a --dump-counts
# Default-OFF runtime matrix is compile/link only in S5-A; full default 2x3 runtime gate lands with S5-B/C flips
```

## SIL 3 / SAFETY RISKS

- [S1] **VFSD LOCAL backend regression / hidden kernel engine**: deleting vfs/** while VFSD still relies on kernel-staged INITRD/FAT32/RAMDISK/PROCFS breaks VFSD reads or forces backend smuggling — mitigation: owner-approved A2b VFSD ownership with exact ABI/bounds above; all-source line ceiling + symbol denylist gate; no .inl/.inc; verify vfsd_live per-backend digests + block_srv_live/ahci_live/iommu_live + independent-knob VFS_SRV=1/BLOCK_SRV=0 bind.
- [S1] **VFSD peer RPC/window concurrency or stale mapping**: block-srv shared window alias stale after restart, wrong peer epoch, unbounded peer wait, or VFSD reentrant IPC — mitigation: boot-lifetime FRAME backing (no free/UAF), header published under claim before every send (including CAP_GET pre-publish from SDF phys), VFSD acquire fence + header magic/version/epoch/peer/phys/pages validation, CAP_GET re-convey unmaps stale VA, bounded `vfsd_peer_rpc` (1000-tick `ipc_recv_timeout` + bounded pending inbox), single in-flight peer RPC; tests cover peer absent/timeout/hang, block restart/epoch, header mismatch/missing, block-window boundary.
- [S1] **Special-fd behavior regression** (devfs/tty/null/console/kbd/random/pipe removal): lost raw/cooked tty, no-data EAGAIN, random, dup/fork/close semantics — mitigation: explicit FdKind semantics in fd_table/cap.cpp mirroring devfs.cpp behavior; s5a_devfs_special_fd_semantics/s5a_pipe_channel_fd + syscall class; ResourceTracker delta 0.
- [S1] **Console output/verdict regression** when Terminal/Framebuffer/urc deleted: lost panic/emergency/shell output or verdict stall — mitigation: keep #718 lock-free ring + raw UART/debugcon emergency; make capture/async queue unconditional; OFF display degraded to serial only; run logging_debug/selftest/shell classes; no blocking/bind from panic/ISR.
- [S2] **Lock-order / IRQ-guard violation** relocating vfs_route/vfs_chan/driver_client/block_srv bodies — mitigation: preserve exact locking contract (pd_registry Leaf only; claim-serialized route; no locks across IPC/PMM/find_task/reschedule); sched-lock/style gates; no wake changes; audit.
- [S2] **Default-OFF runtime regression** (VFS_SRV/BLOCK_SRV remain 0): default build loses local VFS/display; runtime tests fail if run — mitigation: owner-approved B2 matrix (default compile/link; ON override runtime); S5-B/C default flip plan; no release gate on default runtime in S5-A.
- [S2] **Test weakening / count masking**: deleting tests without replacement or hand-adjusted counts — mitigation: replacement coverage per test, counts from --dump-counts actual registrations, no assertion weakening, shell/console/VFS tests assert real client/ring/digest paths.
- [S2] **Footprint gate evasion**: moving legacy code into headers/inl/other TUs or pinning manifest after the fact — mitigation: count all production source extensions, reject .inl and absorbed legacy symbol signatures outside allowlist, pin manifest + total line ceiling; host negative test proves teeth.
- [S2] **Off-x86 block backend degraded / backing allocation failure**: aarch64/riscv64 no IOMMU => block-srv device caps zero but `BLOCK_SHARED` FRAME cap/header/alias remain valid (VFSD binds; only FAT32 live bit 0/fail-closed); backing allocation failure => no alias, header shared phys/pages 0, absence accepted, VFSD still binds; mitigation: explicit degraded expectations in `vfsd_live_degraded_block_no_device_bind`, `vfsd_live_block_backing_absent_bind`, `block_srv_live` per arch; RAMDISK/INITRD/PROCFS/TMPFS/PIPE/DEVFS remain full.
- [S3] **Docs drift**: specs stale on VFSD-local staging/Terminal default/TERM_SRV/block ABI — update listed specs in A4; no default flip claims; record transitional matrix/owner decisions.

## OPEN QUESTIONS

- None (owner decisions recorded: B1 option a approved; B2 defaults OFF + ON-override matrix approved; B3 S4-client relocation approved). Implementation blockers remain only if audit/review finds a missing tracked ABI mirror or a test-class gate violation.

---

# REVISION r6 — post-code-audit rework (2026-12-23)

Input: code audit `audits/report-20261223T164014Z-476-S5-A-code.md` (REJECTED).
This revision amends r5 only where the audit found S2/S3 deviations; all r5
contracts not amended below remain in force.

## RETRIEVAL ARTIFACTS (r6 addendum)

- `graphify query "virtio_find_device_topology fw_cfg display_topology boot_sdf discovery VFSD tests"` — 445 nodes; USED: confirmed `fw_cfg.hpp`/`virtio.hpp` declarations and `boot_sdf.cpp` as the only callers of the discovery finder; scheduler/test-isolate neighborhoods reviewed for history rows.
- Vault `jarvis`, `obsidian_search_vault("footprint")` — matches `audits/plan-476.md:13,60,108,114,129,132,142,150`; USED: parent r8 footprint/minimality contract (`audits/plan-476.md`), no newer S5-A overlay. (Narrow `"476 S5-A"` query returned 0 matches.)
- Tree reads at HEAD `b43f9ff48`: `src/kernel/task/boot_sdf.cpp`, `src/kernel/arch/hal/fw_cfg.hpp`, `src/kernel/arch/virtio.hpp`, `src/kernel/arch/pci.cpp`, `src/meson.build` (arch base .cpp auto-glob), `tools/meson/check_footprint.py`, `tools/meson/tests/test_footprint_gate.py`, `userspace/vfsd.c`, `userspace/serial-pd.c`, `src/kernel/ipc/ipc.cpp`, `src/kernel/log/console_tx.cpp`, `src/kernel/test/test_vfsd_live.cpp`, `src/kernel/test/test_registry.cpp`, `src/kernel/test/test_expected_counts.hpp`, `src/kernel/test/test_shell_interaction.cpp`, `src/kernel/test/test_isolate.cpp`.

## R6-1 — Retained boot discovery home and honest gate

- New production file `src/kernel/arch/boot_discovery.cpp` (arch base dir,
  auto-globbed by `src/meson.build` for every arch): move ONLY the boot
  discovery code currently embedded in `src/kernel/task/boot_sdf.cpp`:
  - `arch::virtio_find_device_topology` / `arch::virtio_find_device`
    (x86 PCI capability scan; off-x86 DTB + MMIO slot probe) — identical
    discovery semantics used by display topology and BLOCK_SRV/NET SDF rows.
  - `kernel::fwcfg::fw_cfg_probe` / `fw_cfg_find_file` (read-only fw_cfg
    signature + file-directory discovery for `etc/ramfb` only).
- **Drop `fw_cfg_dma_write` entirely from the kernel**: no kernel caller
  exists after `driver/fw_cfg.cpp` deletion; the console PD owns device
  programming/DMA (`userspace/console.c`). Remove its declaration from
  `src/kernel/arch/hal/fw_cfg.hpp` and restore the honest unprefixed names
  (`fw_cfg_virt`, `fw_cfg_be16/32/64`, `fw_cfg_probe`, `fw_cfg_find_file`);
  no `fwcfg_*` identity evasion.
- `boot_sdf.cpp` keeps only `display_topology::capture()` / rows / SDF compose
  and calls the discovery functions; its line count drops back below its
  existing 1,793 ceiling (cap unchanged, no budget increase used).
- Footprint gate (`tools/meson/check_footprint.py`):
  - manifest gains one file entry `src/kernel/arch/boot_discovery.cpp`
    (baseline 0, approved delta 350, ceiling 350); counts become
    `POST_DELETION_FILES = 501`; `ALLOWANCE_LINES = 9350`;
    `TOTAL_CEILING = 155081`; `EXPECTED_DELTAS` adds the discovery file 350
    (pinned named delta); canonical production `.cpp` remains 155 (arch
    files excluded).
  - `LEGACY_IDENTITIES` keeps `fw_cfg_` and adds explicit
    `fw_cfg_dma_` + `virtio_map_mmio` bans (no device programming/DMA in
    kernel); adds a single-file scope `RETAINED_DISCOVERY_HOME =
    "src/kernel/arch/boot_discovery.cpp"` whose sole allowed legacy
    identifiers are the four `fw_cfg_*` discovery symbols above. The gate
    rejects legacy identities anywhere else and rejects any
    `fw_cfg_dma_`/`virtio_map_mmio` occurrence in the discovery file.
  - `tools/meson/tests/test_footprint_gate.py`: extend synthetic tests to
    prove `fw_cfg_probe` outside `boot_discovery.cpp` is rejected,
    `fw_cfg_dma_write`/`virtio_map_mmio` inside it are rejected, and update
    the relocation-budget arithmetic assertions to the r6 numbers.
- Docs: `docs/specs/console-pd.md`, `docs/specs/microkernel-transition.md`
  reference the retained discovery home `arch/boot_discovery.cpp` (no
  driver/DMA in kernel); docs/specs/configuration.md restore
  `CONFIG_DRIVER_PD_MAX_CAPS` future S5 value to 16 (r5 default unchanged).

## R6-2 — Revert unapproved production behavior changes

- `userspace/serial-pd.c`: revert the MCR loopback RX-skip early return
  (driver-PD poll behavior excluded from S5-A). Shell/console TX-path
  assertions are fixed in tests (R6-3), not in the serial PD.
- `userspace/vfsd.c`: revert the legacy `VFS_LEGACY_OPEN`/`VFS_LEGACY_STAT`
  bare `/tmp/<leaf>` policy widening (restore r5/main behavior: only
  known `/dev` nodes + fixed dirs); revert `VFS_OP_UNLINK` empty-directory
  removal (restore `-EISDIR` for UNLINK on dir; RMDIR keeps directory
  semantics); revert `VFS_OP_READ` directory-read acceptance (restore
  `-EISDIR`). Migrated tests are corrected accordingly (use RMDIR for
  directory removal; no test depends on widened legacy policy).
- No production behavior change outside the approved r5 plan + R6-1.

## R6-3 — Test strategy rework (per-contract, no duplicates, real assertions)

- **Retire duplicate class aliases** (no class re-registers another class's
  set): remove from `test_registry.cpp` and `test_expected_counts.hpp`:
  `vfs_core`, `vfs_tmpfs`, `vfs_fat32`, `vfs_fat32_integration`,
  `vfs_initrd_fs`, `vfs_tmpfs_corrupt`, `ramdisk_fs`, `drivers_block`,
  `drivers_virtio`, `drivers_dma`, `drivers_virtio_blk_req`,
  `drivers_ahci_deep`. Replacement coverage: VFSD contracts in
  `vfsd_live` + `servers_vfsd`/`servers_vfsd_auth`; block/controller
  contracts in `block_srv_live`, `ahci_live`, `iommu_live`, `network_core`;
  retire declarations/registration rows with named replacement comments.
  `storage` and `drivers` aggregates are recomposed from surviving distinct
  groups only (no duplicated `register_*` calls). Expected counts for every
  affected class/aggregate are regenerated from actual `--dump-counts`
  per arch/build (including `ahci_live` 3, `vfs_devfs`, `ui_framebuffer`,
  `configuration_build`, `storage`, `drivers`, `ui`).
- **`test_vfsd_live.cpp` named per-contract matrix** (all registered; no
  unregistered test functions left):
  - bind/header/peer/block: `vfsd_live_peer_absent_failfast`,
    `vfsd_live_peer_timeout_bounded` (bounded <=1000-tick deadline),
    `vfsd_live_peer_restart_failclosed`, `vfsd_live_block_srv_restart_rebind`,
    `vfsd_live_peer_reply_type_high_bit` (real block-srv reply accepted),
    `vfsd_live_peer_unexpected_type_inbox`,
    `vfsd_live_peer_timeout_no_reply`,
    `vfsd_live_degraded_block_no_device_bind`,
    `vfsd_live_block_backing_absent_bind`,
    `vfsd_live_bind_failure_clears_bound_cache`,
    `vfsd_live_block_bind_failure_header_zero`,
    `vfsd_live_block_window_boundary` (digest header/status/IRQ-stats
    0x1200..0x14FF + queue page 0x0000..0x0FFF unchanged across FAT32 ops).
  - FAT32 negative/positive:
    `vfsd_live_fat32_mbr_bpb_valid`,
    `vfsd_live_fat32_bpb_malformed_rejected`,
    `vfsd_live_fat32_chain_loop_rejected`,
    `vfsd_live_fat32_chain_eof_missing_rejected`,
    `vfsd_live_fat32_lba_out_of_range_rejected`,
    `vfsd_live_fat32_write_rejected_erofs`,
    `vfsd_live_fat32_subdir_rejected`. Implementation: negative sectors
    are injected by save/overwrite/restore of the specific disk sector
    through the existing live `block_srv_write_sector` (saving original
    bytes, restoring before asserting) + VFSD epoch/rebind cache purge;
    no production seam or disk format change.
  - INITRD negative/positive:
    `vfsd_live_initrd_open_stat`,
    `vfsd_live_initrd_trailer_missing_rejected`,
    `vfsd_live_initrd_oversize_rejected`,
    `vfsd_live_initrd_bad_field_rejected`,
    `vfsd_live_initrd_missing_chunk_rejected`. Malformed bytes are injected
    test-side into the mapped initrd chunk (saved/restored) + epoch purge;
    missing-chunk case uses the block-off/no-initrd-chunk expectation.
  - RAMDISK: `vfsd_live_ramdisk_failclosed` (NOGRANT/stale/no-grant
    fail-closed), `vfsd_live_ramdisk_stale_pid_failclosed`,
    `vfsd_live_ramdisk_malformed_reply_rejected` (peer state via
    test-controlled kernel-side header/peer identity or fault injection;
    restore in teardown).
  - PROCFS: register `vfsd_live_procfs_meminfo_format`; `g_proc_files`
    stat probe matches kernel renderer (`/proc/meminfo`; resolve the stale
    `/proc/stat` comment by testing the real renderer path and removing
    the known-defect comment; add real `/proc/stat` lookup if renderer
    lacks it or assert its documented status).
  - Register every defined test in exactly one owner group (`vfsd_live` or
    `s5a_procfs_render`/`s5a_devfs`), no dead test definitions.
- **Devfs 10-test contract matrix** (`s5a_devfs_special_fd_semantics` split
  into named tests, registered under `vfs_devfs` with distinct counts):
  root stable directory/byte-op rejection/readdir enumeration/lookup device
  contracts via VFSD DEVFS metadata API + special-fd open matrix for null
  sink, console write-only, tty raw/cooked/nonblock, kbd read-only, random
  fill, init flush keyboard; no Vnode.
- **Shell TX-path assertions restored** (`test_shell_interaction.cpp` x86
  path): every former COM1 loopback test again exercises the live TX path
  by holding the serial TX ring (`serial_client::tx_test_hold(true)`),
  writing through `console_client`/`Shell::execute`, asserting
  `serial_client::tx_sequence()` advance (or raw wire fallback count) and
  decoding the live ring elements/digest when the ring is bound, then
  releasing hold. Capture assertions remain as the additional observation
  channel, not the only assertion. Fix duplicated `"BEFORE"` write/indent
  noise in `shell_heap_delete` while restoring assertions.
- **Counts** regenerated from `--dump-counts` on every leg; no hand
  guesses; expected-count comments list replacement mapping.

## R6-4 — Verification matrix and history-row correction (scope decision)

Owner scope decision recorded on #476 (comment 8000363504) and #750: the
driver-PD 1-tick poller starvation of prio-15 work (`shell_*`, `ui`,
`ipc`, `capability`, `core_syscall`, `proc_elf`, `testrunner`, daemon
restart/loader-heavy classes) is out of S5-A and tracked in #750 S5-B/C.
Therefore S5-A's runtime gate is revised to:

- **Build/link (required, all arches)**: default-OFF debug+release for
  x86_64/aarch64/riscv64; ON-override debug+release all arches;
  `VFS_SRV=1,BLOCK_SRV=0` debug all arches; footprint/style/sched-lock/host
  suite on all configured builddirs.
- **Runtime ON-override x86_64 debug (required)**: `vfsd_live`,
  `servers_vfsd`, `servers_vfsd_auth`, `block_srv_live`, `servers_iocd`,
  `storage`, `drivers`, `hal`, `logging_debug`, `random`,
  `configuration_build`, `vfs_procfs`, `vfs_devfs`, `ui_framebuffer`,
  `ahci_live`, `iommu_live`, plus `vfsd_live` on the VFS_SRV=1/BLOCK_SRV=0
  builddir. Every scheduled class must PASS (no `|| true`); per-class logs
  attached on #476. Any class that still hits a #750 starvation hang is
  removed from the S5-A runtime list only via documented root-cause in
  #476/#750 and is not claimed as S5-A evidence.
- **Deferred to #750 (not claimed as S5-A evidence)**: ON-override loader/
  shell/ui/ipc/capability/core/proc_elf/testrunner runtime classes,
  off-x86 ON runtime classes, and ON release runtime matrix. Cross-arch
  compile/link remains required above.
- **History rows**: remove the 2026-12-23 FAILED/TIMEOUT rows produced by
  the out-of-scope blocked runs (ipc, capability, core_syscall, testrunner,
  servers_daemon_restart, shell_commands, ui, storage, servers_vfsd_auth,
  drivers, vfs_procfs, vfsd_live failed intermediates) after root-cause
  documentation; re-run required classes after final code and append
  green rows only. No failed/TIMEOUT/NO_SUMMARY row from S5-A work remains
  in `src/kernel/test/*-testhistory.txt`. Investigation notes for each
  removed row are posted on #476 (root cause: driver-PD poller starvation
  #750, or fixed test/expected-count issue in this revision).

## R6-5 — Remaining S3 corrections

- `test_isolate.cpp` IOPB baseline re-grant loop records baseline grants
  via `arch::iopb_ledger_add()` (or documents them non-revocable) and
  clears/reinitializes TCB `iopb_slot_` on snapshot reset; no production
  iopb API change.
- `test_config_checks.cpp` comment aligned with the 8-header `__has_include`
  probe + host gate split.
- Docs s3: `docs/specs/term-srv.md` matches `#error` on explicit
  `CONFIG_TERM_SRV`; `configuration.md` MAX_CAPS restored to 16; PROCFS
  stale `/proc/stat` comment removed/replaced by tested behavior.

---

# REVISION r7 — plan-audit r6 corrections

Addresses `audits/report-20261223T183045Z-476-S5-A-plan-r6.md` S2 findings
(both corrections are already present in commit `b43f9ff48`; r7 records
them as approved plan scope + adds the named tests/assertions).

## R7-1 — Control-header publication at `send_service_wake` (audit S2 #4)

- Mechanism (already in `src/kernel/ipc/ipc.cpp` `send_service_wake`):
  acquire the VFS claim via `vfs_srv::claim_acquire(busy)` around
  `vfs_route::vfs_srv_publish_header()` + `IPC::send(..., NONBLOCK)` and
  release on every exit (`vfs_srv::claim_release()`), including the
  publish-failure path. Claim busy => bounded fail-closed: count
  `wake_send_failures` + `pending_wakes`, set `pending_wake_needed=1`,
  return false (caller retries later; no unbounded wait, no lock across
  send without claim).
- `docs/specs/vfs-srv.md` updated to state the actual mechanism (claim
  acquired around publish+send in `send_service_wake`; busy => bounded
  fail-closed; header publication serialized with all VFS direct sends).
- Named test: `vfsd_live_chan_concurrent_header_publication` in
  `test_vfsd_live.cpp` — two concurrent tasks drive REMOTE TMPFS channel
  I/O/wake while claimed VFS RPC publication runs; asserts all ops
  succeed with typed results and zero malformed/revoked replies (header
  integrity under concurrent publication).

## R7-2 — Flag-parity gate scoping (audit S2 #5)

- File approved in AFFECTED FILES: `tools/meson/tests/test_flag_parity.py`.
  Rule restored to scoped exemption: load the builddir's explicit
  `config_defs` from `meson-private/cmd_line.txt`; an extra `-DCONFIG_*`
  flag is accepted ONLY when it is one of the declared `config_defs`
  tokens. Any undeclared CONFIG flag (normal or ON builddir) still fails.
  Normal builddirs have empty config_defs => strict parity unchanged.
- Host-test assertion: add a self-check in `test_flag_parity.py` (or
  dedicated host test) that `extra_flags` accepts a declared token and
  rejects an undeclared `-DCONFIG_*` token and a non-CONFIG extra flag;
  print PASS so `host/test_flag_parity` proves teeth on every run.

## R7-3 — S3 clarifications from r6 audit

- Footprint allowlist exact entries in `check_footprint.py`:
  `RETAINED_DISCOVERY = {"src/kernel/arch/boot_discovery.cpp"}` with
  allowed symbols `fw_cfg_probe`, `fw_cfg_find_file`, `fw_cfg_virt`,
  `fw_cfg_be16`, `fw_cfg_be32`, `fw_cfg_be64` (plus declarations in
  `arch/hal/fw_cfg.hpp` excluded from the identity ban only for those
  exact function names — gate/comment enumerates them; `fw_cfg_dma_` and
  `virtio_map_mmio` always banned). Host synthetic tests match this list.
- `nexios_config.h` adds an explicit `#error` when `CONFIG_TERM_SRV` is
  defined (already in b43f9ff48), matching `docs/specs/term-srv.md`.
