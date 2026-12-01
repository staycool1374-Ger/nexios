# PLAN: Issue #639 close-out — INV-PMM-1 window-scoped accounting verified in-tree; disposition of every known-red; no residual production code

## AFFECTED FILES
- **None — production code: no change.** `src/kernel/memory/pmm.cpp`, `src/kernel/memory/pmm.hpp`, `src/kernel/vfs/procfs.cpp`, `docs/specs/memory.md` are verified-as-is against the audited patch; nothing is edited by this plan.
- **None — test tree: no change** (`src/kernel/test/**`, `test_expected_counts.hpp` are QE-owned and READ-ONLY in this lane; hand-offs below, no edits).
- `audits/plan-639-closeout.md` — **new**, this plan (the only artifact the dev lane authors).
- Verification sources (read-only): `src/kernel/memory/pmm.cpp:118-211,1055-1074,1225-1286,1486-1503,1611-1623`; `src/kernel/memory/pmm.hpp:183-241,272-279,315-317,345-351,395-399,441-447`; `docs/specs/memory.md:116,137-160`; `src/kernel/vfs/procfs.cpp:842-847`; `src/kernel/memory/mem_pressure_notify.cpp:83-99,101-113`; `src/kernel/test/test_pmm.cpp:245-301`; `src/kernel/test/test_mem_handover.cpp:1013-1091,1634-1653`; `src/kernel/test/test_registry.cpp:520-524,931-932`; `src/kernel/test/test_isolate.cpp:1320-1336`; `src/kernel/test/test_expected_counts.hpp:177-178,312,365-377`; `audits/plan-639-pmm-window.md`; `audits/report-2026-11-29T00-11-23Z-639-plan.md` (APPROVED); `audits/report-2026-11-29T07:49:35Z-639-code.md` (APPROVED, no findings); history files `memory-`/`mem-`/`core-`/`arch-`/`supervisor-`/`cap-testhistory.txt`.
- Retrieval disposition: graphify query "PMM free_pages_ window span waterline" **USED** (PMM/pmm.cpp/free_page/snapshot nodes, no contradicting caller); vault `oom-rt.md` + `memory.md` + `cache-coloring.md` **USED** (waterline/free_pages_ hits); vault `plan-575-pmm-attribution.md` + code report 639 **USED** (attribution OUT≈28210 and approved code verdict); `microkernel-transition.md` **IGNORED** (no #639 surface); GRAPH_REPORT.md not used (query/path sufficed). Graph predates the QE merge; files read as well.

## INVARIANTS & CONCURRENCY BOUNDARIES
- **INV-PMM-1** — `free_pages_ == |{p in [window_base_page_, window_end_page_) : bitmap clear}|` (`pmm.hpp:395-399`, `memory.md:139-140`). Scope note: **production** instants; the test-harness `#197` post-snapshot overlay legitimately holds a constant suite-owned offset (see S2 below and `test_isolate.cpp:1338,1427`).
- **Single derivation** — one in-window census at the end of `init()` (`pmm.cpp:196`) and `init_err()` (`pmm.cpp:1285`), preceded by `free_pages_ = 0` (`pmm.cpp:124,1227`), ordered after kernel/reserved marking, pool placement and the span-end 16-page reserve (`pmm.cpp:182-189,1274-1281`); ENSURE bound `free_pages_ <= window_end_page_ - window_base_page_` (`pmm.cpp:197,1286`) — never relaxed or re-derived by span arithmetic.
- **Lock boundary** — both censuses and every counter mutation run under `sync::IrqSpinLockGuard(pmm_lock_)` (`pmm.cpp:120,1056,1301,1487`); no IRQ-off window widened or split (no code).
- **Reject-before-mutate ordering** — window guard precedes `handover_owns()` and precedes any `bitmap_clear` / `++free_pages_` / `track_pmm_free` (`pmm.cpp:1061-1074`, `pmm.cpp:1491-1501`): rejects are fail-closed **and** tracker-neutral; double-free cannot inflate (`bitmap_test` gate).
- **Oracle call context** — `recount_free_pages_in_window()` is O(window), lock-free, holds no lock, must be called only with `pmm_lock_` held or IRQ-masked/quiesced, never on an allocation/reclaim path, not WCET-budgeted (`pmm.hpp:345-351`); **zero production callers** (test-only).
- **Snapshot symmetry** — `free_pages_ref()` is captured/restored with both bitmaps (`test_isolate.cpp:465-466,1334-1336`), so INV-PMM-1 survives rewind by construction.
- **Waterline single-unit ratio** — baseline and current are both `free_memory()` == window bytes (`mem_pressure_notify.cpp:87-99`); the ratio must never be re-mixed with `total_memory()` (span).
- **No dynamic allocation / no new RT-path work** — no code added to any allocation, reclaim, or timer path.
- **Test-history discipline** — exactly one row per test invocation, written by the sanctioned harness/`test_history.py`; no manual editing of per-prefix files.

## STEP-BY-STEP CHANGES
1. **No production edit.** Do not touch `pmm.cpp`, `pmm.hpp`, `procfs.cpp`, `memory.md`, `kernel.cpp`, `scheduler_budget.cpp`, or any `src/kernel/test/**` file. If any verification below fails, HALT and open a bugfix cycle (plan → audit) instead of amending #639.
2. **Re-confirm the landed fix in the current tree** by reading (not editing) the seven census/reject/oracle/contract sites and recording the file:line set that matches the audited patch exactly: census `pmm.cpp:196` + `:1285`, zeroing `:124` + `:1227`, ENSURE `:197` + `:1286`, `free_page` guard `:1058-1062`, `free_page_err` guard `:1489-1497`, oracle `pmm.cpp:1611-1623` + `pmm.hpp:345-351`, contracts `pmm.hpp:183-241`, spec `memory.md:137-160` (+ `:116` §4 pointer), procfs comment `procfs.cpp:842-847`. Any divergence = HALT, no close.
3. **Confirm the QE layer is the merged layer** (read-only): `test_pmm.cpp:245-258` (lockstep counter/recount), `:269-286` (out-of-window reject incl. double-free), registered `:299-300`; `test_mem_handover.cpp:1013-1091` (window-derived `kDrainCap` `:1044-1045`, oracle/counter delta asserts `:1086-1091`), supervisor/recv/seam legs `:1647-1653`, 20 registrations `:1634-1653`; `test_isolate.cpp:1320-1326` (#640 supervisor slot reset); expected rows `test_expected_counts.hpp:177-178` (`memory_pmm` 11 = the pmm subset, `mem_handover` 20).
4. **Push check (blocking, non-code).** `8a0893174` (QE merge) and `db86620ce` (HEAD) are **not reachable on `origin/main`** (remote tip `edbb384503`, 2026-11-29T16:30Z). Push the local commits before posting closure evidence, and cite only pushed SHAs. **Requires explicit operator push approval** (standing rule: never push without approval) — request it, do not push unilaterally.
5. **Run the minimal station gate on the merged tree** (per BRIEFING §6), one class per invocation, each writing its own history row; record `PASSED/FAILED/TIME` verbatim:
   - `--arch x86_64 --build debug --class memory_pmm` → expect **31/0** (11 pmm + 20 mem_handover; `test_registry.cpp:520-524`).
   - `--arch x86_64 --build debug --class core_memory` → expect **158/0** (`test_expected_counts.hpp:312`).
   - `--arch aarch64 --build debug --class memory_pmm` → expect **31/0** (window base `0x40000`).
   - `--arch riscv64 --build debug --class memory_pmm` → expect **31/0** (window base `0x80000`).
   - Optional (budget allowing): aarch64/riscv64 `core_memory`.
   - Treat `[TCOUNT] MISMATCH class=memory_pmm expected=11 actual=31` as **WARN, not failure** (`test_expected_counts.hpp:365-377`) — note in hand-off (step 8), do not "fix" from this lane.
6. **Capture the debug census row per arch** from each run log — `[PMM] span=… window=[base,end) window_free=… out=…` (`pmm.cpp:198-211`) — and record per arch: `window_base_page != 0` off-x86, `window_end - window_base <= HHDM_WINDOW_SIZE/PAGE_SIZE`, `out` within 2 pages of attribution OUT (~28210/28212 on x86 `-m256M`).
7. **Disposition the last unexplained red row.** `memory-testhistory.txt:80` records `2026-11-30 07:28:44 memory_pmm PASSED: 19 FAILED: 8` on the **pre-merge 27-test composition**. If step 5's `memory_pmm` leg is green (31/0), record as superseded with cause: pre-merge composition = stale QE expectations + M5 supervisor slot occupancy (`#640`), both since resolved. If red, **do not close** — open a bugfix issue and start the bugfix sequence.
8. **Post QE hand-off items on #639 (comment only):** (a) `test_expected_counts.hpp:177` `memory_pmm` row is 11 while group registers 31 → QE owns a 31 row or split-class row; (b) off-x86 runs recorded without arch marker → QE should append arch-tagged rows; (c) QE to confirm post-#640 `mem_handover` supervisor legs (20/0 ×5) as closure re-gate.
9. **File tracking issues (paperwork only, no code):** (a) S3 docs-truth — `memory.md:139-140` states INV-PMM-1 "at every instant" while the `#197` post-snapshot overlay makes absolute counter==recount false **in test mode** (constant delta 2); record production-only scope (dev ruling QE asked for 2026-11-29T12:36Z), (b) S2 owner decision — `Scheduler::init_memory_budget` remains span-based (`kernel.cpp:1385`, `scheduler_budget.cpp:32-35`) → file window-page follow-up or record accept-with-rationale.
10. **Post the closure-evidence comment** after step 5 green + step 4 pushed; state explicitly: no residual dev code work, QE re-gate satisfied by recorded rows, close owner = issue owner after QE ack. Do not close the issue from this lane.

## TEST STRATEGY
- **New tests: none.** All coverage QE-owned and merged. No test code, no stubs from this lane.
- **Classes (step 5):** `memory_pmm` (x86_64/aa64/rv64) — census counter + out-of-window reject + oracle + waterline trip together (11 pmm + 20 handover); `core_memory` (x86_64) — pressure/waterline + handover consumer legs at 158 expected.
- **Re-run justification:** fix-commit gates (11-29) predate the QE merge; newest `memory_pmm` row (`19/8`, 11-30) is red on a composition that no longer exists; post-merge greens exist only for constituents separately; merged `memory_pmm` group (31) + both off-x86 census legs have **no recorded row** — four runs required.
- **History-row discipline:** one row per invocation, auto-appended; off-x86 rows get `STATUS: arch-aarch64/riscv64` suffix via `test_history.py`. No row for a run with no summary (`PASSED: 0 FAILED: 0` + `STATUS: TIMEOUT|PANIC`).
- **Closure-evidence comment content:** baseline `e6690b561`; fix `130b4fea3` (INV-PMM-1 census, reject-before-mutate, oracle, contracts, `memory.md` §5.1, procfs comment-only); QE `5c2e0aafd` + `cf4f30e08` + `cf81fc5ad` + `5dabbaa76` merged via `8a0893174`; `#640` seam `158d0671d2`; audits `plan-639-pmm-window.md` + `report-2026-11-29T00-11-23Z-639-plan.md` + `report-2026-11-29T07:49:35Z-639-code.md`; known-red disposition table; QE findings closed; fresh gate rows + `[PMM]` census rows; residual = zero production code + two tracking items; waterline truthful; close owner = issue owner after QE ack.
- **Style:** no code change → no `check-style` gate owed; step 9 docs issue re-enters plan→audit if ever implemented.

## SIL 3 / SAFETY RISKS
- [S1] **Closing on an unexplained red row** — `memory-testhistory.txt:80` (`19/8`) has no live-tree conviction — mitigation: step 5 re-run + step 7 disposition; red ⇒ no close, bugfix cycle.
- [S1] **Evidence cites unpushed commits** — `8a0893174`/`db86620ce` absent from `origin/main` — mitigation: step 4 push first (with explicit operator approval), cite only pushed SHAs.
- [S2] **Spec truth vs test-mode reality** (`memory.md:139-140` "every instant" vs `#197` overlay delta 2 in-suite) — mitigation: step 9(a) records production-only scope.
- [S2] **Waterline semantics changed** (baseline shrinks; trips fire at different absolute free count; QE re-pinned) — mitigation: step 5 legs cover the trip; no suppression added.
- [S2] **Rejected-band stranding** (tightened `free_page` bound rejects upper band; safe: all alloc paths hand out window pages, audit-verified) — mitigation: no code change; future alloc-scan edits re-open audit.
- [S2] **`init_memory_budget` still span-based** (over-permissive off-x86, fail-closed by PMM + rollback) — mitigation: step 9(b) tracked decision.
- [S2] **Stale expected-count row masks drift** (`memory_pmm` 11 vs actual 31 = WARN only) — mitigation: step 8(a) QE hand-off.
- [S3] **Off-x86 rows untagged** — mitigation: arch-tagged rows (step 5/8b).
- [S3] **procfs split comment-only** (`MemTotal` span vs `MemFree` window) — note residual; optional follow-up.
- [S3] **Oracle misuse surface** (public O(window) lock-free oracle, zero production callers) — future production caller needs lock/IRQ contract.

## OPEN QUESTIONS
- **Close now or wait for QE re-gate?** Recommendation: dev re-runs the four legs (step 5) so close does not depend on another lane's queue; QE acks post-#640 rows before owner closes.
- **Overlay ruling form:** file S3 docs-scope issue (recommended) vs 2-line §5.1 micro-patch (re-enters plan→audit chain).
- **`init_memory_budget` ownership:** file window-page follow-up (recommended) vs accept-by-design on #639.
- **Push approval:** step 4 requires explicit operator push approval — will request separately; nothing is pushed unilaterally.
