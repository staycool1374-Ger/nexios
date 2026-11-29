# PLAN-573-POOLS1-ATTRIB: attribute the pools1 `reserve_then_alloc` free-list panic

**Issue:** #573 (F21/R-MEM; A `a004f9753`, B `e51347e0d` landed, audited). **Phase:** attribution only — NO code, test, worktree/main, ROADMAP/BUGS changes.
**Branch:** `main`. **Failing leg:** `build/meson-x86_64-pools1` (`-Dconfig_defs=-DCONFIG_STATIC_POOLS_ONLY=1`), class `memory_static_pools`, test `reserve_then_alloc` (free-list corruption ENSURE/panic). Default leg green 5/5.
**Status:** DRAFT — pending plan audit.

## Suspect (read, not changed)

- `src/kernel/memory/mempool.cpp`: `reserve` :439-456, `pop_block_locked` :174-187 (ENSUREs :178,179), `push_block_locked` :189-203, `restore_pool_meta` :248-288, `init` :57-93.
- `src/kernel/test/test_static_pools.cpp:76-127` + `:56-59` (FROZEN_DENY page-table assert, confounds pre-A controls) — READ-ONLY (QE-owned).
- `src/kernel/test/test_isolate.cpp:1472-1479`, `test_mempool.cpp:79-93`, `src/lib/assert.hpp:46-54`, `src/lib/test.cpp:87-93`, `test_expected_counts.hpp:188-191` (leg-aware 7 pools1 / 5 default).
- 573-A diff: `git show a004f9753 -- src/kernel/memory/mempool.cpp mempool.hpp` (+ `git log -L 439,456` to date `reserve()`); anchors `audits/plan-573.md:9` ("assert/config surface only, zero runtime change"), `report-20261127-573-A-code.md:9` (delta confined to table hoist, values byte-identical).

## Invariants

- INV-R1: free-list chain from `first_free` == `{freed && !pinned}`, acyclic, `free_count` exact, never contains handed-out blocks. ENSUREs :178,179 probe it.
- INV-R2 (suspected violated): `reserve()` pins/clears-freed/decrements but never unlinks `first_free`/predecessor `next` — reserved block stays linked with cleared freed bit.
- INV-R4: all pool mutations under `mempool_lock_`; no new locks/logging in guarded regions by any follow-up fix.
- INV-R5: GDB + existing logs only; no committed instrumentation this phase.
- INV-R7: `reserve()` has no production caller, but `mempool.cpp` is production → any fix needs full plan→audit chain.
- INV-R8: one tree × leg × config per run; recorded tree identity + baked-config check.
- INV-R9: verify `config_defs` + `.baked-test-config-x86_64` after every run; 7-vs-5 count cross-check (5 passed on pools1 = degraded leg, not green).

## Evidence (cheapest first)

1. **Local TCG repro:** `meson setup build/meson-x86_64-pools1 --cross-file cross/x86_64-elf.txt -Darch=x86_64 "-Dconfig_defs=-DCONFIG_STATIC_POOLS_ONLY=1"` + `qemu_test.py --arch x86_64 --build debug --builddir build/meson-x86_64-pools1 --class memory_static_pools`. Extract verbatim panic (P178/P179/P193/P-other), 3 preceding lines, pre-abort pass count. Post-check INV-R9. Budget 1103 ms (735×1.5); panic string terminates the run.
2. **Static A-diff scoping:** per-hunk executable-delta table (constexpr move / static_assert / comment / tool guard / open-code change) + explicit yes/no whether any `reserve`/`pop`/`push`/`free`/`find_owner_pool`/`init` statement differs; `git log -L` dates `reserve()`.
3. **Leg-state capture (GDB, minimal script):** breakpoints `mempool.cpp:440` (RESERVE idx/count/head/free), `:174` (POP head/free), `:447` (scan hit); both legs; `STATUS: GDB-SURVEY` rows. Delivers pool-1 `free_count`/`first_free` at entry + whether `first_free == reserved index`.
4. **Stash control (only if H-A alive):** A-only revert worktree on main (`git worktree add /tmp/nexios-573-ctl main; git -C … revert --no-commit a004f9753`; B stays — pre-A tree `a004f9753^` is confounded by the FROZEN_DENY assert). Cells: main×pools1, A-reverted×pools1, main×default, A-reverted×default. Station only on local NO-REPRO/non-determinism.
5. Max 3 iterations; then Rule-D batch (watchpoints on `pools_[1].first_free`/`free_count`/reserved link word; non-repro = inconclusive).

## Discrimination

| | In-path delta | default | pools1 | A-reverted×pools1 |
|---|---|---|---|---|
| H-A 573-A regression | would need runtime delta (A is constexpr+static_assert only) | green 5/5 | panic (unexplained) | GREEN (falsifies H-A) |
| H-B latent (reserve never unlinks — INV-R2) | none | green only while `first_free` ≠ reserved index (state-gated) | P179, block == lowest freed reserved index | SAME panic/site/index (confirms H-B) |
| H-C stale-next/double-free | none | green | P193 or P178 bogus link | same (distinct from H-B) |

## Verdict + route (falsifiable; name the falsified alternatives)

- **(a)** ⇔ main×pools1 PANIC + A-reverted×pools1 GREEN → dev production fix under fresh plan + full audit (invariant: sizing tables/init byte-identical to `a004f9753^`, hunk named). #573 stays open till that audit approves.
- **(b)** ⇔ A-reverted×pools1 panics identically (expected given plan-573.md:9) → file split-off (`bug`, `kernel:memory`, S2 — S1+sil3 if P193/double-alloc; verbatim panic, INV-R2 mechanism with :439-456 anchors, repro recipe, invariant + QE stub specs) → **#573 closeable** (deltas green both legs).
- **(c)** ⇔ panic needs the double `mark_init_done()` order with identical kernel-side entry state → re-scope to QE leg/order experiment (needs OQ-1 cell QE can only provide); INV-R2 still filed per (b) — (c) explains the gate, not the cause. #573 closeable with re-scope recorded.

## Tests

- Spec-only stubs for QE: `static_pools_mempool_reserve_unlink_invariant`, `mempool_reserve_unlinks_head_block`, `mempool_reserve_then_drain_count`, `static_pools_reserve_rollback_across_isolate` (see planner brief for contracts).
- This phase: `memory_static_pools` both legs + `memory_mempool` (6). No release, no matrix.

## Risks

- [S1] Reserved block reachable on free list → drain trips ENSURE or double-allocates. Attribute + file severity without patching this phase.
- [S1] A-revert worktree must never merge; lives in /tmp, uncommitted, ask before deletion.
- [S2] Leg-identity drift (INV-R9) → verify config_defs + baked config + 7-vs-5 every run.
- [S2] `a004f9753^` control confound → A-only revert is primary; label any `^` cell excluded.
- [S2] GDB perturbs repro → breakpoints over watchpoints; non-repro inconclusive.
- [S2] Shared nolto twin reconfig → restore `-Dconfig_defs=` at phase end, announce it.
- [S3] reserve untracked by ResourceTracker (pre-existing, don't touch). Test-only exemption N/A for later fix.

## Retrieval (check-7)

- `graphify query "STATIC_POOLS_ONLY reserve free-list corruption mempool hoist F21"` → 351 nodes, MemPool/reserve/free oriented (USED).
- `obsidian_search_vault "573 static pools reserve"` → 0 hits (vault gap, recorded).
- `"STATIC_POOLS_ONLY"` → `audits/plan-562.md`, `audits/plan-563.md` (USED: F21/M4 precedent + deny ledger).
- `"mempool"` → pre-546 audit notes only (IGNORED stale).

## Open questions (need ratification)

- OQ-1 (blocks (c) only): can QE run a pools1 variant minus the two `mark_init_done()` tests in class order?
- OQ-2 (blocks #573 close): is deterministic TCG repro + A-revert control sufficient to close #573, or is station confirmation mandatory regardless?
