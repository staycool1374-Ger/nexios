# vfs-srv — VFS Server PD Contract (issue #47, strangler step-b3)

Userspace VFS server behind `CONFIG_VFS_SRV` (default 1, #750 S5-C). Step-a scope
(PD task + SDF row + Kconfig OFF shim + loopback/parity + fault drill)
is superseded by step-b3: live backend serving for all seven backends
(INITRD/FAT32/TMPFS/DEVFS/PIPE/RAMDISK/PROCFS). No flip: authorize
stays kernel-side (`syscall_handlers_fs.cpp`, `vfs.cpp`, `vfsd.c`
untouched); the kernel VFS path stays authoritative, the PD shadows it.

## Wire

48 B `VfsRpc` (`kernel/vfs/vfs_srv.hpp`, mirrors `TimerRpc`): op/flags/
rsvd/epoch/owner id+gen/ino/offset/size/status-op/status. Ops 0..8 are
the frozen step-a ABI (BIND, backend probes, INJECT_CORRUPT drill).
Step-b3 adds 9..19: CAP_GET, OPEN, CLOSE, READ, WRITE, STAT, READDIR,
CREATE, UNLINK, BACKEND_STATUS, INJECT_BACKEND_FAULT.

CAP_GET/BIND mirror the block-srv shape with a 48 B packing difference:
kind rides `flags`, the encoded row handle rides `size`, phys/size go
in `ino`/`offset`, the row index in `status_op`. BIND goes last
(`offset` = row cap count); the PD answers the backend mask in `size`
(one bit per backend, INITRD=0 .. PROCFS=6).

OPEN returns a PD-owned handle packed as `backend << 56 | base`. For
image-backed backends the low 56 bits are `(locator24 << 32 | size32)`
— the raw image locator (cpio byte offset / FAT start cluster /
ramdisk start block / proc file index) plus the file size, which the
kernel uses to clamp reads (EOF shape). Locators stay under 2^24
(16 MiB images; b3 test images are ~2 MiB — larger images fail closed
at OPEN with `-EINVAL`). TMPFS/PIPE handles are table slots into the
PD-owned stores (generation-tagged; stale handles fail typed, never
silently succeed).

## Split of duties

The kernel stages RAW backend bytes into the shared 4-page window
(`kVfsRegionPages`, data at `kVfsDataOffset`, name slot at
`kVfsNameOffset`, stats at `kVfsStatsOffset`); the PD parses and owns
namespace, handles and policy:
- INITRD: kernel builds a compact cpio index (name/data_off/size/mode,
  ≤128 entries) once per epoch into .bss and stages it per op; the PD
  resolves paths and packs image offsets.
- FAT32: kernel stages BPB + root-dir cluster; the PD parses geometry +
  dirents and packs (start_cluster, size); data reads are kernel-walked
  chains the PD length-checks.
- RAMDISK: kernel stages super + full dir region; the PD parses extents
  and packs (start_block, size); data reads are kernel-staged spans.
- TMPFS/PIPE: PD-owned bounded stores (12×64 KiB TMPFS files, 4×1 KiB rings);
  no staging, behavioral parity only.
- DEVFS: static metadata table; data ops are `-ENOSYS` (device authority
  stays kernel-side — D3).
- PROCFS: kernel renders via its own VnodeOps into the window; the PD
  validates format + digest (D6 validator, never renders).

Per-op staging (not bind-time): the 2.3 MiB initrd image cannot fit a
16 KiB window. The cpio index is cached kernel-side per epoch; the
PD keeps no cross-op image state except its open-handle table (cleared
on epoch bump). Single RPC per op; the kernel clamps reads to
`min(size, file_size - offset)` so short final chunks terminate the
digest loop deterministically.

## Lifecycle

PID cell + epoch + tombstone ring (same shape as timer-srv):
`on_restart` stores the PID and bumps the epoch; the server purges
its open-handle table on epoch change. Replies validate (server,
epoch, owner id+gen); mismatch is dropped, never consumed. A dead PD
is restarted by the supervisor; the next op rebinds (CAP_GET re-maps
the fresh window — the PD always unmaps + remaps on convey, never
trusts a stale VA; a null window fails closed with `-ENOSYS`, never
faults). `sdf_policy_only` still holds: the VFS_SRV row carries only a
memory DMA_REGION window (no MMIO/IRQ/DMA-device caps); the compose
gate rejects device kinds for policy roles.

## Bounded wait

`IPC::send_sync_bounded` with `kRpcGuardTicks` (5000). Expiry returns
`-EAGAIN`; never a silent success, never a held block. Single in-flight
claim per proxy (fail-fast `-EAGAIN`, no spin across reschedule).

## Pre-flip status

`src/kernel/vfs/` stays compiled (no removal); `vfs_srv_live`
14/14/14 on x86_64/aarch64/riscv64 ON builds
(`vfs_srv_bind_backends`, `vfs_srv_cap_rounds`, initrd stat/read,
tmpfs roundtrip/guards, devfs nodes, pipe roundtrip/bounded, fat32
geometry/read, ramdisk extent, procfs digest, fault/epoch/restart),
host FNV-1a digests match per backend. OFF (default) keeps the
in-kernel paths: `storage` 167/167 ×3 arches. `test_vfs_srv.cpp` and
its registry wiring land via the testbed lane (D8a); only the kernel
proxy + PD + docs ship on main.

## #517 Option C contract (r9 — supersedes the #47 shadow-only notes)

**Compile-time configuration / ON guard.** #517 pinned the wire channel
count at 4 on both sides; #476 S4 supersedes it with
`CONFIG_VFS_MAX_CHANNELS=16` (`kVfsMaxChannels` kernel,
`VFS_MAX_CHANNELS` vfsd.c/PD). `CONFIG_VFS_SRV=1` guards the S4
mapping budget: `13 + 2*CONFIG_VFS_MAX_CHANNELS (45) <=
CONFIG_CAP_MAX_FRAME_MAPS <= 64` (13 static maps: serial TX/RX 2, kbd
input 1, console text/status/4 scanout 6, VFSD control + up to 3 initrd
chunks 4; plus 2 maps per per-open channel = 32; 19 spare) and requires
the SHM VA window end `CONFIG_USER_SHM_VA_BASE + CONFIG_CAP_MAX_FRAME_MAPS *
CONFIG_USER_SHM_REGION_SIZE` to be `<= CONFIG_USER_THREAD_STACK_BASE`
(S4 target: `0x62000000 + 64*0x200000 = 0x6A000000 <= 0x6C000000`).
`task.cpp`'s SHM/thread-stack disjointness `static_assert` derives the
end from the constants instead of hardcoding `0x63000000`. ON gate
recipe (comma form in `config_defs`):

```
meson setup build/meson-<arch>-vfssrv --cross-file cross/<arch>-elf.txt \
  -Darch=<arch> \
  "-Dconfig_defs=-DCONFIG_VFS_SRV=1,-DCONFIG_CAP_MAX_FRAME_MAPS=16"
```

OFF emits zero new symbols/tables/fields: `FileDescription` (now in
`cap/fd_table.hpp`, aliased by the retained legacy vfs header until S5)
keeps its 32 B layout; `open_id` exists only under `CONFIG_VFS_SRV`.
The S4 target-budget ON gate recipe is:

```
meson setup build/meson-<arch>-s4 --cross-file cross/<arch>-elf.txt \
  -Darch=<arch> \
  "-Dconfig_defs=-DCONFIG_VFS_SRV=1,-DCONFIG_BLOCK_SRV=1,-DCONFIG_CAP_MAX_FRAME_MAPS=64,-DCONFIG_SHM_MGR_MAX_RINGS=64,-DCONFIG_USER_THREAD_STACK_BASE=0x6C000000"
```

**Wire ABI (both sides static-asserted).** `VfsRpc` stays 48 B
(op@0, flags@1, rsvd@2, epoch@4, owner_id@8, owner_gen@12, ino@16,
offset@24, size@32, status_op@40, status@42, rsvd2@44). Ops 0..19 are
the #47 ABI; #517 appends `MKDIR=20`, `RMDIR=21`, `CHANNEL_BIND=22`,
`CHANNEL_SERVICE=23`, `RESOLVE=24`, and the test-only seam
`TEST_WINDOW_DROP=25` (clears the PD's `g_win_va` to emulate a fresh-PD
window; window-gated ops reply `-ENOSYS`, the next CAP_GET remaps).
Flags are op-scoped:
`kVfsRpcFlagDegraded=0x01`, `kVfsFlagOpenCreate=0x40` (OPEN only),
`kVfsFlagNoReply=0x80` (CLOSE/CHANNEL_SERVICE only). CAP_GET
`flags=CapKind` 0..6 and never suppresses a reply; PD suppression is
exactly `(op==CLOSE || op==CHANNEL_SERVICE) && (flags&0x80)`.
`rep.status_op` echoes `req.status_op` only for CAP_GET (row index) and
`req.op` for every other reply (OPEN request `status_op=0` ⇒ reply 10;
CHANNEL_BIND request 0 ⇒ reply 22); CHANNEL_SERVICE never replies.
Wire errno table (negated int16): ENOENT=2, EIO=5, EAGAIN=11,
EACCES=13, EBUSY=16, EEXIST=17, ENOTDIR=20, EISDIR=21, EINVAL=22,
ENFILE=23, ENOSPC=28, EROFS=30, ENAMETOOLONG=36, ENOSYS=38,
ENOTEMPTY=39; the PD mirrors `VFS_EBUSY/VFS_ENFILE/VFS_EROFS`.

- `OPEN` request: `offset=backend, size=O_flags, flags|=OpenCreate,
  ino=expected_parent_ino(u32;0 none), rsvd2=expected_object_ino(u32;0
  create/absent), status_op=0`; mode fixed 0644. Reply: `ino=handle,
  rsvd2=object_ino(u32), offset=size, size=perms, flags=backend`,
  `status_op=req.op=10`.
- `STAT`: reply `offset=size, size=perms, rsvd2=ino, flags=backend`,
  `status_op=req.op=14`; request `ino` carries the expected ino (0 none).
- `CREATE/MKDIR/UNLINK/RMDIR`: `offset=backend, size=mode(create/mkdir),
  ino=expected_object_ino(u32;0 legacy), rsvd2=expected_parent_ino(u32;0
  legacy)`; reply `ino=new/removed, rsvd2=observed parent`; mismatch is
  `-EAGAIN`; `status_op=req.op`.
- `READDIR`: `offset=backend, ino=next`, reply name in the data region,
  `ino=next`, `size=0` entry / `1` end, `status_op=req.op=15`.
- `RESOLVE`: path in the name slot; reply `ino=object_ino(u32),
  rsvd2=parent_ino(u32), offset=size, size=mode|type, flags=backend`.
- `CHANNEL_BIND(22)`: `flags=slot(<4), status_op=0, rsvd=0, ino=phys,
  offset=0x4000, size=encoded FrameCap handle, epoch, rsvd2=chan_gen`;
  reply echoes `flags, ino, offset, size, rsvd, rsvd2(chan_gen)` with
  `status_op==req.op==22` and status 0; kernel validates every echo.
- `CHANNEL_SERVICE(23)`: `flags=0x80, ino=slot, offset=chan_gen,
  size=seq, owner_id=wake-target task id, owner_gen=wake-target task
  generation`; no reply; **never touches the staging window**; the PD
  drains posted channel requests in order and calls
  `ipc_notify(owner_id, wake_tag)`; an empty wake is a no-op and never
  revokes. Kernel `sys_notify` routes the magic wake tag through
  `vfs_chan_notify_pulse(caller, target_id, value)`.
- Legacy proxy ops (BIND/CAP_GET/A..READ/WRITE/BACKEND_STATUS/INJECT)
  keep the #47 shapes; `vfs_srv_rpc` validates epoch/owner/op and the
  per-op `status_op` table.

**Per-open channels.** Four slots: `FREE → MINTING → MINTED → BINDING
→ BINDING_RPC → OPEN → CLOSING|REVOKED → RECLAIMING → FREE`.
`VfsChannelHeader` (64 B @0x200): magic `0x56464348414E4E31`@0,
version 1@8, epoch@12, `pd_handle`@16 (OPEN reply PD object handle,
written by the kernel before publication/CHANNEL_BIND), `file_size`@24,
mode@32, backend@36 (TMPFS only), state@37 (kernel-only: 0 FREE, 1 OPEN,
2 REVOKED, 3 CLOSING), rsvd0@38, `chan_gen`@40, `seq_next`@44,
`pd_ack`@48 (PD diagnostic, ignored), rsvd1@52, pad 64. `VfsChanReq`
32 B (seq@0, op@1=READ/2=WRITE, flags@5=0, rsvd@6, offset@8, len@16,
rsvd2@20, rsvd3@24) and `VfsChanCpl` 32 B (seq@0, status@4 i16,
flags@6=0, len@8, rsvd@12, file_size@16, rsvd2@24; no op field).
The 4-page frame layout: `SharedRingHeader` req@0x000 (256 B),
`SharedRingHeader` cpl@0x100 (256 B), `VfsChannelHeader`@0x200 (64 B),
data@0x1000 (4096), req ring elements (128×32)@0x2000, cpl elements
(128×32)@0x3000. Both rings are `shm_ring_init(hdr,2,32)` with a
nonzero `shm_ring_set_epoch`. Wake tag 64-bit: bits 63..48 magic
`0xA5C3`, 47..44 slot, 43..12 seq, 11..0 chan_gen low 12 bits.
`kVfsChanWaitTicks=1000`.

REMOTE (TMPFS existing+O_CREAT) only: `PMM::alloc_user_contiguous(4)`
(0 ⇒ `-ENOSPC`), all 4 pages `PMM::is_user_page` (else free all 4 ⇒
`-EIO`), zero 0x4000, init headers/rings, `FrameCap::create(phys,4,true)`
(null ⇒ free all 4), then CSpace pin + `CNode::install(Frame,
READ|WRITE)` via the PD `CHANNEL_BIND`; bind failure/revoke/epoch/PD
mismatch removes the cap (`remove_if` gen-checked) and revokes/releases
the FrameCap exactly once (op pins defer reclaim). LOCAL
(INITRD/FAT32/RAMDISK/PROCFS) uses the kernel-private 4 KiB stage
(`g_local_stage[slot]`) with no cap/bind; writes/mutators on LOCAL are
`-EROFS`. DEVFS `/dev`, ioctl, chdir, anonymous `sys_pipe`, PIPE
proxy arena and timerfd/stdio stay kernel-local.

Locking: leaf `IrqSpinLockGuard` only around copy/validate/transition
of `g_open_desc_lock`, `g_chan_lock`, `g_close_lock` (never nested,
never across CNode install/remove_if, IPC send, Notify, PMM/VMM,
FrameCap create/release/revoke, TimerWheel or ResourceTracker). A short
lock-free `arch::IrqGuard` pins the PD CSpace (`find_task` + magic/
generation + `get_cspace` + `CNode::acquire`); it is released before
any CNode call. REMOTE publish writes data+request, assigns seq/
unacked under the channel lock, release-stores the ring head, and only
then sends `IPC::send(NONBLOCK)` outside all locks/IrqGuard; send
failure counts `wake_send_failures` and arms `pending_wake_needed`
(flush retries). Completion is seq-first: stale older cpl consumed and
`stale_cpl_discards++`, malformed/future cpl revokes the channel
(`-EIO`). Wait-exit paths cancel the bounded receive timer outside
locks, clear the waiter tuple, dequeue-if-queued, restore `RUNNING` and
`remaining_ticks = period_ticks`. Rejected wake pulses only increment
`forged_pulses_dropped`.

**Route / authorization.** Paths are canonicalized (cwd normalization,
≤ 63 B else `-ENAMETOOLONG`); prefix map `/dev` → kernel-local,
`/proc` → PROCFS, `/tmp` → TMPFS (REMOTE), `/mnt/ramdisk` → RAMDISK,
`/mnt` → FAT32, `/` (default) → INITRD (LOCAL). Control RPCs are
claim-serialized (`vfs_srv_claim_or_busy` fail-fast `-EAGAIN`, one
staging window + one bounded RPC, released on every exit). Each route
op does PD `RESOLVE` → unchanged kernel broker/vfsd authorization
anchored on the PD-reported ino → exact ino/precondition equality +
reply verification (TOCTOU). `open+O_CREAT` resolves/authorizes the
parent (`VFS_OPEN_CREATE`), sends `OPEN` with OpenCreate preconditions
and rolls back the PD handle via a task-context CLOSE on failure.
`mkdir/unlink/rmdir` are TMPFS-only; virtual mount roots reject
`-EEXIST` on mkdir and `-EBUSY` on rmdir/unlink.  The legacy authorization
ABI (`VfsdMsg` 100..113) grants `VFS_OPEN`/`STAT`/`UNLINK`/`RMDIR` only for
known `/dev` nodes or paths that resolve to an existing TMPFS entry (PD
existence check, never policy-widening by bare leaf), plus the pre-existing
virtual directory roots for `STAT`/`CHDIR`, and `VFS_OPEN_CREATE`/`MKDIR`
only for a bare non-dot leaf directly under `/tmp`; all other paths are
denied. Each PD
`OpenDescription` has an exclusive `io_busy` token (concurrent ops
fail-fast `-EAGAIN`); reads/writes move ≤ 4096 B chunks (≤ 1 MiB /
256-chunk cap, short/EOF rules). `close` reclaims the channel slot
(single owner) and sends async `CLOSE` with `NO_REPLY` (task context)
or enqueues into the 32-entry pending-close ring (teardown, no IPC);
`vfs_srv_drain_pending_close()` runs under the claim at the entry of
every controlled wrapper (resolve/open_meta/stat_meta/mkdir/rmdir/
unlink_meta/readdir_meta/create/channel_bind/close_async_task and the
legacy proxy wrappers), popping ≤ 2 entries with explicit
re-enqueue/drop accounting (`close_drops`, `close_drain_sends`).

**Pool / task death / snapshot.** ON-only `OpenDescription` pool
`g_open_descs[CONFIG_MAX_FDS*4]` (128 max, static `.bss`, no
heap/MemPool; `-ENFILE` when full). `FileDescription::open_id` sits at
offset 28 (in the existing padding; 1-based `pool_index+1`; 0 =
none/reserved; PD-kind id 0 fails closed). fork/thread clone and
dup/dup2 share via `fd_share` (refcount bump); close/exit/teardown use
`fd_release` (last reference closes; teardown passes `allow_ipc=false`).
Task death clears only that task's op/waiter state
(`vfs_chan_task_died` + `vfs_route_task_died`, outside locks; sibling
refs keep an OPEN slot). PD death/restart (`vfs_srv_on_pd_death`,
`vfs_srv_on_restart`) revokes channels and wakes waiters with `-EIO`.
Snapshot isolation: `vfs_srv_snapshot_reset()` zeroes the pool
(`vfs_route_snapshot_reset`), reclaims slots via live identity-matched
pinned CNode `remove_if` (dead/mismatch skips CNode and only revokes/
releases the FrameCap), re-inits each Notify, clears the close
ring/cache/counters/seams; identity `(pid, gen, epoch)` is captured/
restored beside vfsd/iocd/watchdogd PIDs and bound epoch is cleared.
Epoch bumps use a CAS loop skipping 0. `vfs_srv_alive()` and
`vfs_srv_rpc()` validate the recorded PD generation.

**PD window gate.** Before any handler dereference, ops
`10..17, 20, 21, 22, 24` with `g_win_va == 0` reply `-ENOSYS`;
`CHANNEL_SERVICE(23)` is excluded and never touches the staging
window.

**Counters.** `VfsRouteStats`/`VfsChanStats` (per-namespace, reset
helpers, `vfs_chan_live_count()`, `open_desc_live_count()`,
`vfs_srv_route_stats()`) expose `opens/stats/readdirs/mkdirs/rmdirs/
unlinks/reads/writes/lseeks/fstats/closes/dup_shares/auth_calls/
vfs_rpcs/channel_waits/notifies/block_calls/claim_busy/close_drops/
close_drain_sends` and `minted/binds/revoked/reclaimed/task_died/
wait_timeouts/wake_sends/wake_send_failures/pending_wakes/service_calls/
notify_pulses/stale_cpl_discards/forged_pulses_dropped/malformed_cpl/
future_cpl/snapshot_resets/pd_deaths/rpc_claim_busy`. Wire points:
`vfs_rpcs` per `vfs_srv_rpc`; `channel_waits` per channel wait;
`notifies` per accepted wake pulse; `block_calls` per user-path vfsd
authorize IPC; `reclaimed` per slot reclaim (remote `finish_reclaim` /
LOCAL release); `rollbacks` per open/PD-handle rollback;
`pending_wakes` per failed/suppressed service wake. The overhead gate
resets after open and asserts zero vfs/channel/wake/notify/auth on
kernel-task LOCAL read, zero VFS RPC on REMOTE TMPFS read/write,
`service==ops`, `notify==ops`, and `auth_calls==ops` separately on the
user path.

**QE fault seams (issue #517 follow-up).** `vfs_chan_test_stall_service`:
suppress PD wake delivery while reporting success (caller waits to
`-EIO` timeout; `pending_wake_needed` forces flush on the next op).
`vfs_chan_test_inject_send_failure(n)`: fail the next `n` wake sends
(`-EAGAIN`, `wake_send_failures++`). `vfs_chan_test_inject_stale_cpl`:
post a synthetic stale completion (`seq = req_seq - 1`) into the cpl
ring (`stale_cpl_discards++`, then real cpl completes).
`vfs_chan_test_waiter_present`: poll a registered channel waiter.
`vfs_srv_test_drop_pd_window`: `TEST_WINDOW_DROP` span; all seams reset
by `vfs_chan_snapshot_reset`. PD page-table spine for
`CONFIG_USER_SHM_VA_BASE` (VFS_SRV and ramdiskd PDs) is pre-created at
bring-up (outside test-active windows) before the first test snapshot so
per-test window/channel maps never grow PD page tables inside a
ResourceTracker window.

**QE contract (#517, testbed lane):** add `vfs_chan_live` 7/7/7,
`vfs_route_live` 5/5/5, `vfs_chan_fault` 8/8/8, `vfs_chan_epoch`
2/2/2; keep `vfs_srv_live` 14/14/14; test-isolate save/restore of
identity + pre-MemPool `vfs_srv_snapshot_reset()`. ON gate per arch
runs those five classes with the 16-map recipe; OFF runs the full 2×3
matrix. The legacy #47 contract above remains the base wire/backends
description; this section supersedes its shadow-only/no-routing
limitations.

## #476 S4 VFSD closure (landed code; default flipped ON by #750 S5-C)

S4 landed the contract below as code on all three arches (default and
target-budget override builds compile): `userspace/vfsd.c` is the
authoritative VFSD (namespace/backends/procfs/open/policy, 16 per-open
channels, bounded 48 B `VfsRpc`, close/revoke/epoch restart, control cap
index 0 + initrd chunk caps index 1..3 each ≤2 MiB, legacy `VfsdMsg`
authorization ABI 100..113 answered in-PD for the compatibility
window), and `userspace/block-srv.c` is the sole block owner.  The
`VFS_SRV` TaskDef/row is the single `"vfsd"` entry (`bin/vfsd.c.elf`,
hooks `pd_set_vfs_srv`/`pd_pid_vfs_srv`, role `VFS_SRV`); the legacy
`"vfs-srv"` alias row and `drv-block` are removed from the table.  The
SDF row carries `TAG_VFS_CONTROL` (4 pages) + `TAG_VFS_INITRD_CHUNK`
chunks (`CONFIG_VFS_INITRD_MAX_BYTES=0x600000`,
`CONFIG_VFS_INITRD_MAX_CHUNKS=3`; kernel copies via HHDM at compose
from `_binary_initrd_cpio_start/_end`; oversize fails closed).
`cap/fd_table.hpp` (impl `cap/cap.cpp`) owns `FdKind` (`CHANNEL`,
`PIPE_CHANNEL`, `DEV_NULL/TTY/CONSOLE/KBD/RANDOM`, `TIMERFD`), channel
cap/gen/epoch/owner/offset/refcount and local lseek/fstat/fcntl/dup/fork;
`cap/cwd.hpp` owns the packed cwd handle/epoch + cached path (legacy
vnode in a side table until S5); `ipc/vfs_types.hpp` publishes
`VfsStat`, `Dirent`, `OpenChannelDesc`, `VfsRpc`, channel wire layout and
VFSD errors; `ipc/vfs_client.hpp` and `ipc/vfs_channel_client.hpp` own
the bind/TaskDef/fault hooks and per-open channel/route client (impl
retained in legacy `vfs/vfs.cpp` until S5; callers include only the new
headers); `elf/boot_image.hpp` (impl `elf_loader.cpp`) owns the
uniform initrd linker-symbol access; `time/timerfd.hpp` (impl
`posix_time.cpp`) owns timerfd fd-kind semantics (no vnode); `vfsd.hpp/.cpp`
is a thin PID accessor forwarding to `pd_registry::role_pid(VFS_SRV)`
(S5 deletes it).  `tools/vfsd-parity.sh` invokes `vfsd_live`;
`tools/vfs-srv-parity.sh` is a compatibility stub; packaging no longer
stages legacy `vfs-srv`/`vfs-srv-parity`/`block-pd` ELFs.  S4 QE gate
flips are applied by #750 S5-C: defaults `CONFIG_CAP_MAX_FRAME_MAPS 64`,
`CONFIG_SHM_MGR_MAX_RINGS 64`, `CONFIG_USER_THREAD_STACK_BASE 0x6C000000`,
`CONFIG_VFS_SRV`/`CONFIG_BLOCK_SRV` 1 (explicit overrides retained), plus
the legacy test migrations and `vfsd_live`/`block_srv_live` rows.

## #476 S0 VFSD closure contract (historical planning note; superseded by S4)

Approved `audits/plan-476.md` (r8): after #517 lands/green, S4 repurposes the
`VFS_SRV` SDF row/TaskDef to `userspace/vfsd.c` while keeping the daemon entry
name `"vfsd"` (one `"vfsd"` entry; hooks `pd_set_vfs_srv`/`pd_pid_vfs_srv`), retains
a thin `vfsd.hpp/.cpp` compatibility accessor forwarding to `pd_registry`'s VFS_SRV
PID cell until S5, and migrates `test_iocd`/`test_daemon_restart_crash`/`test_infra`/
`test_idle_monitor`/`test_isolate`/`src/lib/test.cpp` before the S4 gate. VFSD owns
namespace/backends/procfs/open/policy; kernel `cap/fd_table` owns fd→channel caps,
special kinds (PIPE_CHANNEL, DEV_*, TIMERFD) and local lseek/fstat/fcntl/dup/fork.
S4 flips mapping budget (64 FrameUserMap slots, 64 SHM rings, 128 foreign slots,
SHM VA 0x62000000..0x6A000000, thread base 0x6C000000, 16 channels, chunked initrd
caps ≤3×2 MiB via `_binary_initrd_cpio_start/_end`) with test migrations in the same
slice; `vfs_srv_live` is replaced by `vfsd_live`, legacy `userspace/vfs-srv.c`/
`vfs-srv-parity.c`/parity tooling are merged/retired, and S5 deletes kernel `vfs/`.
S0 changed no knob at the time; #750 S5-C later flipped `CONFIG_VFS_SRV=1`.
Per-open channel/revoke ABI (S4): `ipc/vfs_types.hpp` publishes `VfsStat`,
`Dirent`, `OpenChannelDesc`, and `VfsRpc`; `ipc/vfs_channel_client.hpp`
carries the bounded 48 B `VfsRpc` control plus per-open SPSC map/read/write/
fstat/close/fault channels; read/write after map are zero-VFSD-RPC; close/
revoke is asynchronous and epoch change invalidates channel caps and wakes
clients with typed errors. Special-fd homes live in `cap/fd_table.hpp`:
`CHANNEL`, `PIPE_CHANNEL`, `DEV_NULL/TTY/CONSOLE/KBD/RANDOM`, `TIMERFD` with
local lseek/fstat/fcntl/dup/fork; stdio/shell use clients; `/dev` uses
devfs/console/tty/kbd special fds/clients; `timerfd` lives in
`time/timerfd.hpp`/`posix_time.cpp`. Initrd: `CONFIG_VFS_INITRD_MAX_BYTES`
0x600000 (`CONFIG_VFS_INITRD_MAX_CHUNKS=3`), kernel copies via HHDM at compose
from `_binary_initrd_cpio_start/_end`; current initrd 2,733,056/3,073,536/
3,045,376 B ⇒ 2 chunks.

## #476 S5-A VFSD LOCAL backend ownership (landed; defaults OFF)

VFSD (`userspace/vfsd.c`) owns LOCAL backend data reads: INITRD cpio-newc
parser over mapped `VFS_INITRD_CHUNK` chunks (bounded 128 entries/64 B name/
6 MiB/3 chunks), read-only FAT32 over block-srv `BlockRpc` FRAME shared-window
reads (root-only, bounded BPB/chain, `-EROFS` writes, `-ENOTDIR` subdirs),
RAMDISK over chunked ramdiskd IPC with bounded `vfsd_peer_rpc` (1000-tick
timeout + 8x64 B pending inbox), PROCFS header/prefix validation against the
kernel renderer, TMPFS/PIPE/DEVFS metadata unchanged.  The kernel stages only
names/bytes in the VFS control window and serializes header publication:
every direct VFS send site (including `send_service_wake` in the remote
channel wake path, which acquires the VFS claim around
`publish_control_header()` + `IPC::send(NONBLOCK)` and fails closed when the
claim is busy) publishes the 64 B `VfsControlHeader` under the claim before
send; the header is validated after every receive (acquire fence).  `VfsBackend::FAT32` is read-only and
root-only in S5-A (documented feature narrowing); block-srv/ramdiskd peer
absence, stale epoch, malformed reply and header mismatch fail closed with
typed errors.  Client probe wrappers live in `ipc/vfs_client.hpp`; legacy
`src/kernel/vfs/**` is deleted.  S5-A kept defaults OFF; #750 S5-C flipped
`CONFIG_VFS_SRV=1` (override `-DCONFIG_VFS_SRV=0` remains for legacy legs).
`vfs_srv_live` is replaced by `vfsd_live`.
