# SIL 3 CODE AUDIT (r2) — #801 production token-split + target-fallback fix

- Date (UTC): 2026-12-31T13:30:15Z
- Auditor: nexios-audit (read-only)
- Branch: `main`; baseline/HEAD: `dd9bcb6e6e75b9213fd205b69dc0695ca02c998b`
- Patch: `audits/pending_patch.diff` (214 lines, 4 files: `src/kernel/task/scheduler_tick.cpp`, `src/kernel/task/scheduler_dispatch.cpp`, `src/kernel/task/scheduler.hpp`, `docs/specs/scheduler.md`)
- Prior audit: `audits/report-20261231T132809Z-code-801-strict-floor-qe-handoff.md` (REJECTED, single blocking doc finding F1; all code/invariants/process checks green)
- Rejected patch: `audits/rejected_patch.diff` (12 lines, `scheduler.hpp:1057` `@return` 1-for-1 replacement)
- Patch integrity: `git diff HEAD -- <4 files>` compared byte-for-byte to `audits/pending_patch.diff` (`cmp`) → **PATCH_IDENTICAL** (214 lines; includes F1 fix at diff line 65).
- Scope exclusions: `src/kernel/test/*-testhistory.txt` rows (+ untracked `sdf-testhistory.txt`) are test-run evidence only; `graphify-out/*` dirty files and audit artifacts are out of patch scope.

## DECISION: APPROVED

## Finding 1 (blocking in prior audit) — RESOLVED

`audits/rejected_patch.diff` applied verbatim (`git apply --reverse --check audits/rejected_patch.diff` → rc 0).
`src/kernel/task/scheduler.hpp:1057` now reads:

```
    /// @return Next TaskControlBlock, or own_idle() if floored with no target.
```

Contract matches implementation: `next_task()` returns either a selected candidate, the exact `yield_target_id` fallback (`scheduler_dispatch.cpp:97-108`), or `own_idle()` (`:109`); no path returns `nullptr`. `own_idle()` declared at `scheduler.hpp:1633`. Header line count unchanged at 2304 (`wc -l` → 2304); column width 78 ≤ 80.

## Re-verified checks (all pass; current source + artifacts)

- **No other changes vs r1**: rejected patch is the only delta (12 lines, only the `@return` line in `scheduler.hpp`); working-tree diff on the 4 files is byte-identical to `audits/pending_patch.diff`; header hunk `@@ -1051,10 +1051,10 @@` matches the previously audited `@brief` rewrite.
- **Code hunks unchanged**: `scheduler_tick.cpp` (floor only when `!yield_any && current->state == RUNNING`, test harness carve-out, `next_task(next_floor, yield_target)`), `scheduler_dispatch.cpp` (EDF first, floor `break` without dequeue, `find_task(yield_target_id)` predicate with `is_valid`/`in_ready_queue_`/non-EDF/READY-RUNNING/`queue_target`, else `own_idle()`) all match the r1-audited content.
- **Docs alignment**: `docs/specs/scheduler.md` retains required literal `floor = effective_priority(current)` (INV-TICK-FLOOR-1 / INV-801-TOKEN-1 / INV-801-FALLBACK-1 / INV-YIELD-LATCH-1); prior finding F1 was the only doc/code contract gap and is fixed.
- **Debug residue**: added lines in the 4-file diff contain no `printf`/`Logger`/`IPC_SCHED_TRACE`/`TODO`/`FIXME`/`#if DEBUG`.
- **Style**: `python3 tools/validate_style.py --severity error --quiet` → `Files scanned: 572, Total violations: 0, Errors: 0, Warnings: 0`, rc 0.
- **Footprint gate**: `python3 tools/meson/check_footprint.py --root . --manifest tools/meson/footprint-manifest.txt` → `footprint gate OK: files=506 lines=151089 canonical_cpp=155`, rc 0.
- **Test sanctity**: `git status --porcelain src/kernel/test/` shows only `*-testhistory.txt` rows and untracked `sdf-testhistory.txt`; no test source edits. Patch touches only the 4 declared production/doc files.
- **Inherited r1 evidence** (unchanged tree logic): INVs, lock precondition/callers, dequeue symmetry/no-alloc/no-spin, cross-arch parity, token lifecycle, process/retrieval dispositions, D2 verdict, validation logs — all remain valid; no code line other than the `@return` comment changed.

## Limitations
- Auditor is read-only; builds/tests were not re-executed. Evidence is static verification of the current tree plus testhistory/build artifacts already on disk.
- As in r1, `gh api` shell invocation remains denied by the audit permission cage; not needed for this re-audit (no new GitHub evidence required, patch/tree verified locally).
