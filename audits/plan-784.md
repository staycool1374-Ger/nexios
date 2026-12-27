# PLAN: #784 — block-srv (frame-mapping SDF PD allowlist) full SHM-window preallocation before the snapshot baseline (aarch64 storage PMM +1 cascade)

Scope: DEV lane, production only (src/kernel/task/taskdefs.cpp; verification of the shared
helper introduced by #783). Branch main. Fixes the aarch64 storage failure
(s5a_devfs_root_stable_directory 17/93 FAIL [LEAK: PMM +1], then the whole vfsd_live_* family
cascading +1 at the first off-x86 lazy SYS_FRAME_MAP). Root cause: FrameUserMap slots are a
SINGLE global pool (src/kernel/cap/frame_map.cpp:86-140: s_slots_[kMaxMaps], VA =
CONFIG_USER_SHM_VA_BASE + slot*CONFIG_USER_SHM_REGION_SIZE), so a PD's slot index is not bounded
by 8. The QE snapshot_create preallocates only 8 regions for vfsd and block-srv
(src/kernel/test/test_isolate.cpp:1414-1431, QE-owned, not editable in DEV lane), and block-srv
gets no boot-time full-window preallocation (vfsd does: taskdefs.cpp:240 and 1067; ramdiskd does:
ramdiskd.cpp:153-159). On aarch64 the first block-srv/vfs_client bind picks a global slot index
>= 8, so map_frame_from_cap grows the PD page table inside the test window → PMM +1.

Overlap/ordering with #783: the centralized role-gated helper pd_preallocate_shm_window() and
the boot-loop allowlist preallocation live in #783's commit (taskdefs.cpp; allowlist = SERIAL,
KBD, FB, NET, BLOCK_SRV, VFS_SRV). This plan (#784) is
committed AFTER #783 and contributes: (a) the block-srv ROLE-RESTART hook preallocation
(pd_restart_block_srv) which #783 does not cover, (b) the aarch64/riscv64 storage verification
and evidence closure. If #783 is not yet merged when #784 starts, the developer must NOT
duplicate the helper: land #783's taskdefs commit first (mandated commit order #783 -> #784).
If the auditor prefers a single commit, the combined diff must still be attributed: #783 owns
helper+boot loop+roles, #784 owns the block-srv restart call + verification.

Retrieval artifacts (audit check 7):
- graphify query "FrameUserMap preallocate_user_window CONFIG_USER_SHM_VA_BASE CONFIG_CAP_MAX_FRAME_MAPS
  boot preallocation SDF PD": used — mapped FrameUserMap (cap/frame_map.cpp), VMM::preallocate_user_window
  (memory/vmm_map.cpp:434-465), the existing preallocate sites (taskdefs.cpp:240, 1067;
  ramdiskd.cpp:153-159) and test_isolate.cpp:1414 (QE snapshot 8-region window); ignored —
  shm_ring / ForeignFrameMap internals (not needed).
- graphify query "ResourceTracker track_fd_add ..." and "ElfLoader retention_ ...": used — ruled
  out FD/ELF causes for the +1 (storage cascade is per-PD leaf table allocation, not FD).
- obsidian search_vault(vault=jarvis, "preallocate user window SDF PD frame map"): 0 matches;
  source read as authoritative.
- Local evidence: /tmp/784-aarch64-storage.log line 690 (17/93 s5a_devfs_root_stable_directory
  FAIL [LEAK: PMM +1]), 728, 864, 883, 906, 927... (all vfsd_live_* FAIL [LEAK: PMM +1]).
  /tmp/783-x86-storage.log line 1681 shows s5a_devfs_kbd_read_only_fd (+1, kbd-pd) — only the
  storage-class rows of that log are used; its core_sched lines are cross-run contamination
  from a shared serial.log and are NOT evidence (see plan-785). /tmp/783-x86-ui.log:1669
  shell_key_delivery_via_seam +1 (same kbd-pd class of bug).

## AFFECTED FILES
- src/kernel/task/taskdefs.cpp — pd_restart_block_srv() (lines 255-269): after sdf_rebind
  success and BEFORE the vfs_client::bind() call, call the shared helper
  pd_preallocate_shm_window(t, kernel::sdf::PdRole::BLOCK_SRV) (#783's TU-local helper;
  same seven-knob guard: `CONFIG_DRIVER_PD_SERIAL || CONFIG_DRIVER_PD_KBD ||
  CONFIG_DRIVER_PD_RTC || CONFIG_DRIVER_PD_FB || CONFIG_DRIVER_PD_NET ||
  CONFIG_BLOCK_SRV || CONFIG_VFS_SRV`, so available under CONFIG_BLOCK_SRV even when
  CONFIG_VFS_SRV=0).
  pd_preallocate_shm_window itself and the boot-loop allowlist call are in #783 (not repeated
  here).
- (verify only, no edit) src/kernel/cap/frame_map.cpp:86-140 (global slot pool,
  CONFIG_USER_SHM_VA_BASE + idx*CONFIG_USER_SHM_REGION_SIZE); src/kernel/memory/vmm_map.cpp:434-465
  (preallocate_user_window descends creating missing tables only — idempotent);
  src/kernel/task/taskdefs.cpp:220-250 and 1045-1075 (boot loop sdf_compose + #783 replacement);
  src/kernel/ramdisk/ramdiskd.cpp:153-159 (grant_storage preallocation stays as-is; ramdiskd is
  not an SDF PD role task in the boot loop); src/kernel/test/test_isolate.cpp:1414-1431 (QE-owned
  8-region prealloc — left untouched, harmless overlap; after this fix it is a no-op because the
  tables already exist from boot).

## INVARIANTS & CONCURRENCY BOUNDARIES
- INV-BS-1 (window purity): the boot loop preallocates the FULL 64-region SHM window
  (CONFIG_CAP_MAX_FRAME_MAPS x CONFIG_USER_SHM_REGION_SIZE) and the full 8-region MMIO window
  (CONFIG_CAP_MAX_MMIO_MAPS x CONFIG_USER_MMIO_REGION_SIZE) for frame roles
  (SERIAL, KBD, FB, NET, BLOCK_SRV, VFS_SRV) and the MMIO window for RTC
  (pd_role_maps_mmio() = frame roles + RTC) while !Scheduler::is_test_active(); the restart
  hooks do the same after a PD respawn (pd_restart_block_srv/pd_restart_vfs_srv via the helper,
  which itself returns early under is_test_active and when get_page_table()==0). Guard macro
  for helper and all callers is the seven-knob sum (CONFIG_DRIVER_PD_SERIAL ||
  CONFIG_DRIVER_PD_KBD || CONFIG_DRIVER_PD_RTC || CONFIG_DRIVER_PD_FB ||
  CONFIG_DRIVER_PD_NET || CONFIG_BLOCK_SRV || CONFIG_VFS_SRV), never CONFIG_VFS_SRV alone.
  After boot, NO SYS_FRAME_MAP or SYS_MMIO_MAP by any allowlisted PD can allocate a page-table
  page inside a per-test ResourceTracker window (off-x86 block-srv virtio-blk MMIO and
  rtc-pd MMIO are both covered).
- INV-BS-2 (global slot independence): because every PD owns the full 64-slot VA window's leaf
  tables, a global slot index >= 8 assigned to block-srv or vfsd can never trigger a lazy leaf
  allocation (the old 8-region prealloc is insufficient by construction).
- INV-BS-3 (idempotent + ordered): preallocate_user_window only fills missing intermediate/leaf
  tables; calling it at boot and again at restart (or by QE snapshot_create) allocates nothing
  extra. The restart call ordering: sdf_rebind must succeed first (page table is live); the
  preallocation must precede vfs_client::bind() in pd_restart_block_srv so the bind's first
  frame maps land in pre-existing leaf tables.
- Locking/IRQ: runs in task/daemon context before tests; preallocate_user_window takes VMM table
  locks itself (same as the existing vfsd call). No RT-path allocation, no IRQ-off expansion.
- Memory cost (documented): SHM window 64 x 2 MiB VA (~66 table pages) + MMIO window 8 x 2 MiB
  VA (~10 table pages) for 6 frame roles, MMIO-only (~10 pages) for RTC: ~466 pages ~= 1.8 MiB
  boot-time PMM, all inside the snapshot baseline. No per-test cost.
- ResourceTracker accounting: boot-time tables are captured in the snapshot baseline; per-test
  delta becomes 0 for every s5a_*/vfsd_live_* storage test on all arches.

## STEP-BY-STEP CHANGES
1. Precondition: #783's taskdefs.cpp commit is merged (role predicates
   pd_role_maps_frames()/pd_role_maps_mmio() + helper pd_preallocate_shm_window(TaskControlBlock
   *t, sdf::PdRole role), both under the seven-knob guard
   CONFIG_DRIVER_PD_SERIAL || CONFIG_DRIVER_PD_KBD || CONFIG_DRIVER_PD_RTC ||
   CONFIG_DRIVER_PD_FB || CONFIG_DRIVER_PD_NET || CONFIG_BLOCK_SRV || CONFIG_VFS_SRV;
   BLOCK_SRV is in the frame allowlist). Confirm the helper body:
   if (t == nullptr || Scheduler::is_test_active() || t->get_page_table() == 0) return;
   if (pd_role_maps_frames(role)) preallocate SHM window;
   if (pd_role_maps_mmio(role)) preallocate MMIO window;
2. src/kernel/task/taskdefs.cpp pd_restart_block_srv() (255-269): after the sdf_rebind check
   (if (!kernel::sdf::sdf_rebind(*t, kernel::sdf::PdRole::BLOCK_SRV)) return;) call the helper,
   guarded with the SAME seven-knob #if as its definition so a CONFIG_BLOCK_SRV=1 build with
   CONFIG_VFS_SRV=0 still calls it and an OFF build compiles nothing:
   `#if CONFIG_DRIVER_PD_SERIAL || CONFIG_DRIVER_PD_KBD || CONFIG_DRIVER_PD_RTC ||`
   `    CONFIG_DRIVER_PD_FB || CONFIG_DRIVER_PD_NET || CONFIG_BLOCK_SRV || CONFIG_VFS_SRV`
   `    pd_preallocate_shm_window(t, kernel::sdf::PdRole::BLOCK_SRV);`
   `#endif`
   immediately before kernel::block_srv::block_srv_on_restart(pid); (and therefore before
   vfs_client::bind()). No other lines changed.
3. Verify (read-only) the boot loop after #783: the old VFS_SRV-only else-if block at
   taskdefs.cpp:1064-1074 must be the role-gated call `pd_preallocate_shm_window(task, role);`
   under the seven-knob guard (CONFIG_DRIVER_PD_SERIAL || CONFIG_DRIVER_PD_KBD ||
   CONFIG_DRIVER_PD_RTC || CONFIG_DRIVER_PD_FB || CONFIG_DRIVER_PD_NET || CONFIG_BLOCK_SRV ||
   CONFIG_VFS_SRV); pd_restart_vfs_srv (233-247) uses the helper with PdRole::VFS_SRV;
   pd_rebind_role (95-106) uses the helper with `role` under the seven-knob guard;
   pd_restart_shm_mgr (176-184) uses the helper with PdRole::SHM_MGR under the seven-knob guard;
   ramdiskd.cpp:153-159 unchanged; BLOCK_SRV is in the frame allowlist and RTC in the MMIO
   allowlist.
4. Run graphify update . after the edit.

## TEST STRATEGY
- New tests (stub-first, QE-owned): block_srv_window_no_runtime_leaf_on_aarch64 — bind block-srv
  via vfs_client path after boot on aarch64/riscv64 and assert PMM delta 0 (if QE wants a direct
  guard; the real proof is the storage class).
- Existing classes to run:
  - python3 tools/meson/qemu_test.py --arch aarch64 --build debug --class storage
    (pre-fix 44/93 first failure 17/93 PMM +1; expect 93/93).
  - python3 tools/meson/qemu_test.py --arch aarch64 --build debug --class vfs_block (or the
    block/vfs class covering block_srv bind) — expected green, PMM delta 0.
  - python3 tools/meson/qemu_test.py --arch riscv64 --build debug --class storage
    (3-arch parity; same slot-window geometry).
  - python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class storage
    (expect 93/93 once #783 kbd fix is in; block-srv must show 0 delta).
- Verify no allowlisted SDF PD role is missed: check that preallocate_user_window is invoked
  for every sdf_role in pd_role_maps_frames() at boot (the boot-loop allowlist call is the
  single source); a non-allowlisted role (e.g. cap-broker) must show zero prealloc tables.
  - Full gate: bash scripts/run_all_classes.sh {x86_64,aarch64,riscv64} debug; release legs where
    the release gate applies; KVM station dispatch + scripts/wait_station.sh 784. Harness
    appends test_history rows.
- Cross-arch parity: helper + boot loop + restart hooks are arch-neutral; VMM::preallocate_user_window
  is shared code (memory/vmm_map.cpp:434). All three arches must run storage green.
- Expected counts: storage 93/93 on all three arches; capability 208/209 (QE fixture item);
  ui 83/83 after #782/#783.

## SIL 3 / SAFETY RISKS
- [S1] Missing role coverage (drift): if any SDF PD that maps frames or MMIO lacks
  preallocation, its first SYS_FRAME_MAP/SYS_MMIO_MAP inside a test window re-introduces PMM +1
  (this bug class hit kbd-pd #783, block-srv #784, and RTC MMIO). Mitigation: #783's role-gated
  allowlists cover at least SERIAL, KBD, FB, NET, BLOCK_SRV, VFS_SRV for SHM+MMIO and RTC for
  MMIO at boot + restart hooks (pd_role_maps_frames()/pd_role_maps_mmio()); adding a future
  role is a one-line allowlist edit. pd_restart_block_srv is guarded with the same seven-knob
  #if as the helper so a CONFIG_BLOCK_SRV=1, CONFIG_VFS_SRV=0 build still calls it and never
  compiles an undefined helper.
- [S1] Start-up ordering: preallocating for a task whose page table does not exist would fault;
  the helper checks get_page_table() != 0 and runs only after sdf_compose succeeded. The
  block-srv restart call is placed after sdf_rebind and before vfs_client::bind().
- [S2] Boot memory growth (~1.8 MiB total PMM for 6 frame roles SHM+MMIO + RTC MMIO): bounded,
  deterministic, inside the snapshot baseline; verify the boot log shows no boot-budget overrun
  warning.
- [S2] Double-allocation / idempotency: preallocate_user_window only fills missing tables; the
  QE snapshot_create 8-region prealloc becomes a no-op; verify no PMM delta change in the
  snapshot baseline arithmetic (capture before/after log).
- [S3] QE test_isolate.cpp:1414-1431 remains (QE-owned); once boot preallocation is in place it
  can be simplified/removed by QE later — not required for correctness.
- Rollback: revert the single pd_restart_block_srv call commit; the boot-loop coverage from
  #783 stays (so the aarch64 storage fix would remain), and on a PD restart before tests the
  preallocation would be skipped until the next restart — low risk; full rollback = revert both
  #783 taskdefs commit and this commit.

## OPEN QUESTIONS
- none blocking. Commit-order constraint: #783's taskdefs preallocation commit MUST land before
  this commit (the helper is defined there). If the auditor requires independent landable
  commits, #784's diff is a single call site in pd_restart_block_srv once #783 is in.
