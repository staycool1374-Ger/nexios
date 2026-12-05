# PLAN: F21 (#573) close-out r3 — verify the landed trio, pin the MemPool *count* bound, make the freeze-deny/validation order twin-consistent, and turn the dead-macro guard into a permanent host fixture (3-arch)

**Issue:** #573 (F21, spec §7.2 / §15, milestone v0.6.1) · labels `feature`, `sil3-relevant`, `kernel:memory`, `microkernel-transition` · lane: developer, branch `main`.

**FINDING THAT SHAPES THIS PLAN (verified in-tree this session):** all three issue-body items are **LANDED and audited** — dead `CONFIG_MEMPOOL_*` (no `#define`, resurrection guard in `tools/check-config.py:311-322`), TCB size pin (`src/kernel/task/task.hpp:1595-1599`), and 14/14 `CONFIG_STATIC_POOLS_ONLY` deny legs in `src/kernel/memory/pmm.cpp:505,740,784,824,866,895,933,969,1010,1295,1336,1372,1413,1450`. Re-implementing them would fork the landed chain (`a004f9753`/`e51347e0d`/`87d1c4cff`/`5c444a51f`/`1b92b6d34`/`bf7fb8c83`). This round therefore owns: (a) a **verification ledger** that reproduces the triad as audit evidence, (b) the two genuinely unlanded F21-family gaps found this session (bitmap-capacity pin; twin deny/validation order split), (c) the still-open close item named in the 2026-11-30 QE comment — a **permanent** check-config dead-name fixture, (d) the QE test spec for the two typed-twin legs.

**Out of scope, cited not absorbed:** #663 (pools1/release verdict parse) and the QE-owned atomic single-write `print_report` in `src/lib/test.cpp`; both gate the #573 *close*, neither belongs in this diff.

## AFFECTED FILES

- `src/kernel/memory/pmm.cpp` — **D3 (only production behavior edit):** hoist the `count == 0 || count > total_pages_` guard above the `#if CONFIG_STATIC_POOLS_ONLY` deny block in `alloc_contiguous()` (:739-748) and `alloc_user_contiguous()` (:968-977), matching the already-correct `_err` twins (:1333/:1410). All 14 deny legs otherwise untouched (verify-only anchors).
- `src/kernel/memory/pmm.hpp` — documentation only: state the validation-before-deny rule and the per-entry deny return/code table on the `freeze_pools()` contract block (:71-79) and the three page/user entry-point doc blocks (:116-141); no signature change.
- `src/kernel/memory/mempool.hpp` — **D2:** introduce `MemPool::kPoolBitmapBits` (public `static constexpr size_t`, value 320) as the single source for the bitmap width; replace the six literal `5`/`320` sites in `Pool` (:140-141 arrays, :93/:99/:105/:111/:116 loop bounds) and `PoolMeta` (:195-196); add the `MemPool::init()` bootstrap-order precondition to the class doc (:144-148).
- `src/kernel/memory/mempool.cpp` — **D2:** add the count-fit `static_assert` beside the existing top-class assert (:50-51), using `kPoolCounts` and `MemPool::kPoolBitmapBits`; **D4:** one `#if CONFIG_STATIC_POOLS_ONLY`-gated `ASSERT(!PMM::is_frozen())` at the head of `MemPool::init()` (:57-59). Table values unchanged.
- `tools/meson/tests/test_check_config_dead.py` — **NEW** host fixture (tooling lane, not a kernel test file): proves all three dead names are hard errors on resurrection, and that the shipping header passes.
- `tests/meson.build` — register the fixture in `host_tests` (:37-47).
- `docs/specs/microkernel-transition.md` — §7.2 F21 status block (:494-501): add the count-capacity pin, the validation-before-deny rule, and the fixture name.
- `docs/specs/configuration.md` — §1.4 MemPool line (:72-73): add the count pin + resurrection-fixture reference.
- **Not touched:** `src/kernel/test/**`, `src/lib/test.c*` (QE/test-tree — dev lane read-only), `src/kernel/task/task.hpp` (landed assert stays byte-identical).

## INVARIANTS & CONCURRENCY BOUNDARIES

- **INV-F21-1 (deny-before-lock):** every one of the 14 deny legs sits *before* `sync::IrqSpinLockGuard lock(pmm_lock_)`. `note_frozen_deny()` therefore never runs with `pmm_lock_` held. Must stay that way in D3: only the argument guard moves, the deny block keeps its position relative to the lock.
- **INV-F21-2 (zero-side-effect refusal):** a denied call returns before tracker/bitmap/counter writes and before `run_oom_handler_locked`.
- **INV-F21-3 (one latch per call):** exactly one `note_frozen_deny()` per entry point. `alloc_page_table` denies *before* `is_table_pool_configured()` and before the `alloc_page()` fallback.
- **INV-F21-4 (freeze idempotency / read discipline):** `g_pmm_frozen` written once under `pmm_lock_` in `freeze_pools()`; deny legs read it pre-lock. Second `freeze_pools()` is a no-op.
- **INV-F21-5 (boot-alloc exemption):** `MemPool::init()` runs at `kernel.cpp:1523` before `reboot_from_table()` freezes pools at `taskdefs.cpp:1016` (single-threaded). D4's `ASSERT` is diagnostic only; the real fail-closed already exists (`PMM::alloc_contiguous` → 0 → `ENSURE(phys != 0)`).
- **INV-F21-6 (NEW — twin consistency):** within a twin pair, argument validation precedes the freeze deny, so invalid input never emits `PMM_FROZEN_DENY`. Violated today by `alloc_contiguous`/`alloc_user_contiguous` (deny-first) vs their `_err` twins (validate-first); D3 removes the split. Colored pairs are deny-first in both halves (consistent), unchanged.
- **INV-F21-7 (table pins):** `kMemPoolMaxBlockSize` == table top class, **and** every `kPoolCounts[i] <= MemPool::kPoolBitmapBits` (new).
- **INV-F21-8 (no drift in default builds):** with `CONFIG_STATIC_POOLS_ONLY == 0` the diff is codegen-neutral; D2 compile-time; D4 inside the flag guard.
- **INV-F21-9 (fail-closed direction):** deny returns 0 on the `uint64_t` path (plus compiled-out-in-release `ASSERT`) and a typed code on the `_err` path; no fall-through to a real allocation post-freeze.

## STEP-BY-STEP CHANGES

1. **Phase 0 — verification ledger (no edits; evidence for the work-begun comment).** Run and paste verbatim: `grep -rn 'CONFIG_MEMPOOL_' src/ tools/ docs/` → 8 hits, zero `#define`; `grep -c 'note_frozen_deny()'` → 14; `grep -c '#if CONFIG_STATIC_POOLS_ONLY'` → 15; `sizeof(TaskControlBlock) <=` exactly 1 hit at task.hpp:1598; deny anchor/return table (see plan); `MemPool::init` 1 caller (kernel.cpp:1523); `freeze_pools()` at taskdefs.cpp:1016. Record: `_err` twins returning USER_OOM/OOM instead of FROZEN_DENY is the accepted S3 from `audits/report-20261118-142140-563-iter2.md` (M5 owns typed denial) — do not retype.
2. **`src/kernel/memory/pmm.cpp` — D3.** In `alloc_contiguous()` move `if (count == 0 || count > total_pages_) return 0;` above the `#if CONFIG_STATIC_POOLS_ONLY` block. Same in `alloc_user_contiguous()`. Leave `_err` twins untouched. No other leg, lock scope, budget check, OOM epilogue, or tracker call touched.
3. **`src/kernel/memory/pmm.hpp` — documentation of the deny contract (no code).** On `freeze_pools()` add: (a) legs refuse before `pmm_lock_` and before any write; (b) validation precedes deny in every twin pair (INV-F21-6); (c) `alloc_page_table` single deny covers pool fast path + `alloc_page()` fallback. On `alloc_page_table`/`_err` state the typed `PMM_ERR_FROZEN_DENY` is deliberate; generic-OOM twins keep codes pending M5.
4. **`src/kernel/memory/mempool.hpp` — D2 single-source bitmap width.** Declare `static constexpr size_t kPoolBitmapBits = 320;` first member of `class MemPool`. Replace `freed_bitmap[5]`/`pinned_bitmap[5]` with `[kPoolBitmapBits / 64]`; six `i < 5` loops with `i < static_cast<int>(kPoolBitmapBits / 64)` (keep `int i`). Byte layout identical. Class doc: `@pre PMM pools not frozen` with boot-anchor citations.
5. **`src/kernel/memory/mempool.cpp` — D2 capacity pin + D4 bootstrap-order assert.** After the top-class `static_assert`, add `constexpr bool pool_counts_fit_bitmaps()` + `static_assert(pool_counts_fit_bitmaps(), …)` (pool 2 sits exactly at 320; 321 would index past the array). Head of `MemPool::init()`: `#if CONFIG_STATIC_POOLS_ONLY` / `ASSERT(!PMM::is_frozen());` / `#endif` with INV-F21-5 comment. No table value changes.
6. **`tools/meson/tests/test_check_config_dead.py` — NEW host fixture.** Stdlib only; accept/ignore harness argv. Baseline `check-config.py` rc 0; per dead name (`CONFIG_MEMPOOL_NUM_POOLS`, `CONFIG_MEMPOOL_BLOCK_SIZES`, `CONFIG_MEMPOOL_BLOCK_COUNTS`) on a temp copy: append `#define`, re-run → rc 1 + exact `"<NAME> is dead (F21)"` on stdout; assert working-tree header unmodified. Print PASS line, exit 0.
7. **`tests/meson.build`** — add `'test_check_config_dead',` to `host_tests`.
8. **Docs.** `microkernel-transition.md` §7.2 (:494-501): append count-capacity pin + validation-before-deny + fixture name. `configuration.md` (:72-73): append resurrection-fixture reference + static_assert pins. Do not alter §7.2 REQUIRED (:489).
9. **Gates:** `tools/meson/build.sh` x86_64/aarch64/riscv64; `check-config.py` rc 0; `validate_style.py` Errors 0; `meson test -C build/meson-x86_64 --suite host`; STATIC_POOLS_ONLY link leg on all three arches.

## TEST STRATEGY

- **New host test (this diff):** `host/test_check_config_dead` — baseline rc 0; per dead name rc 1 + exact message on temp copy; working-tree header unmodified.
- **New QE tests (spec only — testbed hand-off on #573):** `static_pools_free_invalid_count_no_latch` (D3 regression); `static_pools_twin_deny_code_contract` (pins accepted OOM/FROZEN_DENY asymmetry + M5 debt); `static_pools_pool_count_bitmap_bound` (runtime pin, 3-arch). Do not duplicate `freeze_denies_all_pmm_entry_points` — reference it.
- **Existing classes (dev lane):** `memory_static_pools` x86_64 default 7/0 + pools1 9/0; `memory_mempool` 9/0; `memory_pmm` default 31/0 + pools1 23/8 (8 by-design reds); `mem_handover` default+pools1 21/0; `core_memory` 158/0; `selftest` 165/0; aa64+rv64 `memory_static_pools`/`memory_mempool`/`mem_handover` same counts; host suite incl. new fixture. Pools1 QEMU_EXIT/STALL trailer caveat is #663 (cite, don't absorb). One history row per run.

## SIL 3 / SAFETY RISKS

- [S1] Deny-leg regression while touching `pmm.cpp` — mitigation: anchor table asserted before/after, INV-F21-1/2/3 on header, pools1 legs fail loud.
- [S2] Bitmap capacity unguarded (latent; pool 2 exactly 320) — mitigation: single source + static_assert + QE test 3.
- [S2] Freeze-deny telemetry lies about malformed calls (deny-first contiguous twins) — mitigation: D3 hoist + QE test 1; no return changes.
- [S2] `_err` twins generic OOM vs FROZEN_DENY — accepted S3 (M5-tracked); pinned by QE test 2 + pmm.hpp docs; not retyped.
- [S2] Bootstrap-order dependency implicit — mitigation: INV-F21-5 on header + flag-gated ASSERT (D4).
- [S3] Arch-conditional bound drift — mitigation: 3-arch build+link hard gate.
- [S3] Fixture self-mutation — mitigation: tempdir + unmodified assertion.
- [S3] Doc staleness (TCB size numbers) — mitigation: prose bound to assert name.

## RETRIEVAL

- graphify `query_graph "CONFIG_STATIC_POOLS_ONLY frozen PMM deny MemPool pool table TaskControlBlock size"` → USED (communities, entry points); deny/park-lock community + scheduler breadth IGNORED (different concept / no edge).
- graphify shortest_path `MemPool::init → PMM::freeze_pools` (3 hops) → USED (boot-composition contract only).
- graphify get_node `kMemPoolMaxBlockSize` → zero-hit (file-scope constexpr); documented gap, source-anchored.
- vault `CONFIG_MEMPOOL / STATIC_POOLS_ONLY / F21` → USED (plan-562 deny shape, plan-563 twin precedent + order note, plan-573-closeout one-shot check = close item b, plan-573-r2, attribution-573-pools1, design-193-memmgr 14-leg contract); plan-558/604 IGNORED (tombstone precedent, other subsystem).
- Repo reads: issue #573 body + 20 comments, `audits/report-2026-11-14T18-41-49Z-512-547.md` (APPROVED docs-only; F21 is spec requirement), LEARNINGS cautions, full memory TUs, check-config.py, tests/meson.build, test_static_pools.cpp, mem_handover 540-700, memory-testhistory 67-81.

## OPEN QUESTIONS

- **Scope confirmation for D2/D3:** issue body lists only the three landed items; D2/D3 are F21-family hardening found this session. If the owner wants #573 as pure close-out, steps 2-5 drop out and D2/D3 ship as a separate S2 issue — other steps unaffected. Default: include, cite this paragraph in hand-off.
- **Close-gate dependency:** #573 close requires #663 + QE `print_report` + full 2×3 matrix. Dependency recorded; not absorbed.
