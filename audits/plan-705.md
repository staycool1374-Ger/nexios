# PLAN: #705 — boundary user-page restore must never write a frame a live task owns

**Revision r2** (2026-12-15), revised against the plan audit
`audits/report-20261215-140113-plan-705-r1.md` (REJECTED: 1xS1, 5xS2, 5xS3).
Branch main. Pipeline: plan audit -> implementation -> SIL 3 code audit.
Scope: test/harness tree only (`src/kernel/test/test_isolate.cpp`) - no
production file.

## REVISION LOG (r1 -> r2)

| Finding | r2 resolution |
|---|---|
| S1-1 sampler unbounded on corrupted `nu` | Sampler validates `canary_before/after`, `nu == nu_copy` and `nu <= (g_snapshot_size - off_user_page_data())/(8+PAGE_SIZE)` BEFORE walking; on any failure it samples nothing and the existing pool-restore block keeps its `nu = 0` disposition (no copy). |
| S2-1 sweep descend rule | Stated as INV-705-3b and implemented: at every level the child-table frame is checked first; if taken over, the parent entry is cleared and the page is NEVER parsed as a table (it may hold stack bytes). |
| S2-2 huge-leaf predicate | Exact: PDPT PS=1 leaf = `[e & 0x000FFFFFC0000000, +1 GiB)`, PD PS=1 leaf = `[e & 0x000FFFFFFFE00000, +2 MiB)`; overlap iff a skip-list frame lies in the range. |
| S2-3 per-task alias | The sweep runs on the kernel PML4 user half AND on every task's own page table (`get_page_table()`, skipping 0 and the kernel PML4). |
| S2-4 off-x86 gap | Tracked follow-up filed: issue #714 (aarch64/riscv64 sweep). The content-copy guard is arch-neutral and active everywhere. |
| S2-5 capacity | The harness QEMU memory is fixed at 256 MiB (`qemu_test.py` `-m 256M`) = 65536 frames; the skip bitmap holds 131072 frames (2x). An index beyond it panics (fail closed). Skip-list (4096) overflow is recorded in `g_user_page_skip_overflow`; a huge leaf encountered while overflowed panics (fail closed), 4 KiB checks stay exact via the bitmap. |
| S3-1 sample before the drain | Sampling moved to immediately BEFORE the PMM restore block - after `drain_zombie_list()` and the step-7c registry resets. |
| S3-2 SMP assumption | Cited in the sampler comment: the lock-free bitmap reads rest on the spec SMP assumption (AP non-allocating at the boundary, join discipline); the skip bitmap is fully overwritten every cycle (SMP-Q-5/6). |
| S3-3 AP TLB | Disposition documented: CR3 reload flushes the BSP; an AP can only use a cleared entry after switching into a user task, which loads that task's CR3 (full flush); the quiesced AP never runs user code in this window. |
| S3-4 residual wording | Residuals restated: on x86 the kernel PML4 and every task table are swept; remaining is off-x86 (#714) and user->user reuse (content only). |
| S3-5 test mechanics | `[QE]` test specified below with deterministic seam mechanics. |

## CONVICTION (unchanged, measured)

Step 12 "User page content" memcpy'd every captured USER-owned page back by
physical index; a frame captured as a user page was freed after the snapshot
and reallocated as a quarantined AP task's kernel stack (probe:
`dst=0x20F7000` = stack base; base word = SEG_HEAP canary `CANARY_MAGIC ^ 3`
instead of the kernel-stack magic).  Ruled out: stack overflow, kernel-stack
restore memcpy overlap, present-time canary-slot alias, PMM free-bitmap reuse
of the quarantined frames.

## INVARIANTS

- **INV-705-1 (sample before rewind):** skip decisions derive from the live
  owner/allocated bitmaps read after the drain and before the PMM restore;
  never re-read afterwards.
- **INV-705-1b (bounded input):** the sampler walks only a validated list
  (canaries intact, `nu == nu_copy`, list end within the snapshot buffer).
- **INV-705-2 (never write a live task's memory):** a captured page whose
  frame is not allocated+USER-owned at entry is never written back (the
  quarantine-set check stays as an OR-term).
- **INV-705-3 (no stale user mapping):** after the content restore, every
  swept table's entries naming a taken-over frame are cleared.
- **INV-705-3b (do not descend):** a child table that is itself taken over
  is never parsed - the parent entry is cleared.
- **INV-705-4 (bounded, fail closed):** shared sweep visit budget `1<<21`
  (panic on exceed); bitmap capacity check (panic); huge leaf with skip-list
  overflow (panic).
- **INV-705-5 (no layout change):** new state in harness .bss only; the
  snapshot format is unchanged.

## IMPLEMENTED SHAPE (r2)

1. Harness .bss: `g_user_page_skip[1<<14]` (131072 frames), `g_user_page_skip_list[4096]`,
   `_count`, `_overflow`.
2. `sample_user_page_skips()` just before the PMM restore block: validated
   walk; per page `skip = !PMM::is_allocated(phys) || !PMM::is_user_page(phys)`.
3. Step 12: copy skipped when the bit is set or the frame is quarantined
   (one-time log).
4. `sweep_taken_over_user_entries(table, visits)` (x86_64) over the kernel
   PML4 user half and every task page table, CR3 reload when anything was
   cleared (one-time log).

## RESIDUALS

- User frame freed and reallocated as ANOTHER user page: still restored
  (indistinguishable by ownership) - content corruption inside the user
  world, no privilege change.
- aarch64/riscv64 entry sweep: tracked as #714.
- Per-task tables ARE swept on x86; off-x86 they are covered by #714.

## TESTS

- Existing: `smp_sched` 15/15 (x86_64 debug TCG; the guard fires in normal
  runs: `user-page restore skipped ... dst=0x2094000` + `user entries
  cleared ... n=2`).
- `[QE]` new deterministic test (seam-based mechanics): mark a chosen kernel
  frame as taken over through a test-only seam (skip bit + list), fabricate a
  present user PTE mapping that frame in the current PML4, run the sweep, and
  assert (a) the entry is cleared, (b) a negative leg with a live user page is
  left intact, (c) the content copy for a marked frame did not write (poison
  pattern unchanged).  Counts updated.
- aarch64/riscv64 build+link (shared TU; sweep x86-gated).
- Station KVM tally (shape reproducible only there): 15x `smp_sched`, expect
  0 canary panics; skip/sweep rows when the shape fires.

## RETRIEVAL ARTIFACTS (check 7, from the #705 thread comment)

| Query | Tool | Disposition |
|---|---|---|
| "snapshot restore user page content PML4 owner bitmap" | graphify query | used - confirms the snapshot_restore/PMM-owner neighbourhood; ignored Vnode/string/logger noise |
| `path snapshot_restore() -> PMM` | graphify | used - 4 hops, no direct ownership edge (why the writer bypasses PMM) |
| vault "user page restore snapshot" | obsidian | ignored - 0 matches (vault gap; in-tree spec read) |
| vault "SMP-Q" | obsidian | used - SMP-Q-1 is the violated rule |
| vault "quarantine" | obsidian | ignored - mem-mgr/TLB quarantine, different subsystem |
