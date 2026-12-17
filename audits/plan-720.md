# PLAN: #720 — foreign-task admission gate reason hook (snapshot_foreign_admissible with reason)

Issue: #720 ("test hook: snapshot_foreign_admissible with a rejection reason (#704 test 9)"), branch `main`.
Related: #704 (plan r4 §TEST 9, `audits/plan-704.md`), #706/#718 context.

Retrieval record (mandatory gate):
- `graphify query "snapshot_foreign_admissible quarantine admission gate freeze_foreign_tasks Pass Q test hook issue 704"` — returned the generic gate/Test subgraph (noisy, no direct test_isolate nodes); used the issue + plan-704 r4 text and direct source reads instead, ignored the BFS noise.
- `obsidian_search_vault "snapshot_foreign_admissible quarantine admission gate test 9 704"` — 0 matches in vault `jarvis`; prior findings taken from `audits/plan-704.md`, `audits/report-20261214-151037-704-code-hooks.md`, `docs/specs/test-harness.md`.

## AFFECTED FILES
- `src/kernel/test/test_isolate.hpp` — add the issue-mandated overload `bool snapshot_foreign_admissible(const TaskControlBlock &t, const char **reason);`, the G12 capacity seam `bool snapshot_foreign_admissible_for_capacity_test(const TaskControlBlock &t, const char **reason, uint64_t captured_count, uint64_t exempt_count);`, and clarify in the doc comment that the existing `const TaskControlBlock *` overload is the #704 membership query (`quarantined_is`) unchanged.
- `src/kernel/test/test_isolate.cpp` — extract the Pass-F row classifier and the G1–G12 sequence into one side-effect-free classifier shared by `freeze_foreign_tasks()` and the new hooks; rewire the gate to call it (same order, same labels, same fail-closed disposal); implement the new reference overloads next to the existing membership overload (lines 636–644); add `snapshot_captured_task_count()` and use it in both `freeze_remote_currents()` and the hook.
- `src/kernel/memory/mempool.hpp` — one-word const-correctness change: `static bool is_block_pinned(void *ptr)` → `static bool is_block_pinned(const void *ptr)` (required so the `const TaskControlBlock &` classifier can call the pinned predicate without `const_cast`, CODING_STYLE §10.7). **This file is outside `src/kernel/test/` — see OPEN QUESTIONS / risks.**
- `src/kernel/memory/mempool.cpp` — matching definition signature `bool MemPool::is_block_pinned(const void *block)`; body unchanged (it only reads `pools_` through `find_owner_pool` and `Pool::is_block_pinned()`).

Not touched (by design): `src/kernel/test/test_smp_sched.cpp` (QE-owned; its three pointer-form calls at lines 907/960/1036 keep compiling and keep membership semantics), `src/kernel/test/test_mk_death.cpp` (QE-owned), no build-system change (no new .cpp file), no docs change required.

## INVARIANTS & CONCURRENCY BOUNDARIES
- **INV-720-1 (single classifier, no drift).** `freeze_foreign_tasks()` and `snapshot_foreign_admissible(...)` both obtain every row/gate decision from the same file-static functions `classify_foreign_row()` and `foreign_gate_reason()`. Row order is Z(REAPED) → Z(TERMINATED, not current) → P(pinned) → S(not current) → Q; gate order is G1 id, G2 user task, G3 stack layout, G3 stack size, G4 stack frames, G5 no page table, G5 private tables, G6 kstack slot, G7 pool-backed object attached, G8 buffer handle held, G9 IPC sender-chain linked, G10 reply-wait outstanding, G11 skip capacity, G11 skip validate, G12 task capacity. Labels are the exact literals currently passed to `frozen_contract_violation()` (test_isolate.cpp:816-870) plus `"quarantined task left the RUNNING class"` (line 796).
- **INV-720-2 (gate behavior byte-equivalent).** On every reachable input the refactored gate accepts iff the pre-refactor inline checks accepted, panics with the identical reason string and identical `frozen_contract_violation(t, 0, reason)` arguments, fills the identical `ExemptEntry` fields (`pages`, `table_frames` from the classifier out-params), and leaves `g_skip.count == g_exempt_count` after the loop (the `ENSURE` tripwire at :2497 must still hold). The original push-then-rollback for G11-validate/G12 failures is subsumed by "classifier validates before the gate mutates `g_skip`"; `frozen_contract_violation()` is `[[noreturn]]` (panic + `arch::pause()` loop), so the removed rollback had no observable post-state. The one-shot Row-S `reclaimed_logged` log and the one-shot quarantine log stay verbatim in the gate (the classifier never logs).
- **INV-720-3 (hook purity / no residue).** The reference-overload hooks write only `*reason` (when non-null). They never write `g_skip`, `g_exempt`, `g_exempt_count`, `g_exempt_prev*`, TCB bytes, PMM/VMM bitmaps or MemPool metadata. G11 validate is evaluated on a stack-local `MemPool::SnapshotSkipList` copy (g_skip prefix + candidate at index `g_skip.count`, `count = g_skip.count + 1`) passed to the existing read-only `MemPool::snapshot_skip_validate()`; `g_skip` itself is never pushed/popped by the hook. `PMM::quarantine_frames_validate()` and `VMM::quarantine_private_tables_validate()` are lock-free/read-only by contract; `Scheduler::is_current_on_any_cpu()` is atomic-acquire read-only; `MemPool::is_block_pinned()` is a lock-free bitmap read.
- **INV-720-4 (concurrency / lock discipline).** The classifier runs inside Pass F, inside the BSP IF=0 quiesce window; it takes `mempool_lock_` only through `snapshot_skip_validate()`'s `IrqSpinLockGuard` (one acquisition, released before return, same as the current gate at :862), and takes no other lock while held. The public hooks are test-only, called from ordinary test-task context (IRQs may be enabled or disabled; `IrqSpinLockGuard` nests safely inside an outer `IrqGuard`). Precondition documented in the header: caller must not hold `mempool_lock_` and must not call from ISR context. No allocation, no new globals, all loops bounded by `CONFIG_MAX_TASKS`/`POOL_COUNT`/`kSweep`-style constants; the 520-byte local `SnapshotSkipList` copy is the only added stack frame.
- **INV-720-5 (overload separation).** `bool snapshot_foreign_admissible(const TaskControlBlock *t)` remains the #704 membership query (`quarantined_is(t)`, "was `t` quarantined by the last restore"), unchanged. `bool snapshot_foreign_admissible(const TaskControlBlock &t, const char **reason)` is the #720 gate classifier ("would the gate admit this shape, and why not"). They are arity-disambiguated; existing callers (including a BLOCKED/pinned quarantined task at test_smp_sched.cpp:1036, which the classifier would report as Row P) keep membership semantics.
- **INV-720-6 (G12 overflow-safe, equivalent predicate).** The classifier's G12 test is `captured_count > CONFIG_MAX_TASKS || exempt_count > CONFIG_MAX_TASKS || captured_count + exempt_count >= CONFIG_MAX_TASKS`. For every reachable gate input (both counts bounded by `CONFIG_MAX_TASKS`) this is exactly `captured_count + exempt_count + 1 > CONFIG_MAX_TASKS`; the guarded form additionally prevents a `uint64_t` wrap in the test-only capacity seam when a caller passes huge counts.
- **INV-720-7 (reason pointer contract).** `*reason` is set to `nullptr` (when `reason != nullptr`) on admission, and to a string literal (static lifetime, never modified) identifying the first rejecting row/gate otherwise. `reason == nullptr` is allowed.
- **INV-720-8 (single snapshot-count expression).** `snapshot_captured_task_count()` reads `*reinterpret_cast<const uint64_t *>(g_snapshot + off_sched_misc())` (0 when `g_snapshot == nullptr`); `freeze_remote_currents()` is changed to call it instead of repeating the expression. The two-argument hook uses it plus the current `g_exempt_count` — the same numbers the gate would see for the next candidate.
- **INV-720-9 (MemPool API const change).** `is_block_pinned(const void *)` is source-compatible with all current non-const callers; body and lock behavior are unchanged (no lock, same bitmap read).
- **INV-720-10 (debug/release parity).** Classifier, hooks and labels are compiled in both builds; no `#ifdef CONFIG_DEBUG` changes control flow or reasons.

## STEP-BY-STEP CHANGES

### Exact function shape (test_isolate.cpp, file-static unless noted)
```cpp
// --- shared classifier (issue #720) ---------------------------------------
// Row label strings (also used in the gate's panic calls):
static constexpr const char kRowPReason[] =
    "quarantined task left the RUNNING class";
static constexpr const char kRowZReapedReason[]   = "row Z reaped";
static constexpr const char kRowZTerminatedReason[] = "row Z terminated";
static constexpr const char kRowSNotExecutingReason[] = "row S not executing";
// Gate labels (exact current literals):
// "G1 id", "G2 user task", "G3 stack layout", "G3 stack size",
// "G4 stack frames", "G5 no page table", "G5 private tables",
// "G6 kstack slot", "G7 pool-backed object attached",
// "G8 buffer handle held", "G9 IPC sender-chain linked",
// "G10 reply-wait outstanding", "G11 skip capacity",
// "G11 skip validate", "G12 task capacity".

enum class ForeignRow : uint8_t {
    Z_REAPED, Z_TERMINATED, ROW_P, ROW_S, ROW_Q,
};

/// Snapshot task-set size (same read as freeze_remote_currents); 0 if no snapshot.
static uint64_t snapshot_captured_task_count() noexcept;

/// Pure row classification, exact gate order/shape (no logging, no mutation).
static ForeignRow classify_foreign_row(const TaskControlBlock *t) noexcept;

/// True when g_skip prefix + @p t passes MemPool::snapshot_skip_validate().
/// Validates a stack-local SnapshotSkipList copy; never mutates g_skip.
static bool skip_list_accepts(const TaskControlBlock *t) noexcept;

/// Pure G1..G12 evaluation in gate order.  Returns nullptr on pass and fills
/// out_pages / out_table_frames (may be nullptr); otherwise the gate label.
static const char *foreign_gate_reason(const TaskControlBlock *t,
                                       uint64_t captured_count,
                                       uint64_t exempt_count,
                                       uint64_t *out_pages,
                                       size_t *out_table_frames) noexcept;

// --- public hooks (declared in test_isolate.hpp) ---------------------------
bool snapshot_foreign_admissible(const TaskControlBlock *t);   // UNCHANGED membership
bool snapshot_foreign_admissible(const TaskControlBlock &t, const char **reason);
bool snapshot_foreign_admissible_for_capacity_test(
    const TaskControlBlock &t, const char **reason,
    uint64_t captured_count, uint64_t exempt_count);
```

### Steps
1. `src/kernel/memory/mempool.hpp` (line 293): change `is_block_pinned(void *ptr)` to `is_block_pinned(const void *ptr)`; update its Doxygen param line if needed. No other header change.
2. `src/kernel/memory/mempool.cpp` (line 511): change the definition to `bool MemPool::is_block_pinned(const void *block)`; body is unchanged (`find_owner_pool(block, ...)` already takes `const void*`, `pool.is_block_pinned(block_idx)` is const).
3. `src/kernel/test/test_isolate.cpp`: add the reason-label constants next to the existing #704 quarantine block (before `freeze_foreign_tasks`), and replace the literal reason strings in `freeze_foreign_tasks` row-P/G1–G12 checks with these constants (text identical).
4. Add `snapshot_captured_task_count()` near the `off_sched_misc()` helpers (it needs `g_snapshot`); in `freeze_remote_currents()` replace the inline `:913` read with a call to it (value identical).
5. Add `ForeignRow` + `classify_foreign_row(const TaskControlBlock *t)`: replicate the loop-top classification exactly — REAPED → Z_REAPED; TERMINATED && !`Scheduler::is_current_on_any_cpu(t)` → Z_TERMINATED; state != RUNNING && `MemPool::is_block_pinned(t)` → ROW_P; state != RUNNING && !current → ROW_S; else ROW_Q. (Note: returns ROW_Q for a RUNNING task and for a non-RUNNING task that is published current, e.g. #706 BLOCKED-current — same fall-through as the current code at :787-814.)
6. Add `skip_list_accepts(const TaskControlBlock *t)`: check `g_skip.count < MemPool::kSnapshotSkipMax` first (return false if full is handled earlier by the G11 capacity label); build `MemPool::SnapshotSkipList probe = g_skip; probe.block[g_skip.count] = t; probe.count = g_skip.count + 1;` then `size_t bad_index = 0; return MemPool::snapshot_skip_validate(probe, bad_index) == errors::MEMPOOL_ERR_OK;`.
7. Add `foreign_gate_reason(t, captured_count, exempt_count, out_pages, out_table_frames)`: move the G1–G12 predicate bodies verbatim from `freeze_foreign_tasks` :816-870 (including the `pages`/`table_frames` computations and the `kstack_slot` bounds with `rounded`), replacing each `frozen_contract_violation(t, 0, "label");` with `return "label";`; at G11 call `skip_list_accepts(t)` → return `"G11 skip validate"` on false; at G12 use the INV-720-6 guarded form; on pass store `pages`/`table_frames` through non-null out-params and return `nullptr`.
8. Rewire `freeze_foreign_tasks()` body (after the membership filter and before the gate): replace :787-814 with the `switch (classify_foreign_row(t))`: `Z_REAPED`/`Z_TERMINATED` → `continue`; `ROW_P` → `frozen_contract_violation(t, 0, kRowPReason)`; `ROW_S` → keep the existing one-shot `reclaimed_logged` log and `continue`; `ROW_Q` → fall through. Then replace :815-870 with:
   `uint64_t pages = 0; size_t table_frames = 0; const char *reject = foreign_gate_reason(t, captured_count, g_exempt_count, &pages, &table_frames); if (reject != nullptr) frozen_contract_violation(t, 0, reject); g_skip.block[g_skip.count++] = t;`
   Keep the existing `ExemptEntry` fill (:871-881) and quarantine log (:882-900) verbatim; remove the now-redundant `size_t bad_index`, pre-push and `--g_skip.count` rollback lines.
9. Implement the reference hook next to the existing membership overload (test_isolate.cpp:636-644): keep `snapshot_foreign_admissible(const TaskControlBlock *t)` unchanged; add a file-static `static bool foreign_admissible_with_counts(const TaskControlBlock &t, const char **reason, uint64_t captured_count, uint64_t exempt_count)` (or inline in both wrappers) that: sets `*reason = nullptr` if non-null; if `g_snapshot == nullptr` sets `"no snapshot"` and returns false; runs `classify_foreign_row(&t)` and returns false with the row reason string for Z_REAPED/Z_TERMINATED/ROW_P/ROW_S; for ROW_Q calls `foreign_gate_reason(&t, captured_count, exempt_count, nullptr, nullptr)` and returns false with that label if non-null; otherwise true. The two-argument hook calls it with `snapshot_captured_task_count()` and `g_exempt_count`. The capacity hook calls it with the caller's `captured_count`/`exempt_count`.
10. `src/kernel/test/test_isolate.hpp`: add the two new declarations beside line 64 with Doxygen: reference overload (issue #720; same gate as `freeze_foreign_tasks`; read-only/no residue; `*reason` = gate label or nullptr; precondition valid TCB with `magic == TCB_MAGIC`, test-task context, no `mempool_lock_` held; rows Z/S return their row label) and the capacity seam (G12 row; explicit `captured_count`/`exempt_count`; read-only). Clarify the pointer overload doc as membership query (#704) to prevent future caller confusion.

### Rollback
- `git checkout -- src/kernel/test/test_isolate.hpp src/kernel/test/test_isolate.cpp src/kernel/memory/mempool.hpp src/kernel/memory/mempool.cpp` (or `git revert <commit>`). No persistent state, no snapshot-layout, no global, and no build-system change was introduced; removing the new declarations restores the pre-#720 pointer-only hook. Re-run the verification build + `smp_sched` class after revert.

## TEST STRATEGY
- New tests: **proposed only — QE owns test files** (`test_smp_sched.cpp` / `test_mk_death.cpp`, on `testbed`). Proposed `smp_restore_foreign_rejected` (`--class smp_sched`, x86_64 debug, `-smp 2` optional; the hook itself is single-CPU-safe):
  - Setup: `SimpleTaskPtr t(TaskControlBlock::create(kernel_entry, prio, 0))` (stand-alone, not added); set `t->state = TaskState::RUNNING` for the G-row shapes (a fresh READY unpinned TCB classifies Row S → `"row S not executing"`); baseline assert `snapshot_foreign_admissible(*t, &reason) == true` and `reason == nullptr`.
  - Per-gate table (mutate one field, call hook, assert `false` + exact reason string, restore field):
    - G2: `t->is_user_ = true` → `"G2 user task"`.
    - G5: `uint64_t old = t->get_page_table(); t->swap_page_table(0x1000ULL)` (page-aligned, outside the PMM window; `swap_page_table` only ENSUREs non-zero in/out) → `"G5 private tables"`; restore via `swap_page_table(old)` before cleanup; `clear_page_table()` against a zero-table variant yields `"G5 no page table"`.
    - G6: `t->kstack_slot_va_ = CONFIG_KSTACK_WINDOW_BASE + CONFIG_KSTACK_WINDOW_SIZE; t->kstack_slot_size_ = 0;` → `"G6 kstack slot"`; restore `0/0`.
    - G7: attach the SporadicServer fixture (sets `task_obj_head_`) → `"G7 pool-backed object attached"`; detach/restore.
    - G8: `t->buf_list_head = 0` → `"G8 buffer handle held"`; restore `-1` (create() already sets `-1`; the ctor default 0 is not the create path).
    - G12: `snapshot_foreign_admissible_for_capacity_test(*t, &reason, CONFIG_MAX_TASKS, 0)` → `false`, `"G12 task capacity"`; same call with live counts returns `true`; also assert wrap input (`UINT64_MAX, 0`) rejects.
    - Row P: `t->state = TaskState::READY` + `MemPool::pin_block(t)` → `false`, `"quarantined task left the RUNNING class"`; `unpin_block(t)` before destruction.
  - Order/residue assertions: a shape violating G2 and G8 reports `"G2 user task"` (proves gate order); `snapshot_foreign_quarantined_count()`, `MemPool::is_block_pinned/reclaimed`, `Scheduler::task_count()` and the TCB's field values are byte-unchanged across every hook call; ResourceTracker snapshot/restore + cleanup of `t` leaves 0 delta. Existing test 8 (`smp_restore_remote_current_survives`, currently parked) and `smp_quarantine_admit_preserves_blocked_state` exercise the untouched membership overload.
- Existing test classes to run: `smp_sched` (x86_64 debug; primary — compiles both overloads and runs the boundary/quarantine path), `mempool` (MemPool signature change, skip-validate semantics), `ipc_core` (boundary-dense gate path), `selftest` (structural no-op baseline). Release leg: build only (test files are debug-registered; hook compiles in release per parity).

### Verification commands (build + smp_sched class on x86_64)
```sh
# 1. Style gate + 3-arch debug/release build/link (cross-arch parity: test_isolate.cpp is arch-neutral)
tools/meson/build.sh
meson setup build/meson-aarch64 --cross-file cross/aarch64-elf.txt -Darch=aarch64   # if not configured
tools/meson/build.sh --arch aarch64
meson setup build/meson-riscv64 --cross-file cross/riscv64-elf.txt -Darch=riscv64   # if not configured
tools/meson/build.sh --arch riscv64
# x86_64 release compile (no CONFIG_DEBUG; hook must compile and behave identically)
meson setup build/meson-x86_64-release --cross-file cross/x86_64-elf.txt -Darch=x86_64 -Dbuildtype=release # if needed
tools/meson/build.sh build/meson-x86_64-release
# 2. Primary class on x86_64 debug (one QEMU boot; appends test_history row automatically)
python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class smp_sched
# 3. Regression classes touching the refactored gate / MemPool signature
python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class mempool
python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class ipc_core
python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class selftest
# 4. After QE's #720 test lands on testbed: same `--class smp_sched` run (expect +1 PASSED)
```
(Each `qemu_test.py --class` run appends its `test_history.py` row; abnormal ends record `STATUS:`.)

## SIL 3 / SAFETY RISKS
- [S1] Classifier drifts from the gate (predicate/order/string changed during extraction), so a rejecting shape is admitted or the panic contract changes — **mitigation:** one classifier called by both; extraction is verbatim (same operand order, same literals); the gate's only structural change is "validate via classifier, then push `g_skip`"; verify with `smp_sched`/`ipc_core` and confirm the debug tripwire `ENSURE(g_skip.count == g_exempt_count)` still holds.
- [S2] G11 probe copy not equivalent to the old push-validate list (wrong count, wrong index, stale tail) — **mitigation:** probe is `probe = g_skip; probe.block[g_skip.count] = t; probe.count = g_skip.count + 1;`, the exact list the old code validated; capacity bound checked before the write (INV-720-1/2).
- [S2] Test-supplied counts wrap the G12 sum (`UINT64_MAX + 1 == 0` bypass) — **mitigation:** guarded subtraction-free form with pre-checks (INV-720-6); equivalent to the gate for bounded gate inputs.
- [S2] Hook called with `mempool_lock_` already held deadlocks (snapshot_skip_validate takes it, no owner check) — **mitigation:** precondition documented in `test_isolate.hpp`; hook runs from test-task context only; gate path is unchanged (quiesce window, IF=0, no lock held).
- [S2] Fresh TCB is Row S, so a G-row test shape built without `state = RUNNING` gets `"row S not executing"` instead of the G label (test-side confusion, not a gate bug) — **mitigation:** test shape notes above + header doc states row order Z→P→S→Q precedes G1–G12.
- [S2] `memPool::is_block_pinned` const parameter change touches a production header/cpp, so the diff is no longer test-only per AGENTS.md and requires the SIL 3 code audit — **mitigation:** pure signature change, body/lock unchanged, source-compatible with all callers; run the full chain; see OPEN QUESTIONS.
- [S3] Extra 520-byte stack copy inside `freeze_foreign_tasks`/classifier during the IF=0 restore window — **mitigation:** single non-recursive frame, no allocation; bounded; verify stack canaries on `smp_sched`/`ipc_core` (no canary trip in log).
- [S3] Hook returns pointers to string literals; a caller could misuse the pointer — **mitigation:** Doxygen states static lifetime, read-only, nullable out-param.
- [S3] Reason labels for rows Z/S are new strings not present in the gate panic set — **mitigation:** they are row labels only (the gate panics only for Row P and G1–G12); documented in the header; the required Row P label is the exact existing string.

## OPEN QUESTIONS
- **Scope decision required (blocker for strict test-only rule):** the issue-mandated signature takes `const TaskControlBlock &`, but the shared row-P predicate `MemPool::is_block_pinned(void *ptr)` takes a non-const pointer and CODING_STYLE §10.7 forbids `const_cast`. The plan therefore includes the two-line const-correctness change in `src/kernel/memory/mempool.hpp`/`.cpp` (source-compatible, body unchanged), which moves the diff off the test-only path and triggers the full SIL 3 code-audit chain per AGENTS.md. Confirm this is acceptable (preferred), or authorize a different resolution (e.g. non-const hook parameter, deviating from the issue signature, which would stay under `src/kernel/test/`).
