# PLAN: #781 — FD-slot accounting: one track_fd_add per newly occupied slot (dup2/fork_copy/dup share path)

Scope: DEV lane, production only. Branch \`main\`. Fixes negative OpenFDs deltas
(\`process_clone_pipe_fd_refcount [LEAK: OpenFDs -2]\`, \`libc_verify_* -2 FD\`) by making
\`cap::fd_share()\` the single accounting point for a slot that transitions unused→used.
No test edits (src/kernel/test is QE-owned). 3-arch neutral (no arch code touched).

Retrieval artifacts (audit check 7):
- graphify query: "ResourceTracker track_fd_add OpenFDs accounting FdTable alloc dup2 fork_copy"
  (used: FdTable/ResourceTracker/fd_share/fd_fork_copy neighbourhood; confirmed fd_share is the
  only shared writer into a fresh slot; ignored: libc dup() wrapper — it routes to SYS_DUP).
- graphify query: "ElfLoader retention_ take_completed unmap_golden task_refs retained"
  (used: cross-check that destroy_completed_tcb's fd_release_noref pairs with fd_open_std_tty's
  alloc-side add; ignored: rerun internals — #782 scope).
- graphify query: "FrameUserMap preallocate_user_window ..." and "ProgramRegistry ... Shell cmd_set
  cmd_shift SYS_FRAME_MAP" (used: confirmed no FD-accounting relation; ignored for this plan).
- obsidian search_vault(vault=jarvis) "ResourceTracker OpenFDs leak audit", "elf retention rerun
  golden", "preallocate user window SDF PD frame map": 0 matches (vault has no notes for these
  subsystems); source files read as authoritative per staleness doctrine.

## AFFECTED FILES
- src/kernel/cap/cap.cpp — \`fd_share()\` (line 1276): account a newly occupied destination slot
  (track_fd_add exactly once on the unused→used transition); \`fd_local_dup2()\` (lines 1478-1497):
  stop pre-setting \`used = true\` before \`fd_share()\` (it would hide the transition).
- src/kernel/cap/fd_table.hpp — doc comment on \`fd_share\` (ownership/accounting contract).
- (click/verify only, no edit) src/kernel/syscall/syscall_handlers_fs.cpp:589-591 (\`sys_dup2\`
  already frees the target before share; its trailing \`used = true\` becomes a no-op),
  src/kernel/cap/cap.cpp:1365-1373 (\`fd_fork_copy\`), 1464-1476 (\`fd_local_dup\`),
  src/kernel/test/test_vfs_fixture.hpp:156 (\`open_into_task_fd\` — QE-owned, fixed implicitly).

## INVARIANTS & CONCURRENCY BOUNDARIES
- INV-FD-ACC-1: every used \`FileDescription\` slot contributes exactly one \`track_fd_add()\`
  over its lifetime and exactly one \`track_fd_remove()\` at release (fd_release /
  fd_release_noref). \`fd_share()\` adds iff \`dst.used\` was false **before** the struct copy.
- INV-FD-ACC-2: no double-add. Callers that allocate via \`FdTable::alloc()/alloc_err()\` get the
  add there (used=true) and \`fd_share()\` then sees used==true → no second add. Verified callers:
  \`fd_local_dup\` (1464), \`sys_dup\` (syscall_handlers_fs.cpp:488), \`fd_pipe_create\` (cap.cpp:1255),
  \`fd_open_std_tty\` (cap.cpp:1595), timerfd alloc (syscall_handlers_posix_time.cpp:435/470),
  tests test_vfs_srv.cpp:1317/1879 (alloc then fd_share).
- INV-FD-ACC-3: all new-slot sites without alloc get the add via fd_share: \`sys_dup2\`
  (frees target → used=false → share adds), \`fd_local_dup2\` (after fix, same shape),
  \`fd_fork_copy\` (fresh child table → used=false → adds), and the QE fixture
  \`open_into_task_fd\` (frees target, then shares) — removes the -1/call residual without any
  test edit.
- INV-FD-ACC-4: \`fd_share\` is called with the destination slot already free at every call site
  (existing contract: free/check first). No lock changes: all sites already run in the caller's
  context with the fd_table owned by the task (no new IrqGuard needed; fd_table is not shared
  across tasks except via fork copy, which writes the child's freshly built table).
- INV-FD-ACC-5: ResourceTracker calls are debug-only no-ops in release (inline stub) — release
  control flow unchanged (CODING_STYLE §6 Debug/Release parity).
- ResourceTracker accounting: expected net zero delta for every class; no counter may go negative
  (track_fd_remove clamps at zero, so under-count shows as negative delta — the observed symptom).

## STEP-BY-STEP CHANGES
1. src/kernel/cap/cap.cpp \`fd_share()\` (~line 1276): capture \`const bool dst_was_used = dst.used;\`
   before \`dst = src;\`. After the copy, if \`!dst_was_used\` set \`dst.used = true;\` and call
   \`kernel::test::ResourceTracker::instance().track_fd_add();\`. Keep the existing pipe/timerfd/vfs
   ref bumps unchanged and in the same order (accounting has no failure path).
2. src/kernel/cap/cap.cpp \`fd_local_dup2()\` (lines 1478-1497): delete the early
   \`table.fds[new_fd].used = true;\` at line 1495 that currently precedes \`fd_share()\`; call
   \`fd_share(*src, table.fds[new_fd])\` while the slot is still unused, then set
   \`table.fds[new_fd].used = true;\` after it (redundant with the copy but explicit). Keep the
   \`if (table.fds[new_fd].used) return -9;\` guard.
3. src/kernel/syscall/syscall_handlers_fs.cpp \`sys_dup2()\` (589-591): no functional edit needed
   (free → used=false → fd_share adds → trailing used=true is a no-op). Add a one-line comment
   "accounting: fd_share adds on the unused→used transition" for audit clarity.
4. src/kernel/cap/cap.cpp \`fd_fork_copy()\` (1365-1373): no edit required (fresh table); add a
   one-line comment referencing INV-FD-ACC-1.
5. src/kernel/cap/fd_table.hpp: extend the \`fd_share\` doc comment: "marks @p dst used; calls
   track_fd_add only when @p dst was previously unused".
6. Run \`graphify update .\` after the edit (AGENTS graphify rule).

## TEST STRATEGY
- New tests (stub-first, QE implements on testbed — dev proposes names only, no src/kernel/test edit):
  - \`fd_local_dup2_zero_delta_accounting\`: alloc a pipe, \`fd_local_dup2(fds[0], 5)\`, close both,
    assert ResourceTracker zero delta (would fail -1 pre-fix).
  - \`fd_fork_copy_zero_delta_accounting\`: parent pipe + clone child, close child fds, close
    parent fds, cleanup both → zero delta (covers \`process_clone_pipe_fd_refcount\` shape).
  - \`fd_share_used_slot_no_double_add\`: alloc slot via \`FdTable::alloc()\` then \`fd_share\` into it,
    close → zero delta (pins INV-FD-ACC-2).
- Existing classes to run (local TCG, build then run):
  - \`python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class proc_elf\`
    (pre-fix 111/147; expected 147/147 — fixes process_clone_pipe_fd_refcount and libc_verify_* -2FD).
  - \`python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class ui\` (expect 83/83;
    FD regression guard for shell_spawn tests).
  - \`python3 tools/meson/qemu_test.py --arch aarch64 --build debug --class storage\` (expect 93/93
    once #784 is in; FD part must show 0 new FD deltas).
  - \`python3 tools/meson/qemu_test.py --arch riscv64 --build debug --class proc_elf\` (3-arch parity).
  - Full gate: \`bash scripts/run_all_classes.sh x86_64 debug\` then aarch64/riscv64; on KVM station
    dispatch and poll with \`scripts/wait_station.sh 781\`. Append each class row via the harness
    (test_history auto).
- Cross-arch parity: change is in arch-neutral cap code; all three arches must build and the
  classes above must run green. No arch-visible behaviour change.
- Expected counts: proc_elf 147/147, ui 83/83, storage 93/93, capability 209/209 (once #783(e)
  is QE-fixed; the FD portion must be delta-free here).

## SIL 3 / SAFETY RISKS
- [S1] Double-count if any caller shares into an already-used slot without freeing: tracked slots
  would over-count and later under-count, masking real leaks — mitigated by INV-FD-ACC-1 (add only
  on false→true) and pinned by \`fd_share_used_slot_no_double_add\`; audited every \`fd_share\` call
  site (7 total, all free-first or fresh-slot).
- [S1] Missed site leaves a slot counted twice or zero: mitigated by the transition-based rule —
  no site can add except through fd_share/alloc, and \`.used = true\` direct writes were enumerated
  (cap.cpp 1226/1244 are pipe-slot structs, posix_time 405/526 are timer slots,
  syscall_handlers_posix_time 445/479 follow alloc()).
- [S2] \`fd_local_dup2\` ordering change: the early \`used=true\` was masking the transition; the
  post-share \`used=true\` keeps the invariant for readers that assume it. No failure path added
  (share is void, cannot fail).
- [S3] Accounting lives in debug-only ResourceTracker; release behaviour identical (stub inlines).
- Rollback: single commit touching cap.cpp (+ comment in fd_table.hpp); \`git revert\` restores
  behaviour exactly (no state migration, no ABI change; FileDescription layout untouched).

## OPEN QUESTIONS
- none (blocking); note: QE-owned fixture \`open_into_task_fd\` is corrected implicitly by this
  production change — no test-tree handoff needed for #781.
