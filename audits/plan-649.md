# PLAN: #649 — size the Scheduler admission budget from the PMM window capacity (INV-PMM-1 alignment)

Source: planner subagent (dev-lane pipeline: plan → plan audit → implement → code audit).
Investigation read-only; no source or test file changed.

**Objective.** `Scheduler::init_memory_budget()` must be initialised from the
drainable PMM window page count (`PMM::window_capacity_pages()`), not from the
boot `mem_size / PAGE_SIZE` span, so the `create()`-time admission gate
(`CONFIG_MEMORY_BUDGET`, oom-rt.md §2) reports headroom the allocator can
actually drain after INV-PMM-1 (#639) scoped free/free-list accounting to the
window.

**Scope in.** `kernel.cpp` call site, one O(1) PMM geometry accessor, doc truth
in `pmm.hpp`/`scheduler.hpp`/`scheduler_budget.cpp`/`nexios_config.h`,
`docs/specs/memory.md` §5.1 + `docs/specs/oom-rt.md` §2, this artifact.
**Scope out.** No PMM accounting/geometry change, no budget-model change (stays
capacity-based), no ResourceTracker, no `CONFIG_*` default, no `src/kernel/test/**`
or `src/lib/test.*` or initrd/test-count edits (testbed lane owns tests), no
#648, no #650-#654.

**Root cause.** kernel.cpp:1385 passes `mem_size / arch::PAGE_SIZE` — the bitmap
span. Off-x86 the span includes (a) the hole below the RAM base
(`arch::RAM_BASE_FALLBACK` = 0x40000000 aarch64, 0x80000000 riscv64,
`src/lib/constants.hpp:55-59`) and (b) every byte past the 128 MiB HHDM window
(`arch::HHDM_WINDOW_SIZE`, constants.hpp:49) — while PMM only drains
`[window_base_page_, window_end_page_)` (`compute_window_pages`, pmm.hpp:257-269;
frozen in `PMM::init` at pmm.cpp:126-128). With the harness `-m 256M` on all
three arches (qemu_test.py:175/191/209/228/247) the budget over-reports by ~2×
on x86_64 (65536 vs 32768 pages), ~10× on aarch64 (327680 vs 32768) and ~18× on
riscv64 (589824 vs 32768). The gate therefore never binds before PMM exhaustion;
it only fails closed later via `PMM::alloc_*` returning 0 + create() rollback —
admission control degrades to post-hoc failure, and the #639 consumer note
(memory.md:156-160) is contradicted at the only production consumer of the span.

## CANDIDATE SHAPES & DECISION

| Shape | Change | Tradeoff | Audit / S1 impact |
|---|---|---|---|
| **A (recommended)** new `PMM::window_capacity_pages()` + call-site use | +9 lines pmm.hpp (inline, underflow-safe), 1 line at kernel.cpp:1385, docs | reads exactly the geometry `PMM::init` computed → no drift possible; adds one public O(1) getter | Drift-proof, single call site, no ordering risk (init is already below `PMM::init`). S1 = budget shrink → possible boot denial (see Safety). |
| A2 init from `PMM::free_memory()/PAGE_SIZE` | 1 line | "exact" free count | **Rejected:** handover frames are already marked allocated at freeze (memory.md §6.1), so `apply_boot_handover()` (taskdefs.cpp:1020) would double-subtract → under-permissive denial. Changes the accounting model. S1 risk. |
| B accept-by-design (doc only) | 2 spec notes + owner waiver | zero code risk | **Rejected:** leaves oom-rt.md §2's admission contract 2-18× overstated, needs an explicit "over-permissive by design" waiver on a SIL3-relevant gate, and discharges no proof obligation; the S2 stays open. |
| C derive at call site via `PMM::compute_window_pages(mem_size, ram_base)` | 3 lines kernel.cpp + own guard | no new public API | Behaviourally identical to A, but duplicates the geometry derivation in kernel.cpp (two inputs must keep tracking pmm.cpp:126) and needs a second underflow guard → drift surface. **Fallback** if the auditor rejects growing the PMM public surface. |

**Decision: A.** Fail-closed ordering, drift-proof source, smallest diff, and the
sizeof-style "one owner" rule keeps geometry in PMM.

## AFFECTED FILES
- `src/kernel/memory/pmm.hpp` — add `window_capacity_pages()` beside `window_base_page()`/`window_end_page()` (after line 278); doc: boot-init consumer, O(1), valid only after `init()`, underflow-safe.
- `src/kernel/kernel.cpp` — replace the span argument at 1385 with `PMM::window_capacity_pages()`; rewrite the 1380-1386 rationale comment; optional `CONFIG_DEBUG` evidence row (step 9).
- `src/kernel/task/scheduler.hpp` — 1042-1044 + 1052-1056 doc truth (window capacity; param rename `total_pages`→`window_pages`).
- `src/kernel/task/scheduler_budget.cpp` — 32-35 param rename + comment; body (relaxed store) unchanged.
- `src/kernel/nexios_config.h` — 1185-1189 `CONFIG_MEMORY_BUDGET` doc: sized from window capacity (INV-PMM-1, #649).
- `docs/specs/oom-rt.md` — §2 (lines 19-21 diagram, 32-34 bullets).
- `docs/specs/memory.md` — §5.1 one additive consumer bullet (lines 139-140 untouched, #648 owns them).
- `audits/plan-649.md` — this artifact; the pairing report is auditor-owned (`audits/report-<ts>-649-plan.md`).
- Not touched: `src/kernel/test/**`, `src/lib/test.hpp`/`test.cpp`, initrd test configs, `test_expected_counts`, `tools/**`, build files, other specs, `src/services/**`.

## INVARIANTS & CONCURRENCY BOUNDARIES
- **INV-A (#649, new):** `Scheduler::memory_budget_pages_` is initialised once, at boot, from `PMM::window_capacity_pages()`, never from the bitmap span / `total_memory()`. It remains a **capacity bound on drainable pages**, never a free-page count.
- **INV-B (ordering):** the init runs after `PMM::init()` (kernel.cpp:1371) has frozen `window_base_page_/window_end_page_`; before that both are `constinit 0` → capacity 0 → every `create()` denied (fail-closed). Enforced by same-function placement immediately below `PMM::init` + comment; `init_memory_budget` has exactly one call site (grep-verified).
- **INV-C (underflow safety):** `window_capacity_pages()` returns 0 when `end <= base` — the raw `end - base` can never wrap into a ~2^64 budget that disables the gate.
- **INV-D (§11.6 atomics):** init stays a boot-time single-threaded `__ATOMIC_RELAXED` store (scheduler_budget.cpp:34); `reserve_memory_pages` keeps its CAS loop, `release` its fetch_add. No new shared state, no new lock, no widened critical section, no ISR reachability, no new ordering.
- **INV-E (single ownership):** window geometry stays owned by PMM (`compute_window_pages`); the capacity derivation lives next to it in `pmm.hpp`. `kernel.cpp` holds no second copy of the formula and no `HHDM_WINDOW_SIZE` arithmetic.
- **INV-F (no debug/release divergence, §6):** the only conditional is the `CONFIG_DEBUG` boot row; it logs, never branches logic, and the budget value is identical in both builds (precedent: pmm.cpp:198-211).
- **INV-G (#563 handover):** `apply_boot_handover()` keeps subtracting handed-over pages from a capacity-based budget. Handover frames are marked allocated in the bitmap (memory.md §6.1), so a free-count-based init would double-subtract — this is why INV-A keeps the capacity model.
- **Resource/RT:** no new resource type, no `track_*` change, no allocation, no RT-path work; the getter is inline O(1) and consumed once at boot.

## STEP-BY-STEP CHANGES
1. `pmm.hpp` (after `window_end_page()`, line 278): add
   `static uint64_t window_capacity_pages() noexcept` with doc block — "Allocatable-window capacity in pages (INV-PMM-1). Boot-init + diagnostic consumer; O(1), read-only; valid only after `init()` froze the geometry; returns 0 for an empty window (fail-closed, underflow-safe)." Body: `return window_end_page_ > window_base_page_ ? window_end_page_ - window_base_page_ : 0;`
   Do **not** change the `window_base_page()/window_end_page()` docs (they stay diagnostic/test-only — no doc-lie).
2. `kernel.cpp` 1380-1386: replace the whole comment + call block, keeping the `#if CONFIG_MEMORY_BUDGET` guard, with: comment stating (a) #20/#649 rationale — size from the drainable window capacity, not the `mem_size` span; (b) x86_64 span exceeds the 128 MiB HHDM window under the harness (2×), off-x86 adds the hole below the RAM base and the non-HHDM tail (10-18×); (c) the residual in-window overcount (kernel image, bitmaps, page tables) is harmless because PMM alloc stays the hard gate with budget rollback; then
   `kernel::Scheduler::init_memory_budget(kernel::PMM::window_capacity_pages());`
   Arch-neutral (no `#if defined(CONFIG_ARCH_*)`) → 3-arch parity by construction.
3. `scheduler.hpp` 1042-1044: doc → "Initialises the global memory budget from the drainable PMM window capacity (INV-PMM-1, issues #20/#649). Call once after `PMM::init`; a capacity of 0 denies every admission (fail-closed)." Rename the parameter `total_pages` → `window_pages`.
4. `scheduler.hpp` 1052-1056 (`apply_boot_handover`): doc → "The budget was initialised from the window capacity (#649), not the bitmap span; handed-over frames are already out of the allocatable set, so this stays the only explicit handover adjustment. Underflow-clamped."
5. `scheduler_budget.cpp` 32-35: rename the parameter to `window_pages`; comment → "Boot-time single-threaded init from `PMM::window_capacity_pages()` (issue #649); relaxed store (issue #375)." Body unchanged (one `__atomic_store_n`).
6. `nexios_config.h` 1185-1189: doc tail → "…sized at boot from the drainable PMM window capacity (INV-PMM-1, issue #649) via `Scheduler::init_memory_budget`; per-task 0 == unlimited."
7. `docs/specs/oom-rt.md` §2: diagram line 20-21 → `init_memory_budget(PMM::window_capacity_pages())  (drainable window capacity after PMM::init — INV-PMM-1, issue #649, kernel.cpp:1385)`; bullets 32-34 → "default 1, sized at boot from the window capacity, never the span; the gate cannot exceed what PMM can drain, and the residual in-window overcount (kernel image/bitmaps) is bounded and backstopped by the PMM hard gate + create() rollback."
8. `docs/specs/memory.md` §5.1: append one bullet after line 160 — "- **Admission-budget consumer (#649):** `Scheduler::memory_budget_pages_` is sized once at boot from `PMM::window_capacity_pages()` (= `window_end_page_ − window_base_page_`), never from `total_memory()`/the span. It is a capacity bound on drainable pages, not a free count; `PMM::alloc_*` remains the hard gate." Do not edit lines 139-140.
9. `kernel.cpp`, immediately after the init call, inside the same `#if CONFIG_MEMORY_BUDGET`: `#if defined(CONFIG_DEBUG)` one `Logger::info("[BUDGET] window_pages=%lu span_pages=%lu", …)` row (capacity, `mem_size / arch::PAGE_SIZE`). Ship as its **own commit** so it can be dropped alone if a serial/E2E gold trips. If the auditor prefers zero new boot output, drop this step; evidence then rests on the existing `[PMM] span=… window=[a,b) window_free=…` row plus the capacity arithmetic.
10. `git diff main -- <files>` self-review with these greps reported in the log: `init_memory_budget` (1 call site), `window_capacity_pages` (definition + 1 call), `total_pages` gone from the scheduler TU, `CONFIG_ARCH_` absent from the diff, `mem_size`/`ram_base` still feeding only `PMM::init`.
11. Gates: per-arch build+link (`tools/meson/build.sh` or the qemu_test build leg), `make check-style` → **Errors 0** (warnings non-blocking but no new error class), then the class matrix below.
12. On green: `graphify update .`; commit with `fixes #649`; post boot rows + class counts + audit report path on the issue; run the code audit on `git diff main -- …` (patch protocol, not pasted contents).

## TEST STRATEGY
- **New tests (QE-owned, testbed lane — dev writes none; stub-first for QE):**
  1. `pmm_window_capacity_pages_matches_geometry` — `window_capacity_pages() == window_end_page() - window_base_page()`, `> 0`, and `== 32768` on the debug harness (128 MiB / 4 KiB); off-x86 the same value with base 0x40000/0x80000.
  2. `admission_budget_window_scoped` — at class entry `remaining_memory_budget() > 0` and `<= PMM::window_capacity_pages()`; off-x86 additionally `remaining_memory_budget() << PMM::total_memory()/PAGE_SIZE` (proves the span is not the source).
  3. `admission_budget_capacity_anchor_roundtrip` — `reserve(capacity+1)` false + counter unchanged; `reserve(avail)` → 0; `release(avail)` → exact restore (capacity-anchored extension of `admission_verify_budget_exhaustion_roundtrip`).
- **Existing classes to run (dev lane, no edits):**
  - x86_64 **debug**: `scheduler_budget`, `sched_admission`, `sched_admission_verify`, `memory_pmm`, `mem_handover`, `core_memory`, `core_sched`, `core_task`, `selftest`; final aggregate `all`.
  - x86_64 **release**: `core_memory`, `selftest` (release leg = TF_RELEASE subset per `tools/test-policy.tsv`).
  - aarch64 **debug**: `memory_pmm`, `core_memory`, `selftest` (brings `arch_aarch64`, `memory_page_tables`, `memory_vmm`, `hal_timer`).
  - riscv64 **debug**: `memory_pmm`, `core_memory`, `selftest`.
  - Rationale: `scheduler_budget`/`sched_admission*` are the direct consumers of the changed value; `memory_pmm`/`mem_handover` prove the geometry source; `core_memory`/`core_sched`/`core_task` cover boot allocation and create/fork charging; `selftest` exercises `admission_boot_selftest`'s budget arm (`avail != 0`) on every arch.
- **Flake / evidence rules:** one `test_history.py` row per class run (never hand-filled). On `RESULT: TIMEOUT`/`QEMU_EXIT` with no FAIL: one retry on the **identical binary**; only a PASS there counts as `STALL-RECOVERED`. A genuine FAIL is never retried. If the pre-existing H2 deferred-switch race trips `ipc_core`/`elf_loader`/`all`, prove it is that flake with the identical-binary control and record it — never silence it. Report per-arch `[BUDGET]`/`[PMM]` rows as the value evidence.

## SIL 3 / SAFETY RISKS
- **[S1] Budget shrinks to the window capacity** (x86_64 65536→32768 pages, aarch64 327680→32768, riscv64 589824→32768 under the harness). If a legitimate boot/daemon creation exceeded capacity, admission would deny and boot composition would fail (outage, not corruption). *Mitigation:* create/fork charge only stack pages (`reserve_memory_pages`, task.cpp:1387/2187), per-task budgets stay 0; capacity is ~10×+ that demand; failure direction is fail-closed; full boot on all three arches + `core_task`/`sched_admission`/`selftest` are gate items; **HALT** (never bump a constant) if a denial appears.
- **[S1] Unsigned underflow in the capacity derivation** would yield a ~2^64 budget and silently disable the gate. *Mitigation:* INV-C ternary returning 0; single boot-time consumer.
- **[S1] Accessor called before `PMM::init`** returns 0 → every `create()` denied. *Mitigation:* INV-B placement directly under `PMM::init` + single-call-site grep; comment states the ordering precondition.
- **[S2] Residual in-window overcount** (kernel image, bitmaps, pool resident inside the window) — the budget stays a capacity bound. *Mitigation:* unchanged in kind from today, only the span excess is removed; quantified from the boot rows; PMM alloc stays the hard gate with create() rollback (oom-rt.md §3); documented in both specs.
- **[S2] Free-count-based init temptation** (double-counts #563 handover, could under-permit). *Mitigation:* recorded as the rejected A2 with the §6.1 evidence; INV-G.
- **[S2] New `CONFIG_DEBUG` boot row could perturb a serial/E2E gold** (LEARNINGS: multiplexed serial, translation-free golds). *Mitigation:* separate commit (revert alone), debug-only, emitted at boot before the suite, `all` aggregate included in the gate.
- **[S2] Future re-introduction of the span formula.** *Mitigation:* param rename, four doc contracts, §5.1 invariant note, step-10 grep list.
- **[S3] §11.6:** no atomicity change — re-state in the audit note so the auditor sees it was considered, not missed.
- **[S3] #648 overlap:** memory.md:139-140 ("at every instant", test-mode overlay) untouched; the new bullet is additive.

## ROLLBACK PLAN
One behavioural commit (+ one optional debug-row commit). `git revert <sha>` restores the span call and every doc line atomically — no state, schema, config, or persisted data is involved, and the budget counter takes no part in snapshot/restore (`test_isolate` does not capture `memory_budget_pages_`; test_sched_admission.cpp:84-86 relies on the same fact), so a revert leaves the suite baseline untouched. If only the step-9 row trips a gold, revert that commit alone. If a post-merge boot denial appears, revert immediately; the fail-closed direction means nothing is left half-initialised to unwind.

## OPEN QUESTIONS
- Nothing blocks implementation. Two recorded assumptions for the auditor/owner: (1) **capacity**-based sizing (not free-count-based) is the intended model — INV-A/INV-G; (2) a `CONFIG_DEBUG` boot row is acceptable evidence (step 9 is droppable).
- Retrieval dispositions (also to be pasted into the issue work-begun comment): graphify `query_graph` Scheduler/PMM/window — **used** (admission gate ↔ PMM edge confirmed; no other production consumer of the global budget); graphify `shortest_path` `init_memory_budget`→`PMM` — **used** (path runs `scheduler_budget.cpp → try_alloc_kernel` = the hard gate); graphify `get_neighbors(init_memory_budget)` — **used** (contains-only; no second caller); vault search `INV-PMM-1` — **used** (`audits/plan-575-*`, `audits/design-193-memmgr.md` waterline/accounting contracts, no budget-specific prior finding); vault `memory budget admission` / `#639 PMM window` — **0 hits** (gap; in-repo specs/audits read instead); `audits/plan-639-*.md`, `report-*-639-*` — **used** (step 9(b) provenance); #648 and #650-#654 read — **used** only to confirm non-goals.
- Non-goals (explicit): #648 (memory.md "at every instant" test-mode overclaim), #650-#654 (fault_kill daemon cell, boot-HHDM PML4 slot 257, HRT IPC latency, bench throughput sets, R-MEM tick-tail `free_pages_` read + byte/page comment drift) — all untouched.
