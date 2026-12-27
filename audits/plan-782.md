# PLAN: #782 — ELF retention: free golden pages when the last mapper dies and rerun is impossible

Scope: DEV lane, production only (src/kernel/elf). Branch main. Fixes PMM leaks from
ElfLoader::retention_ golden pages that stay pinned forever after the mapping task tears
down when the retained set can never be rerun (outcome UNKNOWN/FAULTED or code != 0).
Preserves issue #271 rerun for CLEAN/0. 3-arch neutral (Arch-independent ELF/VMM code).

Retrieval artifacts (audit check 7):
- graphify query "ElfLoader retention_ take_completed unmap_golden task_refs retained":
  used — mapped the adopt/drop/abandon/golden graph and confirmed drop_task_ref_locked is the
  only drop site reachable from task.teardown, and abandon_retention_locked is the only other
  golden free path; ignored — #46 compare/canary fields (out of scope).
- graphify query "ResourceTracker track_fd_add ...": used — confirmed destroy_completed_tcb's
  fd_release_noref is the paired remove for fd_open_std_tty adds (not a leak source);
  ignored for the golden-page fix.
- obsidian search_vault(vault=jarvis, "elf retention rerun golden"): 0 matches (vault empty for
  this subsystem); source read as authoritative per staleness doctrine.
- Local evidence: /tmp/781-782-proc_elf.log (loader_tamper_killed +1, loader_clean_verified +1,
  loader_fault_dump_gated +1, loader_stub_roundtrip_generated_stubs +3, loader_cap_smoke_fail_closed
  +3, loader_initarray_ctors_run_once +2, loader_stub_mismatch_fail_closed +2/-1FD,
  elf_shared_loader_success_handoff +3, libc_verify_* +10/-2FD[-2 FD is #781]);
  /tmp/783-x86-ui.log shell_runelf_debug_spawn_success PMM +2 (same root cause).

## AFFECTED FILES
- src/kernel/elf/elf_loader.cpp — drop_task_ref_locked() (lines 445-455): when task_refs hits 0
  free golden pages unless the retained set is rerun-eligible; add private helper
  retention_rerun_eligible_locked(). No change to abandon_retention_locked /
  adopt_staging_locked / destroy_completed_tcb / try_rerun.
- src/kernel/elf/elf_loader.hpp — declare the helper + document the retention release contract
  (in the Retention struct comments, lines 241-300).
- src/kernel/elf/elf_shared.cpp — resolve_dependencies(): stop overwriting the caller-owned
  exec image slots (`ctx->image_phys[ctx->image_count] = 0; image_npages[...] = 0` at
  ~line 1083-1084). Dynamic run_load pre-sets `image_phys[0] = exec_buf`/`image_npages[0] = npages`
  before calling resolve_dependencies for uniform free_resolve_images teardown; the overwrite
  loses the 3-page exec buffer (`elf_shared_loader_success_handoff` PMM +3 residual).
- (verify only, no edit) src/kernel/task/task.cpp:3665-3705 unmap_golden call sites;
  src/kernel/elf/elf_loader.cpp:1089-1105 note_task_end; src/kernel/kernel.cpp:2156
  report_user_task_end.

## INVARIANTS & CONCURRENCY BOUNDARIES
- INV-RET-1 (single owner): golden phys are owned by retention_ while valid; they are freed only
  (a) in abandon_retention_locked when task_refs == 0, (b) in drop_task_ref_locked when
  task_refs reaches 0 and the set is not rerun-eligible, or (c) by the owning task's normal
  teardown path when retention was abandoned while a mapper was live. No new free site added
  outside lock_+IrqGuard (same nesting as today: drop_task_ref_locked is called with lock_ held
  and IrqGuard already taken by unmap_golden / try_rerun / reset). destroy_completed_tcb is
  intentionally left unchanged: its callers include lock_-holding sites (request_load line 200,
  release_completed line 1049, reset line 1185) so calling lock-taking unmap_golden there
  would deadlock; its blind free_user_pages already frees the mapped golden frames, and the
  stale retention task_refs is cleared by the next adopt/abandon without freeing again.
- INV-RET-2 (no double free): free happens only on the task_refs 1→0 transition, and immediately
  after the free retention_ = Retention{} zeroes valid/golden_pages, so no second free (abandon or
  a later drop) can observe the same phys. The task's own pml4 entries were unmapped by
  unmap_golden BEFORE drop_task_ref_locked is called (unmap is inside lock_, free runs under the
  same lock) — no live mapping survives the free.
- INV-RET-3 (rerun preserved): a set is rerun-eligible iff retention_.valid && outcome == CLEAN &&
  outcome_code == 0 && outcome_task != 0. CLEAN/0 with a real launched task keeps golden pages and
  leaves retention_ unchanged so try_rerun's epoch/task_refs gate keeps working (rerun tests
  rerun_byte_identity_deleted_file, rerun_refusal_matrix, rerun_bss_only_data_canary stay green).
- INV-RET-4 (never-launched / UNKNOWN / FAULTED / nonzero): freed at the 1→0 transition.
  outcome_task == 0 covers direct add_task/take tests that never call note_launched; FAULTED and
  nonzero-code clean exits are excluded by outcome != CLEAN || outcome_code != 0.
- Lock discipline: no new lock; PMM::free_page is already called under this exact lock in
  abandon_retention_locked (line 302-305), so no new PMM/lock ordering is introduced. No
  reschedule/block inside the changed path (bounded loop over golden_pages ≤ kMaxGoldenPages).
- ResourceTracker: each freed golden page decrements PMM via PMM::free_page's track_pmm_free,
  cancelling the track_pmm_alloc at load; net per-test delta 0 once golden pages are owned and
  released within the test.

## STEP-BY-STEP CHANGES
1. src/kernel/elf/elf_loader.hpp: add private
   static bool retention_rerun_eligible_locked() noexcept; (declaration only; const not possible
   since retention_ is a static mutable) and a doc comment on Retention stating the release rule
   (free at task_refs 0 unless CLEAN/0 with a launched task).
2. src/kernel/elf/elf_loader.cpp: implement retention_rerun_eligible_locked() returning
   retention_.valid && retention_.outcome == RunOutcome::CLEAN &&
   retention_.outcome_code == 0 && retention_.outcome_task != 0.
3. src/kernel/elf/elf_loader.cpp drop_task_ref_locked() (445-455): after --retention_.task_refs,
   change the free condition from
     if (retention_.task_refs == 0 && !retention_.retained)
   to
     if (retention_.task_refs == 0 &&
         (!retention_.retained || !retention_rerun_eligible_locked()))
   keeping the identical free loop and trailing retention_ = Retention{}.
4. Verify ordering assumption in the evidence step below: note_task_end(clean/0) for a launched
   task must run BEFORE the task's cleanup()/unmap_golden (sys_exit path). If the probe shows
   cleanup() runs first for any clean exit path, do NOT change editor order in this issue —
   instead keep INV-RET-3 satisfied by recording a pending-release flag cleared on drop (see
   Step 5 fallback) and report to the auditor; default path is Step 3 alone.
5. Fallback only if Step 4 shows an unordered exit path: add to Retention a bool
   release_on_drop = false; set it in note_task_end when outcome is set to FAULTED or to CLEAN
   with code != 0; have drop_task_ref_locked free when
   task_refs == 0 && (!retained || release_on_drop || !eligible). (Default: not needed.)
6. src/kernel/elf/elf_shared.cpp resolve_dependencies() (~1083): remove the two lines that
   assign `ctx->image_phys[ctx->image_count] = 0;` and
   `ctx->image_npages[ctx->image_count] = 0;`, replacing with a comment that the slots are
   caller-owned (run_load pre-sets exec_buf at [0] and free_resolve_images frees it). Other
   callers zero-init the context, so their image_phys[0] stays 0 (drop_image no-op).
7. No other change to abandon_retention_locked, adopt_staging_locked, unmap_golden,
   destroy_completed_tcb, release_completed (verified: abandon frees only at task_refs 0;
   adopt abandons first and resets task_refs to 1; try_rerun bumps task_refs before building and
   drops its builder ref via drop_builder_ref_locked — with Step 3 a failed rerun whose set is
   CLEAN/0 keeps its pages, a failed rerun of a non-CLEAN set cannot occur because the gate
   refuses before the bump).
8. Run graphify update . after the edit.

## TEST STRATEGY
- New tests (stub-first; QE-owned files, dev proposes names only):
  - loader_retention_freed_when_never_launched: request_load + take_completed + cleanup/delete
    without note_launched → PMM delta 0, has_retained() false.
  - loader_retention_freed_on_nonzero_exit: take, note_launched(id), note_task_end(id,true,3),
    cleanup → PMM delta 0, has_retained() false.
  - loader_retention_kept_on_clean_exit: take, note_launched, note_task_end(id,true,0), cleanup →
    has_retained() true, golden phys still resolvable, then ElfLoader::reset() → PMM delta 0.
  - shell_runelf_debug_spawn_success verified path (informs Step 3, no test edit): the test
  (test_shell_commands.cpp:276-318) runs loadelf hey.c.elf then runelf --debug:
  cmd_runelf (shell.cpp:3264-3440) takes the completion (adopt_staging → task_refs=1, retained,
  outcome UNKNOWN, outcome_task=0), add_task + note_launched(target id) (shell.cpp:3431 →
  outcome_task=id, outcome still UNKNOWN), then the test calls Scheduler::terminate_err(target,0)
  and terminate on the debugd task, drain_zombie_list, with no clean exit report reaching
  note_task_end(clean=true,0) → outcome stays UNKNOWN/FAULTED, never CLEAN/0 → non-eligible →
  cleanup()'s unmap_golden drops to 0 and Step 3 frees the 2 golden pages (observed +2).
  destroy_completed_tcb callers are left unchanged (they free mapped frames via their existing
  free_user_pages; adding lock-taking unmap_golden would deadlock lock_-holding callers).
- Existing classes to run:
  - python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class proc_elf
    (pre-fix 111/147; expected 147/147 together with #781 for the -2FD cases).
  - python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class ui
    (pre-fix 79/83; expect shell_runelf_debug_spawn_success fixed; remaining 3 belong to #783).
  - python3 tools/meson/qemu_test.py --arch aarch64 --build debug --class proc_elf
    and --class ui; python3 tools/meson/qemu_test.py --arch riscv64 --build debug --class proc_elf
    (3-arch parity).
  - Full gate: bash scripts/run_all_classes.sh {x86_64,aarch64,riscv64} debug; on the KVM station
    dispatch and poll with scripts/wait_station.sh 782. Harness appends test_history rows.
- Cross-arch parity: identical C++ path on all arches; elf_loader is arch-neutral. The three
  arches must build and pass proc_elf/ui.
- Expected counts: proc_elf 147/147, ui 83/83 (after #783), elf_shared cases +0 PMM,
  core_sched unaffected.

## SIL 3 / SAFETY RISKS
- [S1] Double-free of golden pages if a non-zero task_refs path also frees: mitigated by the
  strict 1→0 transition guard and immediate Retention{} zeroing; enumerated all free sites
  (abandon, drop) and confirmed unmap_golden only unmaps + drops, never frees.
- [S1] Use-after-free of golden pages still mapped in a live task: impossible by construction —
  task_refs counts live mappers; free only at 0; unmap precedes drop under the same lock.
- [S2] Rerun regression if eligibility check is too strict (e.g. forgetting outcome_task != 0
  keeps never-launched sets; forgetting CLEAN/0 would drop rerun capability): pinned by the
  three new tests and existing rerun_* tests.
- [S2] Exit-order dependency (Step 4): evidence step must confirm note_task_end precedes
  cleanup for clean exits; fallback Step 5 is fully specified.
- [S3] Memory: a CLEAN/0 set whose task is gone still pins golden pages until the next load,
  reset or abandon — documented intended rerun behaviour (bounded: one retained set).
- Rollback: revert the single elf_loader.cpp/.hpp commit; retention reverts to permanently
  retained golden pages (previous behaviour) — no ABI/state migration.

## OPEN QUESTIONS
- none blocking. Evidence step (Step 4 order check) is part of the plan: confirm via
  test_elf_loader/sys_exit call chain or local GDB print at drop_task_ref_locked during
  proc_elf (log the outcome/outcome_task/outcome_code at the 1→0 transition);
  if order is reversed use the Step 5 fallback.
