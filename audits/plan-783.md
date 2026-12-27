# PLAN: #783 — Misc zero-delta fixes: ProgramRegistry value storage, Shell positional static buffers, centralized PD SHM-window preallocation (kbd-pd), capability fixture handoff

Scope: DEV lane, production only (src/services, src/kernel/task). Branch main. Fixes four reds:
shell_run_bg_denied_visible (MemPool[1] +1), shell_set_options_and_positional_shift
(MemPool[0] +3), shell_key_delivery_via_seam / s5a_devfs_kbd_read_only_fd (PMM +1),
shell_runelf_debug_spawn_success (PMM +2, owned by #782), and documents the capability red
(irq_register_validation_matrix PMM -1) as a QE test-fixture handoff.
Cross-arch: all changes are arch-neutral C++; the SHM-window preallocation covers all SDF PDs on
all three arches (VMM::preallocate_user_window exists for all arches: x86_64/aarch64/riscv64).

Retrieval artifacts (audit check 7):
- graphify query "ProgramRegistry register_program Shell cmd_set cmd_shift SYS_FRAME_MAP ...
  Slot": used — located ProgramRegistry (program.hpp:29), Shell (shell.hpp:31), cmd_set/cmd_shift
  and register_program; ignored — Slot/ipc.cpp matches (unrelated).
- graphify query "FrameUserMap preallocate_user_window CONFIG_USER_SHM_VA_BASE boot preallocation
  SDF PD": used — confirmed preallocate_user_window (vmm_map.cpp:434) and the two existing
  preallocation sites (taskdefs.cpp:240 boot, taskdefs.cpp:1067 restart); ignored — shm_ring
  details (not needed).
- graphify query "ResourceTracker track_fd_add ..." (used for the -2FD note → #781).
- obsidian search_vault(vault=jarvis, "preallocate user window SDF PD frame map",
  "ResourceTracker OpenFDs leak audit"): 0 matches; source read as authoritative.
- Local evidence: /tmp/783-x86-ui.log lines 1669/1752/1790/1905 and 2163-2164 (79/83);
  /tmp/783-x86-storage.log lines 1681 and 2536-2537 (92/93, one transient QEMU_EXIT retry at
  24/93 recovered); /tmp/783-x86-capability.log lines 1999-2032 and 2943-2944 (208/209,
  irq_register_validation_matrix PMM -1 at light of 12367, 90/209 row).

## AFFECTED FILES
- src/services/program.hpp — ProgramRegistry: replace `const Program* programs_[MAX_PROGRAMS]`
  (lines ~58-63) with value storage `static Program programs_[MAX_PROGRAMS];` (no in-class
  initializer for non-inline static array; definition in .cpp value-initializes); get() returns
  `&programs_[index]`.
- src/services/program.cpp — out-of-class definition
  `ProgramRegistry::Program ProgramRegistry::programs_[MAX_PROGRAMS] = {};`;
  register_program(): drop `new Program{...}` and the analyzer pragmas;
  assign `programs_[count_] = Program{name, desc, entry}; ++count_;`. find(): return
  `&programs_[i]`. Keep init() semantics (count_ = 0).
- src/services/shell.hpp — replace `static char* positional_argv_[32];` (line 103) with fixed
  storage: `static constexpr size_t MAX_POSITIONAL = 32;`,
  `static char positional_args_[MAX_POSITIONAL][BUF_SIZE];`, `static int positional_argc_;`
  (keep positional_argc_ at line 102). No public API change.
- src/services/shell.cpp — static definitions (lines 357-358): drop positional_argv_; add
  positional_args_ (zero-initialised). cmd_set() positional branch (3926-3943): copy into
  positional_args_[i] with bounded length, no heap. cmd_shift() (4165-4177): shift the buffers
  (bounded copy) and clear the tail slots.
- src/kernel/task/taskdefs.cpp — add TU-local helper + role predicate (existing anonymous
  namespace near pd_rebind_role, ~line 90), under the knob-sum guard
  `#if CONFIG_DRIVER_PD_SERIAL || CONFIG_DRIVER_PD_KBD || CONFIG_DRIVER_PD_RTC ||
  CONFIG_DRIVER_PD_FB || CONFIG_DRIVER_PD_NET || CONFIG_BLOCK_SRV || CONFIG_VFS_SRV`:
    bool pd_role_maps_frames(kernel::sdf::PdRole role);
    bool pd_role_maps_mmio(kernel::sdf::PdRole role);
    void pd_preallocate_shm_window(TaskControlBlock *t,
                                   kernel::sdf::PdRole role) {
        if (t == nullptr || Scheduler::is_test_active() ||
            t->get_page_table() == 0) return;
        if (pd_role_maps_frames(role)) ... preallocate SHM ...
        if (pd_role_maps_mmio(role)) ... preallocate MMIO ...
    }
  Allowlist: frames = PdRole::SERIAL, KBD, FB, NET, BLOCK_SRV, VFS_SRV; MMIO = frames +
  RTC (rtc-pd maps PL031/CMOS/Goldfish via SYS_MMIO_MAP on non-x86 BIND, lazy via
  rtc_client::read_seconds under default TIMER_SRV=0). RTC gets MMIO window only (no SHM);
  each frame role gets full 64-region SHM window + full 8-region MMIO window. The global
  FrameUserMap slot pool makes the full SHM window mandatory — the role parameter gates
  inside the helper so non-allowlisted roles are real no-ops; the allowlist only limits which
  PDs pay for it. Every call site passes its role; every call site is additionally wrapped in
  the seven-knob `#if` guard so OFF-config builds
  that define only TIMER/SYNC/ENTROPY/SCHED_POLICY/SHM_MGR (none of the seven) compile
  without referencing the helper (and without preallocating for those non-allowlisted roles).
  Call it (a) in the reboot_from_table boot loop for every sdf_role != 0xFF task after a
  successful sdf_compose (replacing the VFS_SRV-only else-if at 1064-1074; enclosing guard
  widened to the seven-knob sum, inner `#if CONFIG_VFS_SRV` is what's widened, outer any-PD
  sdf_compose guard stays), (b) in pd_rebind_role() after sdf_rebind success (~line 101), call
  wrapped in the seven-knob `#if` and passing `role`, (c) in pd_restart_shm_mgr (176-184), call
  wrapped in the seven-knob `#if` and passing `PdRole::SHM_MGR` (no-op), (d) in pd_restart_vfs_srv
  (replace the inline block 233-247 with the helper call passing `PdRole::VFS_SRV`). (e)
  pd_restart_block_srv belongs to #784 and calls the same helper passing `PdRole::BLOCK_SRV`
  (helper present whenever CONFIG_BLOCK_SRV, independent of CONFIG_VFS_SRV). ramdiskd keeps its
  own preallocation (ramdiskd.cpp:153-159).
- (no production edit for irq_register_validation_matrix — see item (e) below; QE handoff.)

## INVARIANTS & CONCURRENCY BOUNDARIES
- INV-REG-1: ProgramRegistry holds at most MAX_PROGRAMS value entries; register_program writes
  programs_[count_] and increments count_; no dynamic allocation (CODING_STYLE §4: no new on RT
  paths — remove the last new in services). Program is a trivially copyable aggregate (pointers
  and a function pointer), so value assignment is safe and no destructor runs; get()/find()
  return pointers into the static array (stable for the process lifetime as before).
- INV-POS-1: positional_args_ is fixed (MAX_POSITIONAL x BUF_SIZE) static storage; every write is
  bounded by BUF_SIZE and NUL-terminated; no heap allocation, no free. positional_argc_ is
  clamped to MAX_POSITIONAL on set so cmd_set listing and cmd_shift stay in bounds. cmd_shift
  moves string contents (memmove/memcpy) inside the array; dropped entries are zeroed (len 0,
  byte 0) — no pointer ownership remains.
- INV-POS-2: test expectations preserved: `set` listing prints "positional args: N"; with
  positional words it installs count = argc-1 (clamped 32); `set -x/+x/unknown` unchanged;
  shift with no arg shifts 1, shift N clamps to argc; "positional args: 3" → "2" after shift.
- INV-SHM-1 (test-window purity): pd_preallocate_shm_window is a no-op under
  Scheduler::is_test_active() and when t->get_page_table() == 0; preallocate_user_window is
  idempotent (descends creating missing tables only), so calling it from boot + restart hooks
  never double-allocates. All FrameUserMap and MmioUserMap leaf tables for every allowlisted
  SDF PD (frame roles for SHM, frame roles + RTC for MMIO) exist before the first snapshot
  baseline → no leaf allocation can occur inside a per-test window (kills kbd-pd/serial-pd/fb/
  net/block-srv/vfsd/rtc +1 residuals on all arches).
- INV-SHM-2 (global slot window): FrameUserMap slots are a single global pool
  (CONFIG_CAP_MAX_FRAME_MAPS = 64), VA = CONFIG_USER_SHM_VA_BASE + slot*CONFIG_USER_SHM_REGION_SIZE,
  so every PD needs the FULL window preallocated (the QE snapshot_create 8-region prealloc in
  test_isolate.cpp:1414-1431 only covers low slot indices and is left untouched; blocked from
  fixing on the test side by QE ownership). The same helper also preallocates the per-PD MMIO
  window (CONFIG_USER_MMIO_VA_BASE, CONFIG_CAP_MAX_MMIO_MAPS=8, CONFIG_USER_MMIO_REGION_SIZE):
  off-x86 block-srv maps virtio-blk MMIO on its first CAP_GET (vfs_client::bind), and
  rtc-pd maps its RTC MMIO on lazy BIND (rtc_client::read_seconds under default TIMER_SRV=0);
  MmioUserMap slot mapping would otherwise grow a leaf table inside the first test window
  (residual PMM +1 observed on aarch64/riscv64 storage/ui/proc_elf/core_sched and RTC-bound
  posix_time classes after the SHM-only prealloc). `pd_role_maps_mmio()` = frame roles + RTC.
- Concurrency: boot loop and restart hooks run in task/daemon context before tests (test-active
  flag false); preallocate_user_window takes VMM table locks internally as today for vfsd. No
  new critical section, no IRQ-off expansion, no boot-time allocation inside RT tasks.
- Memory cost (documented): per frame-PD SHM window 64 x 2 MiB VA (~66 table pages) plus MMIO
  window 8 x 2 MiB VA (~10 table pages); RTC only MMIO (~10 pages). 6 frame roles + RTC =
  ~466 table pages (~1.8 MiB) of boot-time PMM, outside every test window. Policy-only PDs
  pay nothing. Guard macro for helper and callers is the seven-knob sum (includes
  CONFIG_DRIVER_PD_RTC): `#if CONFIG_DRIVER_PD_SERIAL || CONFIG_DRIVER_PD_KBD ||
  CONFIG_DRIVER_PD_RTC || CONFIG_DRIVER_PD_FB || CONFIG_DRIVER_PD_NET ||
  CONFIG_BLOCK_SRV || CONFIG_VFS_SRV`.
- ResourceTracker: boot-time tables are inside the snapshot baseline; zero per-test delta.

## STEP-BY-STEP CHANGES
1. src/services/program.hpp: change `static const Program* programs_[MAX_PROGRAMS];` to
   `static Program programs_[MAX_PROGRAMS];` (no `= {}` in-class initializer — non-inline
   static array cannot have one in C++); keep get()/count()/find() signatures, get()
   returns `&programs_[index]` guarded by index < count_; remove the bugprone-dynamic-static-
   initializers NOLINT on programs_ if it no longer applies.
2. src/services/program.cpp: define `ProgramRegistry::Program ProgramRegistry::programs_[MAX_PROGRAMS] = {};`
   (value-initialized out-of-class); register_program(): `if (count_ >= MAX_PROGRAMS) return; programs_[count_] =
   Program{name, desc, entry}; ++count_;` (delete the new, the `if (!prog) return;` and the
   `#ifndef __clang__` analyzer pragma block); find(): iterate count_, compare name strings,
   return `&programs_[i]`; init(): count_ = 0 (optionally zero the array — bounded loop over
   MAX_PROGRAMS is fine at boot).
3. src/services/shell.hpp: replace `static char* positional_argv_[32];` with
   `static char positional_args_[MAX_POSITIONAL][BUF_SIZE];` (+ MAX_POSITIONAL constexpr 32);
   keep positional_argc_.
4. src/services/shell.cpp: definitions: remove `char* Shell::positional_argv_[32] = {};`; add
   `char Shell::positional_args_[Shell::MAX_POSITIONAL][Shell::BUF_SIZE] = {};`.
   cmd_set() positional branch: compute `int n = argc - 1; if (n > MAX_POSITIONAL) n =
   MAX_POSITIONAL; positional_argc_ = n;` then for each i copy argv[i+1] into
   positional_args_[i] with `size_t slen` bounded to BUF_SIZE-1 and NUL terminate; clear slots
   i in [n, MAX_POSITIONAL) (byte 0) so stale arguments are not visible or retained.
   cmd_set() listing branch (3881) unchanged in format. cmd_shift(): after clamping n, for
   i < positional_argc_ - n copy positional_args_[i+n] into positional_args_[i] (bounded copy,
   NUL-terminated; use a small loop or memmove-free copy since source is >= dest), then clear
   slots [positional_argc_-n, positional_argc_); positional_argc_ -= n. Remove the old pointer
   assignment loop. All other uses of positional_argc_ (listing) unchanged.
5. src/kernel/task/taskdefs.cpp: add TU-local helper + role predicate in the anonymous
   namespace (~line 90, before pd_rebind_role), under the knob-sum guard
   `#if CONFIG_DRIVER_PD_SERIAL || CONFIG_DRIVER_PD_KBD || CONFIG_DRIVER_PD_RTC ||
   CONFIG_DRIVER_PD_FB || CONFIG_DRIVER_PD_NET || CONFIG_BLOCK_SRV || CONFIG_VFS_SRV`
   (NOT CONFIG_VFS_SRV alone):
   - bool pd_role_maps_frames(sdf::PdRole role): true for PdRole::SERIAL,
     PdRole::KBD, PdRole::FB, PdRole::NET, PdRole::BLOCK_SRV, PdRole::VFS_SRV; false otherwise.
   - bool pd_role_maps_mmio(sdf::PdRole role): pd_role_maps_frames(role) ||
     role == PdRole::RTC.
   - void pd_preallocate_shm_window(TaskControlBlock *t,
     kernel::sdf::PdRole role): begin with `if (t == nullptr ||
     Scheduler::is_test_active() || t->get_page_table() == 0) return;`; if
     pd_role_maps_frames(role) call preallocate_user_window for SHM
     (CONFIG_USER_SHM_VA_BASE, CONFIG_CAP_MAX_FRAME_MAPS, CONFIG_USER_SHM_REGION_SIZE);
     if pd_role_maps_mmio(role) call preallocate_user_window for MMIO
     (CONFIG_USER_MMIO_VA_BASE, CONFIG_CAP_MAX_MMIO_MAPS, CONFIG_USER_MMIO_REGION_SIZE).
     (full SHM + full MMIO windows; off-x86 block-srv first virtio-blk SYS_MMIO_MAP on
     vfs bind and rtc-pd first MMIO bind are the residual +1 fixed by the MMIO window).
6. taskdefs.cpp boot loop (~1064-1074): replace the `else if (role == sdf::PdRole::VFS_SRV && ...)`
   preallocation block with `pd_preallocate_shm_window(task, role);` after a successful
   sdf_compose, and widen the inner guard (was `#if CONFIG_VFS_SRV`) to the seven-knob sum `#if`
   (CONFIG_VFS_SRV alone would compile out the call for a BLOCK_SRV/KBD-only build and would
   reference the helper in OFF builds only via the sdf-role branch; outer any-PD `sdf_compose`
   guard remains untouched).
7. taskdefs.cpp pd_rebind_role() (~95-106): after sdf_rebind success add, wrapped inside the
   seven-knob `#if` (includes CONFIG_DRIVER_PD_RTC):
   `pd_preallocate_shm_window(t, role);` (role filters inside helper select SERIAL/KBD/FB/NET
   for SHM+MMIO and RTC for MMIO; TIMER/SYNC/ENTROPY/SCHED_POLICY roles compile under the same
   function but are wrapped out of the call when none of the seven knobs is on -> no undefined
   helper reference).
8. taskdefs.cpp pd_restart_shm_mgr (176-184): after successful sdf_rebind add, wrapped inside
   the seven-knob `#if`, `pd_preallocate_shm_window(t, kernel::sdf::PdRole::SHM_MGR);` (inside
   helper role filter returns early -> no-op, no allocation).
9. taskdefs.cpp pd_restart_vfs_srv (233-247): replace the inline preallocate block with
   `pd_preallocate_shm_window(t, kernel::sdf::PdRole::VFS_SRV);` (helper gates on role +
   is_test_active).
10. #782 coordination (no code here): shell_runelf_debug_spawn_success PMM +2 is ELF retention
    golden pages; plan-782 frees them at drop_task_ref_locked when task_refs reaches 0 with a
    non-rerun-eligible (UNKNOWN/FAULTED/nonzero) outcome. Verified path: the test runs
    runelf --debug (take_completed + add_task + note_launched) then
    Scheduler::terminate_err(target,0) without a clean exit report, so outcome stays
    UNKNOWN/FAULTED (never CLEAN/0) → non-eligible → cleanup()'s unmap_golden drops to 0 and
    frees. Do not duplicate the fix in #783.
11. Item (e) — irq_register_validation_matrix PMM -1: QE-owned test fixture defect; NO DEV-lane
    production edit. Evidence: src/kernel/test/test_cap_irq.cpp ~592-602 constructs
    cap::FrameCap::create(0x1000000ULL, 1, false) and releases it; FrameCap::dispose() with
    owns_frames loops PMM::free_page(phys + i*PAGE) (kernel FrameCap contract = ownership
    transfer), so a fabricated boot/kernel physical address is bitmap-freed and
    track_pmm_free decrements → PMM -1 and real page-table corruption risk. Handoff item text
    for QE (in the issue comment): "Replace 0x1000000 with a PMM-owned frame: allocate via
    PMM::alloc_page()/alloc_user_page() and let FrameCap::release() free it, or use the
    existing create from an owned Untyped retype as in test_cap_untyped; do not pass fabricated
    physical addresses to FrameCap::create in kernel mode." No production hardening is proposed:
    FrameCap::create's ownership contract is correct and relied on by frame_cap_release_frees_pmm,
    cap_iommu, untyped retypes across all tests/arches; loosening it or adding a fatal check
    would change fail-closed semantics or panic on legitimate owners.
12. Run graphify update . after edits.

## TEST STRATEGY
- New tests (stub-first, QE implements): shell_positional_set_shift_zero_delta (set 3 words,
  shift, check listing counts + MemPool delta 0), program_registry_no_heap (register 3 programs,
  find/get semantics, MemPool delta 0), kbd_window_no_runtime_leaf (bind kbd-pd, map via
  SYS_FRAME_MAP, PMM delta 0).
- Existing classes to run:
  - python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class ui
    (pre-fix 79/83; expect 83/83 with #782).
  - python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class storage
    (pre-fix 92/93; expect 93/93).
  - python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class capability
    (expect 208/209 until QE fixture fix; the production-side red count must stay 0).
  - python3 tools/meson/qemu_test.py --arch aarch64 --build debug --class ui
    and --class storage (after #784); riscv64 same two classes (3-arch parity).
  - off-x86 RTC-bind coverage: --arch aarch64 and riscv64 --build debug --class posix_time
    (lazy rtc-pd MMIO BIND path), x86_64 control; plus configuration_build.
  - Full gate: bash scripts/run_all_classes.sh {x86_64,aarch64,riscv64} debug; KVM station
    dispatch + scripts/wait_station.sh 783. Harness appends test_history rows.
- Cross-arch parity: ProgramRegistry/Shell are arch-neutral; the role-gated boot/hook
  preallocation covers frame roles SERIAL/KBD/FB/NET/BLOCK_SRV/VFS_SRV and MMIO-only RTC on
  every arch (VMM::preallocate_user_window is shared code in vmm_map.cpp). OFF-config link
  verification: build at least (a) CONFIG_VFS_SRV=0 with a driver-PD knob ON (BLOCK_SRV or
  SERIAL), (b) a non-seven-knob config (e.g. TIMER_SRV/SHM_MGR-only with CONFIG_DRIVER_PD_RTC=0) to prove no undefined
  helper reference at call sites, and (c) an RTC-only build (CONFIG_DRIVER_PD_RTC=1 others 0)
  to prove RTC prealloc compiles/links; run existing configuration_build.
- Expected counts: ui 83/83, storage 93/93, capability 208/209 (1 QE fixture item),
  proc_elf 147/147 (via #781+#782).

## SIL 3 / SAFETY RISKS
- [S1] Shell positional bounded copy must never overflow: every copy bounded by BUF_SIZE-1 with
  explicit NUL; argc clamped to MAX_POSITIONAL; shift clears the tail (no stale memory exposed).
- [S1] ProgramRegistry value array: finalise Program as trivially copyable; count_ guard before
  write; init() resets count_ (never leaves dangling pointers into a freed heap — the old new
  allocations were never freed, so no UAF existed; value storage removes the leak).
- [S2] Preallocating the SHM+MMIO windows for the role allowlist increases boot PMM by ~1.8 MiB
  (6 frame-role PDs x ~76 pages + RTC MMIO ~10 pages = ~466 pages); it must not run when
  Scheduler::is_test_active() (window purity) and
  must be idempotent on restart (preallocate_user_window only fills missing tables). Reviewed
  inline guard order in the helper. Guard macro is the knob sum (not CONFIG_VFS_SRV) so
  OFF/non-VFS builds neither reference an undefined helper nor skip a frame-mapping PD.
- [S2] Boot-time ordering: the preallocation must run after the PD page table exists (task
  created) — the boot loop already checks get_page_table() != 0 inside the helper.
- [S3] Capability fixture red is a QE handoff; without the fixture fix the test still corrupts
  a real kernel page at 0x1000000 (S1 in the test environment, not a production defect).
- Rollback: three independent commits (program registry, shell positional, taskdefs prealloc);
  each revert is behaviour-local (prealloc revert restores per-test leaf allocation, not a
  safety regression; registry/shell revert restores the old heap pattern).

## OPEN QUESTIONS
- none blocking. Commit ordering: land the taskdefs preallocation commit of #783 BEFORE #784
  (so #784 only adds the block-srv restart hook + verification and does not duplicate the
  centralized helper).
