# PLAN: #517 follow-up — VFS Option C QE blockers (test seams, counters, TMPFS multi-chunk, PMM leak triage)

## CONTEXT / EVIDENCE
- QE comment 2026-12-21T20:50Z on issue #517 (`de22579ef`, testbed): ON counts 14/7/5/8/2 PASS on all three arches, but dev changes needed for:
  1. no seams in `vfs_chan.cpp`/`vfs_route.cpp` to stall/inject late/dropped completion, hold a waiter during revoke, inject IPC send failure, hold `op_refs` during revoke (strict forms of `vfs_chan_fault_wait_timeout_and_late_cpl_discard`, `_revoke_wakes_waiter_eio`, `_wake_failure_flush_retry`, `_revoke_vs_active_op_deferred_reuse`, waiter half of `_killed_waiter_slot_reuse`, fresh-PD `g_win_va==0` half of `vfs_chan_epoch_restart_rebind_identity_restore`);
  2. `VfsRouteStats::vfs_rpcs/channel_waits/notifies/block_calls` and `VfsChanStats::reclaimed` never incremented (overhead gate `service==ops`, `notify==ops`, zero-RPC cannot be asserted; prior code audit r2 S3);
  3. PD TMPFS store one 4 KiB file, so a >4096 B multi-chunk REMOTE transfer cannot be exercised;
  4. `[RESOURCE]` PMM leak WARN on every VFS test: +1 page per `vfs_srv_bind` and +1 per REMOTE channel bind/reclaim (Cap/FD/descriptor counts balance).
  5. Note: nested `vfs_route_auth_nested_vfsd_and_devfs_kernel_local` user-path `auth_calls==ops` needs a user task (kernel tasks bypass vfsd_authorize by design) — QE test fixture note; no kernel change.
  6. Note: REMOTE read loop lacked local EOF short-circuit (LOCAL had it) -> zero-length ring op on EOF; fixed for parity.
- Developer triage of PMM leaks (GDB break on `PMM::alloc_user_page` during `vfs_srv_bind` / ramdisk test):
  - `vfs_srv_bind` CAP_GET makes the PD `SYS_FRAME_MAP` its staging window at FrameUserMap slot VA `0x62000000`; the first map allocates PD user page-table pages via `VMM::get_table` (`PMM::alloc_user_page`) inside the test window, which snapshot-isolation PMM rewind marks free after each test, re-triggering allocation each test (+1).
  - REMOTE channel bind maps the channel FrameCap into the PD at a distinct 2 MiB slot VA -> same +1 page-table page.
  - Ramdisk test's first use of `/mnt/ramdisk` makes ramdiskd lazily map a 2 MiB storage segment -> +1 page-table page in ramdiskd's PD.
  - Fix: pre-create the user page-table spine for `[CONFIG_USER_SHM_VA_BASE, + CONFIG_CAP_MAX_FRAME_MAPS*CONFIG_USER_SHM_REGION_SIZE)` at PD bring-up (VFS_SRV in boot/restart hooks; ramdiskd in `grant_storage` before the test snapshot), reusing existing VMM arch walk helpers. Baseline snapshot then already includes those tables; per-test maps allocate no PMM pages.
- Retrieval artifacts: `graphify query "vfs per-open channel fault seams PD stall send failure stale completion window drop PMM leak page tables"` (BFS-2, 1650 nodes) — used VMM/PMM/snapshot_restore/Vnode/syscall relationships; vault search `vfs-srv per-open Option C revoke cascade` had 0 hits earlier (in-tree specs authoritative).

## AFFECTED FILES
- `src/kernel/vfs/vfs_chan.hpp` / `vfs_chan.cpp` — QE seam state/functions; `vfs_chan_note_rpc_claim_busy`; wire `reclaimed` (finish_reclaim + LOCAL release), `pending_wakes` (failed/suppressed wake), `channel_waits` (wait_for_cpl), `notifies` (accepted notify_pulse), `snapshot_resets`; `deferred_reclaims` increment on PD-death revoke while `op_refs != 0`.
- `src/kernel/vfs/vfs_route.hpp` / `vfs_route.cpp` — `vfs_route_note_rpc/channel_wait/notify/block_call/rollback` counters; REMOTE read local EOF short-circuit; rollback counter calls.
- `src/kernel/vfs/vfs_srv.hpp` / `vfs_srv.cpp` — `VfsSrvOp::TEST_WINDOW_DROP = 25`; `vfs_srv_test_drop_pd_window()` seam (claim-serialized RPC); `vfs_rpcs` note in `vfs_srv_rpc`; `rpc_claim_busy` note on claim contention; `rollbacks` in `rollback_close_handle`.
- `src/kernel/syscall/syscall_handlers_fs.cpp` — `block_calls` note before user-path vfsd authorize `IPC::send_sync` (both path and fd-op paths).
- `src/kernel/memory/vmm.hpp` / `vmm_map.cpp` — `VMM::preallocate_user_window(pml4, base_va, region_count, region_size)` creates/link user leaf-table spine only (no leaf maps) using arch `vmm_arch_walk_indices`/`levels` + `get_table(create=true,user_alloc=true)`.
- `src/kernel/task/taskdefs.cpp` — call `preallocate_user_window` for VFS_SRV PD at initial boot composition (after `sdf_compose`) and in `pd_restart_vfs_srv`.
- `src/kernel/ramdisk/ramdiskd.cpp` — preallocate same window spine for ramdiskd PD in `grant_storage` (under `#if CONFIG_VFS_SRV`, before test snapshot).
- `userspace/vfs-srv.c` — `VFS_TMPFS_SIZE` 4096 -> 16384 (4 ring chunks; 16 KiB max file); mirror `VFS_OP_TEST_WINDOW_DROP=25` handler sets `g_win_va=0`/`g_win_phys=0`, replies 0 (excluded from window gate).
- `docs/specs/vfs-srv.md` — 16 KiB TMPFS store, op 25 seam, counter wiring points, seam contract.
- No QE test file edits in this lane (testbed owns tests); temporary wt517 validation patches were reverted before final ON run.

## INVARIANTS & CONCURRENCY BOUNDARIES
- Seams are test-only deterministic controls; state is plain atomics reset by `vfs_chan_init` and `vfs_chan_snapshot_reset`; no production path checks seams unless explicitly injected (zero cost when unset). `vfs_chan_test_inject_stale_cpl` validates slot/state/gen/ring headers and posts one 32 B completion at the producer head with release fence; never under `g_chan_lock` during ring write (lock only for slot capture).
- Stall seam `send_service_wake` returns true without IPC and sets `pending_wake_needed` (caller waits until `kWaitTicks` -> `-EIO`; next op flush sends the delayed wake); send-failure seam decrements count atomically, increments `wake_send_failures`/`pending_wakes`, returns false (`-EAGAIN`, request stays published).
- `TEST_WINDOW_DROP` is one control RPC under existing `g_claim`; PD clears only `g_win_va/g_win_phys`; window-gated ops (`10..17,20,21,22,24`) reply `-ENOSYS`; `CHANNEL_SERVICE` excluded and never touches window; next CAP_GET/`vfs_srv_bind` remaps.
- `preallocate_user_window` allocates only page-table pages (no leaf PTE), uses `PMM::alloc_user_page` via existing get_table; runs at boot/daemon bring-up before test snapshot (VFS_SRV boot compose + restart hook; ramdiskd grant_storage called from init_task_main before run_registered/snapshot_create). Idempotent: `get_table` sees existing allocated child tables and returns them.
- No new lock rank; counter increments are relaxed atomics; no allocation under locks; no scheduler lock interplay.
- TMPFS 16 KiB store retains `req.offset+len <= VFS_TMPFS_SIZE` bounds; kernel 4 KiB chunk loop now exercises >4096 B transfers; local EOF short-circuit returns 0 without ring op (matches LOCAL).

## STEP-BY-STEP CHANGES
1. `vfs_chan.{hpp,cpp}`: seam API + state + reset; `deferred_reclaims` on revoke-active-op; counter wiring (`reclaimed`, `pending_wakes`, `channel_waits`, `notifies`, `snapshot_resets`, `rpc_claim_busy`).
2. `vfs_route.{hpp,cpp}`: note helpers + call sites; REMOTE EOF short-circuit; rollback counter.
3. `vfs_srv.{hpp,cpp}` + `userspace/vfs-srv.c`: op 25 test seam + handler; note wiring.
4. `syscall_handlers_fs.cpp`: block_calls note.
5. `vmm.{hpp}`/`vmm_map.cpp`: `preallocate_user_window`.
6. `taskdefs.cpp` (boot compose + restart hook) and `ramdiskd.cpp` (`grant_storage`) preallocate call for VFS_SRV/ramdiskd PD.
7. Docs update.
8. Validation: style Errors 0, sched-lock gate 0 new; ON x86_64 testbed classes `vfs_srv_live` 14/14, `vfs_chan_live` 7/7, `vfs_route_live` 5/5, `vfs_chan_fault` 8/8, `vfs_chan_epoch` 2/2 with zero `[RESOURCE]` PMM/leak warnings; temp seam drills PASS (stall timeout + stale discard, send-failure flush, revoke-wakes-waiter EIO, window-drop ENOSYS/rebind); OFF x86 + ON x86/aarch64/riscv64 builds green; audit APPROVED.

## TEST STRATEGY
- Existing QE ON classes validate live/route/fault/epoch paths; temporary seam drills in scratch worktree validated new seams end-to-end; QE will promote strict assertions using documented seam API. OFF build + arches confirm no regression outside ON.
- QE station gate: OFF 2x3 full classes + ON per arch five classes (16-map recipe) after push.

## SIL 3 / SAFETY RISKS
- [S1] Seams accidentally active in production: defaults zero, reset at init/snapshot reset; only explicit test calls set them; no production caller. `TEST_WINDOW_DROP` is a PD op requiring kernel claim; it only clears PD volatile window state and replies ENOSYS until CAP_GET rebind (no data leak/fault).
- [S1] `preallocate_user_window` page-table allocation: uses existing `get_table` with bounds/arch indices; only creates empty leaf tables for fixed SHM VA range (< CONFIG_USER_SPACE_LIMIT, disjoint guard already enforced); no PTE leaves so no stale mapping; idempotent; boot/early-init context. On non-VFS configs only VMM helper exists unused.
- [S2] Stale cpl seam ring post: requires valid OPEN remote slot/gen/epoch/ring headers; single 32B element bounded by ring capacity; used only with stalled PD (no concurrent producer).
- [S2] Counter semantics are diagnostic only (relaxed atomics); no control flow depends on them.
- [S2] TMPFS size 16 KiB increases PD .bss by ~96 KiB (static array); verified PD load/boot on x86_64 ON; other arches build verified.
- [S3] EOF short-circuit matches LOCAL contract; no ring op at/after EOF; existing tests still pass.

## OPEN QUESTIONS
- None blocking. QE user-path `auth_calls==ops` requires a user-task fixture (kernel tasks bypass vfsd_authorize by design); documented handoff.
