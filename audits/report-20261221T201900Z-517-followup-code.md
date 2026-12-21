# AUDIT REPORT 20261221T201900Z
PATCH: audits/pending_patch.diff
FILES: docs/specs/vfs-srv.md, src/kernel/memory/vmm.hpp, src/kernel/memory/vmm_map.cpp, src/kernel/ramdisk/ramdiskd.cpp, src/kernel/syscall/syscall_handlers_fs.cpp, src/kernel/task/taskdefs.cpp, src/kernel/vfs/vfs_chan.cpp, src/kernel/vfs/vfs_chan.hpp, src/kernel/vfs/vfs_route.cpp, src/kernel/vfs/vfs_route.hpp, src/kernel/vfs/vfs_srv.cpp, src/kernel/vfs/vfs_srv.hpp, userspace/vfs-srv.c

## FINDINGS
- [S3] src/kernel/memory/vmm_map.cpp — `VMM::preallocate_user_window` validation checks `base_va + region_count * region_size < base_va` but not page alignment, user-half range, or multiplication wrap; it also allocates one leaf table per region, which covers the full region only while `region_size <= 2 MiB` (leaf-table span).
  WHY: Safe for the pinned config constants (`0x62000000`, `0x200000`, 13..16 maps), but the API contract is weaker than the doc comment; add alignment/range/overflow guards or a config static_assert, and note both call sites discard the return (`(void)`) so boot OOM degrades silently to in-test table growth (test-hygiene only, no safety path).
- [S3] src/kernel/vfs/vfs_route.cpp — REMOTE EOF short-circuit is placed only before the chunk loop; the loop lacks the LOCAL per-iteration `offset >= file_size` guard.
  WHY: A read whose `count` exceeds a file size that is an exact multiple of 4096 B still issues one extra zero-length ring op/PD wake after the last chunk (PD safely replies len 0, data result correct); add the in-loop EOF check for true LOCAL parity.
- [S3] src/kernel/vfs/vfs_chan.cpp — `vfs_chan_test_inject_stale_cpl` drops `g_chan_lock` before touching the channel frame without acquiring the slot's `FrameCap` pin (unlike `vfs_chan_remote_io`), and does not require `s.unacked != 0`.
  WHY: Under the documented seam contract (stalled PD, single test controller) the slot is stable; a concurrent reclaim/PD-death between lock release and ring write could free the frame (UAF). Acquire/release `s.fc` around the unlocked ring access to close the lifetime window defensively.
- [S3] src/kernel/vfs/vfs_chan.cpp — `vfs_chan_snapshot_reset` memsets `g_stats` and then increments `snapshot_resets`, so the counter is always 1 after every reset and never accumulates.
  WHY: Works as a "reset occurred" marker; confirm QE expects marker semantics rather than cumulative reset count (docs list it with counters).
- [S3] src/kernel/memory/vmm_map.cpp + docs/specs/vfs-srv.md — `preallocate_user_window` is compiled unconditionally, so the OFF build emits one new external symbol, literally contradicting "OFF emits zero new symbols/tables/fields".
  WHY: Plan explicitly allows the unused OFF helper and there is no layout/field change, but guarding declaration+definition with `#if CONFIG_VFS_SRV` would restore the OFF symbol contract; similarly op 25 / seam APIs in vfs_srv.cpp and userspace/vfs-srv.c are compiled into ON production builds (not CONFIG_DEBUG-gated), same pattern as pre-existing INJECT ops and no data-leak/fault path (only clears volatile `g_win_va`).

Verification (static, read-only): patch matches the 13 files in the worktree (`git apply --check --reverse` passes; diffstat 333 insertions / 10 deletions); `python3 tools/validate_style.py` Errors 0; `python3 tools/sched_lock_scan.py --gate --baseline audits/sched-lock-baseline-722.txt` gate 0 new (14 resolved, 134 baseline, 120 current). Seams reset in `vfs_chan_init`/`vfs_chan_snapshot_reset`; send-failure/stall/flush paths preserve the unacked/pending-wake protocol; stale-cpl post is bounded to cpl ring and validated slot/gen/epoch/headers; `pending_wake_needed` flush and `deferred_reclaims` revoke-while-`op_refs` logic match the plan; TMPFS 16 KiB bounds preserved on both sides; 16-map SHM-window math and per-arch VMM walk helpers are arch-uniform. ON/OFF build and test-class results are the developer's reported evidence (QEMU/test execution not performed by this auditor).

## VALIDATION EVIDENCE (developer)
- ON x86_64 testbed classes (origin/testbed QE tests) all PASS with zero `[RESOURCE]` PMM/leak warnings: `vfs_srv_live` 14/14, `vfs_chan_live` 7/7, `vfs_route_live` 5/5, `vfs_chan_fault` 8/8, `vfs_chan_epoch` 2/2.
- Scratch-only seam drills (reverted; QE testbed files untouched): stall timeout + stale-cpl discard (-EIO then success, stale_cpl_discards++); send-failure flush (-EAGAIN then success, wake_send_failures++); revoke wakes waiter (-EIO on PD death); TEST_WINDOW_DROP (window-gated ops -ENOSYS then `vfs_srv_bind` remap passes).
- ON x86_64 main-base `vfs_srv_live` 14/14 PASS, zero resource leak warnings.
- Builds green: OFF x86_64 debug; ON x86_64, aarch64, riscv64 debug (16-map recipe).
- Style Errors 0; sched-lock gate 0 new.

DECISION: APPROVED
