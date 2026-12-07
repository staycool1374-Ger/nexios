# PLAN — v2: `cleanup()` credits a page count it never reserved (kernel-stack charge-size asymmetry at the priority-tier birth path)

Target artifact: `audits/plan-659-v2.md` *(planner is edit-denied; parent files this text verbatim)*.

## [HYPOTHESIS] — one specific root cause

> **`TaskControlBlock::cleanup()` derives the budget credit from a *nominal* stack size instead of the size that was actually reserved, and under the test harness the nominal fallback is 4× larger than the reserved amount for the priority-1 tier.**
>
> * Birth side (`task.cpp:1422-1425`): `create()` reserves `ceil(stack_size_for_priority(priority)/PAGE_SIZE)`. `CONFIG_STACK_SIZE_TABLE = {65536, 16384, 65536, …}` (`nexios_config.h:1049-1051`) ⇒ **priority 1 reserves 4 pages**.
> * Credit side (`task.cpp:3249-3251`): `pages = (kstack_slot_size_ && kstack_slot_va_) ? (kstack_slot_size_-4096)/4096 : (STACK_SIZE+4095)/PAGE_SIZE`. When a kslot exists the expression reproduces the birth size (symmetric), but `create()` takes the kslot path **only** `if (!Scheduler::in_test_harness())` (`task.cpp:1483`) — i.e. `is_test_active()` (`scheduler.hpp:798-804`). **In every test, `create()` always takes the HHDM fallback, `kstack_slot_{va_,size_}` stay 0, and `cleanup()` credits 16 pages for a 4-page reserve ⇒ +12 unrepaid pages per priority-1 create/destroy cycle.**
> * All of `core_sched`'s earlier groups run before the budget group (`test_registry.cpp:1176-1187`); `o1_ready_queue_128_levels` alone creates up to `CONFIG_MAX_TASKS` = 64 priority-1 tasks (`test_o1_scheduler.cpp:209-236`, `create([](){}, 1, 20)`), each `cleanup()`'d ⇒ up to **+768 pages**; plus `test_scheduler.cpp:134,224` (+24) and `budget_priority_independent` `test_budget.cpp:91` (+12). Boot reserved only ~16 pages × (≈15–25 boot tasks). `remaining` therefore lands **above** `window_capacity_pages()` (128 MiB window = 32768 pages), which is exactly the pair of assertions QE sees: `remaining <= cap` (:134) fails, and with `remaining >= cap+1`, `!reserve(cap+1)` (:156) fails because the over-reserve now **succeeds**.
> * **Secondary, more serious finding of the same single expression:** `pages` also drives the PMM free loop (`task.cpp:3264-3265`). Today every priority-1 harness teardown **frees 12 pages it never allocated** — a silent out-of-block `PMM::free_page` (silent because `free_page` no-ops on already-free bits, `pmm.cpp:1081-1108`), capable of returning live frames to the free pool. The budget inflation is the *symptom*; the over-free is the *corruption channel*.

Direction is inflation-only by construction: a credit requires a reserve, and the sole credit expression that can exceed its reserve is this one. QE hypothesis **(b) is refuted** (user-stack/table pages are charged nowhere *and* credited nowhere ⇒ net-zero on the counter; missing charges cannot raise `remaining`). QE **(c)** (unclamped release) is an *amplifier*, not a source — it is what let +12/cycle accumulate unbounded; it must not be "fixed" by clamping (see Step 8).

## [EVIDENCE] — prove/disprove before any edit

**E1 — static ledger (zero edit, mandatory gate).** Reproduce the pairing table below from source with `rg -n 'stack_phys_ *=' src/kernel` (exactly 7 setters) and `rg -n 'release_memory_pages' src/kernel` (exactly 8 production credits + 1 selftest). Confirms exactly **one** unbalanced pair. If any *other* pair shows a differing expression, this hypothesis is refuted → replan, no edit.

**E2 — dynamic, zero source edit (primary).** GDB ledger on TCG: `python3 tools/meson/gdb_run.py debug-test --arch x86_64 --build debug --class core_sched --gdb-script <scratch>.gdb`, with breakpoints on `kernel::Scheduler::reserve_memory_pages` / `release_memory_pages`, `commands` = `silent`, print `count`, `bt 2`, `continue`, log to file. Pre-registered expectation: inside `o1_ready_queue_128_levels`, `count == 4` at reserve (caller `TaskControlBlock::create`), `count == 16` at release (caller `TaskControlBlock::cleanup`) for the same TCB id, `kstack_slot_va_ == 0`; every other credit site shows `count == reserve` of its own birth. Because GDB over a full class on TCG is slow, filter with a conditional breakpoint on `count == 16` and `cleanup` in the caller.

**E3 — temporary instrumentation (fallback only, reverts before patch).** If E2 is too slow: +2 lines of `CONFIG_DEBUG` `Logger::raw_write/print_dec` in `scheduler_budget.cpp` printing `site-tag count remaining`; run `--class core_sched`; reconcile the ledger. **The final patch diff must show zero changes to `scheduler_budget.cpp`** — any residue is a plan violation.

**Falsifiers (stop, replan, no edit):** (i) a second unbalanced pair appears; (ii) the same TCB is observed reserving 4 and crediting 16 **but** `remaining` at budget-group entry is still `<= cap`; (iii) credits exceed reserves only via a resurrected pre-existing TCB (harness rewind double-credit, residual risk R4) rather than the tier mismatch.

## Reserve/release pairing table (all birth/teardown paths, current `main`)

| # | Birth site (`stack_phys_` set) | stack size source | reserve (pages) | Credit site | credit expr | Balanced? |
|---|---|---|---|---|---|---|
| 1 | `create()` `task.cpp:1449` | `stack_size_for_priority(priority)` :1422 | `ceil(tier/4096)` :1425 | `cleanup()` :3272 (or alloc-fail :1443) | slot-derived **or** `ceil(STACK_SIZE/4096)` :3249 | alloc-fail ✓ / **`cleanup()` ✗ for tier≠STACK_SIZE (harness fallback)** |
| 2 | `create_user()` :1711 | `STACK_SIZE` :1686 | 16 :1691 | `cleanup()` :3272 / :1705 | slot-derived = 16 | ✓ |
| 3 | `clone()` :2260 | `STACK_SIZE` :2230 | 16 :2241 | `cleanup()` :3272 / :2255 | 16 | ✓ |
| 4 | `spawn_thread()` :2630 | `STACK_SIZE` :2605 | 16 :2610 | `cleanup()` :3272 / :2624 | 16 | ✓ |
| 5 | `elf.cpp finalize_loaded_task` :644 | `STACK_SIZE` :615 | 16 :621 | `cleanup()` :3272 / :637 | 16 | ✓ |
| 6 | `elf_loader` fresh rebuild :871 | `STACK_SIZE` :835 | 16 :842 | `cleanup()` / :861 | 16 | ✓ |
| 7 | `proc_fork_carve` :671 | `STACK_SIZE` :649 | 16 :656 | `cleanup()` / :665 | 16 | ✓ |
| 8 | ELF never-scheduled free path (`elf_loader:1102-1111`) | inherits #5/#6 | — | `destroy_completed_tcb` :1103-1109 (`ceil(STACK_SIZE/4096)`) | 16 | ✓ (bypasses `cleanup()`; only credit site that is not `cleanup()`) |
| — | `exec_into_current` (elf) reuses the live kstack | — | none | none | — | ✓ (INV-BUD-4 preserved) |

Post-fix rule: **one definition of "charged pages"** (`TaskControlBlock::kstack_pages()`), used by both credit sites; alloc-fail arms keep their local birth-time variable (identical by construction).

## Scope-contract decision (QE direction (b))

**Pin the contract: budget = kernel stacks only — no symmetry extension.** Proof obligations, recorded in `docs/specs/memory.md` §5:
1. Inflation requires a **credit**; the only credit sites are the 8 above, all paired (post-fix) ⇒ user-stack/table frames *cannot* raise `remaining`.
2. Those frames are neither reserved nor credited (alloc/free both unaccounted) ⇒ their net effect on the counter is identically zero, so "frames inside the window" is an *accuracy* gap (the budget *under*-counts live consumers), never an inflation source. It is the pre-existing #328/INV-BUD-8 contract.
3. Extending symmetry would need reserves at 5 user-alloc sites **and** credits at ~6 teardown sites that have no 1:1 owner (group-shared roots, carried `FrameCap`s, retained golden pages, SDF reuse) — out of scope for a v0.6.1 S2 fix and a far larger regression surface.
4. Contract is *enforceable*, not just asserted: the CONFIG_DEBUG tripwire (Step 7) fires on any future credit-without-reserve.

## AFFECTED FILES

- `src/kernel/task/task.hpp` — add `size_t kstack_pages() const noexcept` (inline, beside `stack_phys_`/`kstack_slot_*` :544-550): single authoritative "charged pages" definition derived from live geometry (`kernel_stack`/`kernel_stack_top`), with `ceil(STACK_SIZE/PAGE_SIZE)` fallback when the geometry is absent. **No new TCB field, no layout change.**
- `src/kernel/task/task.cpp` — `cleanup()` stack block (3248-3279): replace the slot/`STACK_SIZE` ternary with `kstack_pages()`; `pages` now feeds the unmap loop, the PMM free loop **and** the budget credit consistently. `create()` (1422-1449): no reserve change; add the INV-BUD-9 comment naming the tier source. CONFIG_DEBUG cross-check at teardown.
- `src/kernel/elf/elf_loader.cpp` — `destroy_completed_tcb()` (1102-1111): use `tcb->kstack_pages()` for both the free loop and the credit (removes the last hand-rolled credit expression).
- `src/kernel/task/scheduler_budget.cpp` — CONFIG_DEBUG over-anchor tripwire inside `release_memory_pages()` (no clamp). **Not otherwise touched** (E3 residue forbidden).
- `docs/specs/memory.md` — §5: INV-BUD-9 (credit == reserve via `kstack_pages()`; remaining may never exceed window capacity) + the scope-contract proof; §3.2: correct the stale tier table (`{4096,4096,16384,…}` → the real `{65536,16384,65536,…}`).
- Unchanged-but-verified: `create_user`/`clone`/`spawn_thread`/`elf.cpp`/`proc_fork_carve` birth arms (already paired), `scheduler.hpp` (`release`/`reserve` signatures), `pmm.cpp` (its silent no-op on already-free bits stays as-is — the over-free is closed at the caller, not papered over at the callee), all test trees (**read-only, including `test_budget.cpp`**).

## INVARIANTS & CONCURRENCY BOUNDARIES

- **INV-BUD-1 (unchanged):** `stack_phys_ != 0` ⟺ exactly one outstanding `reserve_memory_pages(kstack_pages)`; 7 setters, 8 credit sites.
- **INV-BUD-9 (new, the fix):** the credit amount is a **function of the TCB**, not of a nominal constant: `kstack_pages()` = `ceil((kernel_stack_top - kernel_stack)/PAGE_SIZE)` when the geometry is live, else `ceil(STACK_SIZE/PAGE_SIZE)`. `cleanup()` uses it for unmap, PMM free and budget credit — one number, no second expression.
- **INV-BUD-10 (new, scope contract):** only kernel-stack pages are budgeted; user-stack/table pages are outside the charge scope *and* outside the credit scope (net-zero by construction, not by omission).
- **INV-BUD-11 (new, observability):** in CONFIG_DEBUG, `remaining_memory_budget() > PMM::window_capacity_pages()` is a reportable invariant breach (one-shot warn), never silently accepted.
- **INV-PMM-2 (surfaced):** teardown frees exactly the pages birth allocated; after the fix `pages == alloc page count` for every path (tier-1 harness: 4, not 16).
- **Concurrency:** `reserve`/`release` remain lock-free atomics, called from plain task context with **no** `scheduler_lock_`, spinlock, or `IrqGuard` held (INV-BUD-5); no critical section is opened or widened; `kstack_pages()` reads only `this` fields (single-writer teardown, no add'l synchronization needed — `cleanup()` is the exclusive teardown owner; `scheduler_snapshot_fields.cpp:113-115/236-237` saves *and* restores both geometry fields, so the derivation survives harness rewind).
- **ResourceTracker:** no new resource type; PMM free op-counts *drop* by 12 per tier-1 teardown (that is the over-free being removed) — `check()` delta must stay 0.
- **Cross-arch parity:** identical code on x86_64/aarch64/riscv64. Note **riscv64 is worst-hit in production**, not just in the harness: the kslot backend stub returns 0 (`task.cpp:816-822`), so `create()` always takes the fallback ⇒ tier-1 kernel tasks over-credit +12 in production too.

## STEP-BY-STEP CHANGES

1. `task.hpp`: declare/define `size_t TaskControlBlock::kstack_pages() const noexcept` next to the stack fields — `if (kernel_stack != nullptr && kernel_stack_top > reinterpret_cast<uint64_t>(kernel_stack))` return `(kernel_stack_top - reinterpret_cast<uint64_t>(kernel_stack) + arch::PAGE_SIZE - 1) / arch::PAGE_SIZE;` else `(STACK_SIZE + arch::PAGE_SIZE - 1) / arch::PAGE_SIZE`. Doc-comment: this is the INV-BUD-9 single source for credit **and** for the PMM free count; it must equal the birth reserve, and the birth reserve is `ceil(birth stack_size/PAGE_SIZE)`.
2. `cleanup()` (task.cpp 3248-3251): delete the `(kstack_slot_size_ && kstack_slot_va_) ? … : ((STACK_SIZE + 4095)/arch::PAGE_SIZE)` ternary; `size_t pages = kstack_pages();`. Leave `if (kstack_slot_va_) {…free_kslot(slot_va, kstack_slot_size_);}` untouched (slot bookkeeping still uses the slot size).
3. `cleanup()` (3266-3273): replace the release comment with INV-BUD-9 wording — *credit amount comes from `kstack_pages()` (live geometry = birth stack size), never from a nominal `STACK_SIZE`; the pre-#659-fix2 ternary over-credited 12 pages for the priority-1 tier under the harness fallback and simultaneously over-freed 12 PMM pages.* Keep the single `release_memory_pages(pages)`.
4. `cleanup()` (immediately after `pages`): `#if defined(CONFIG_DEBUG)` cross-check — when `kstack_slot_va_ != 0` assert `(kstack_slot_size_ - 4096) / 4096 == pages` (holds by construction for every kslot birth: `slot = ceil(size/4096)*4096 + 4096`); this is the tripwire for any *future* birth site that sets a slot of a different size than the stack geometry. Use `ASSERT`-equivalent per project style; no log on the happy path.
5. `create()` (task.cpp 1422-1425 & 1449): no logic change; append a one-line comment at `stack_pages` — *"tier-sized (INV-BUD-9): the teardown credit is derived from `kernel_stack_top - kernel_stack`, which equals THIS size; do not re-introduce a `STACK_SIZE` fallback"* — and confirm the inline INV-BUD-1 comment at 1449 still names the pairing.
6. `elf_loader.cpp destroy_completed_tcb()` 1102-1111: replace `size_t pages = (TaskControlBlock::STACK_SIZE + 4095)/arch::PAGE_SIZE;` with `size_t pages = tcb->kstack_pages();` (both the free loop and the credit use it); update the INV-BUD-1 comment to name `kstack_pages()`.
7. `scheduler_budget.cpp release_memory_pages()`: after the `fetch_add`, `#if defined(CONFIG_DEBUG)` read back the value; if `> PMM::window_capacity_pages()`, one-shot (`static bool` flipped via `__atomic_exchange_n(..., __ATOMIC_RELAXED)`) `Logger::warn("budget over-anchor: remaining=%llu cap=%llu", …)`. **No clamp, no rollback, no new dmesg catalog row, no behavior change in release builds** (documented reason: a clamp would mask the very pairing defect this cycle had to measure). Add the `pmm.hpp` include if not already reachable.
8. `docs/specs/memory.md` §5: append INV-BUD-9/10/11 with `#659` provenance + the four-point scope-contract proof; §3.2: replace the stale tier table with the real `CONFIG_STACK_SIZE_TABLE {65536, 16384, 65536, 65536, 65536, 65536, 65536, 65536}` and cross-reference `nexios_config.h:1049`.
9. Mechanical verification (no code): `rg -n 'release_memory_pages' src/kernel` → 8 production credits, all with the birth expression (7 alloc-fail + `cleanup()` via `kstack_pages()` + `destroy_completed_tcb` via `kstack_pages()`); `rg -n 'kstack_pages\(\)' src/kernel` → exactly 2 call sites; `rg -n 'STACK_SIZE \+ 4095' src/kernel/task/task.cpp` → only inside `kstack_pages()`'s fallback and the birth-time `size_t` initialisers; `git diff` must not touch `src/kernel/test/**`, `test_isolate.cpp`, or `scheduler_budget.cpp` beyond Step 7.
10. Build: `tools/meson/build.sh` x86_64 + aarch64 + riscv64; `CONFIG_MEMORY_BUDGET=0` compile leg (all new code inside `#if`/`CONFIG_DEBUG`; `release_memory_pages` has no `#else`); `make check-style` Errors: 0.
11. Cross-arch parity statement in the commit: same TU edits, no `#if defined(CONFIG_ARCH_*)` added or changed; `CONFIG_STACK_SIZE_TABLE` is compiled identically on all three; the riscv64 kslot-stub fallback (production-relevant) is fixed by the same change.

## TEST STRATEGY

**QE-owned (testbed lane — dev must not edit):** `test_budget.cpp` `admission_budget_window_scoped` (`remaining <= cap`) and `admission_budget_capacity_anchor_roundtrip` (`!reserve(cap+1)`), core_sched currently `137/2`; acceptance = `139/139`. Optionally QE adds one regression anchor: *"priority-tier churn leaves the counter unchanged"* — create/destroy N priority-1 tasks via `TaskControlBlock::create` and assert `remaining_memory_budget()` before == after (this is the direct unit-level net for the fixed defect; dev cannot add it).

**Dev-run (local TCG only — station unavailable):**
- `x86_64 debug core_sched` — primary. Pre-fix baseline on `main` is `135/135` (the QE asserts do not exist on `main`); post-fix must be `135/135` **plus zero `budget over-anchor` lines in the captured serial transcript** (that warning is the dev-lane stand-in for the QE assert the dev lane cannot run).
- `x86_64 debug core_task` — create_user/clone/spawn birth+teardown; `cleanup()` is the changed function.
- `x86_64 debug core_memory` — `stack_alloc` group (kernel-stack free deltas) and PMM/ResourceTracker zero-delta; **expect PMM `free_pages_` to be *lower* by 12×#tier-1-teardowns vs today** (the over-free removal) — any test that was implicitly compensated by that over-free is a real finding, not a regression to be blamed on the fix.
- `x86_64 debug proc_elf` — ELF finalize + `destroy_completed_tcb` credit change.
- `x86_64 debug configuration_build` — `#if`/`CONFIG_DEBUG` guard compile proof.
- `aarch64 debug task_core`, `riscv64 debug arch_riscv64` + `memory_vmm` — cross-arch parity (rv64 exercises the fallback in production semantics).
- **TCG protocol (hard constraints):** no `run_all_classes.sh` during diagnosis; sequence core_sched → core_task → core_memory → proc_elf → configuration_build → off-arch, one class at a time, stop on first failure. Size any timeout from the **measured** wall (first run sets the datum; never raise without a measured cause). Any red on the first attempt ⇒ identical-binary rerun + host-load note before it is called a conviction (LEARNINGS flake protocol). `preemption_needs_switch_blocked_higher`-class TCG-only legs are **not** regressions (KVM-confirmed green, issue #659 comment 7) — and `main`'s core_sched does not carry them.
- Every run appends its own `test_history.py` row; the 2×3 matrix remains release-gate-only and is not part of this fix.

**NOTE (superseded by operator 2026-12-06): the remote KVM station is available again — station re-gating (KVM legs, 2×3 matrix) is back in scope for the verification tail. Local TCG remains the diagnosis vehicle; station KVM is the gate vehicle.**

## SIL 3 / SAFETY RISKS

- **[S1] Over-free closed but free-count shifts:** `pages` shrinking 16→4 for tier-1 harness teardowns changes PMM accounting from corrupt to correct; any subsystem that depended on the extra frees will now show a leak — mitigation: core_memory/core_task/stack_alloc run **before** any claim of success; investigate any delta, never dismiss as pre-existing.
- **[S1] Credit still unbalanced on an unenumerated path** — mitigation: pairing table is exhaustive over `rg 'stack_phys_ *='` (7) and `rg 'release_memory_pages'` (8); `kstack_pages()` collapses 2 credit sites onto 1 definition; CONFIG_DEBUG slot-vs-geometry assert at every kslot teardown.
- **[S1] Derived geometry stale/zero on an exotic TCB** (hand-built fixture with `stack_phys_` set but `kernel_stack == nullptr`) — mitigation: guard falls back to the current `STACK_SIZE` expression (behaviour-identical to today for those TCBs; verified no such fixture sets `stack_phys_`).
- **[S2] Harness-rewind double credit (residual, R4):** a *pre-existing* TCB destroyed mid-test, then resurrected by `snapshot_restore` with `stack_phys_ != 0` while its earlier credit already landed, would credit twice on its next teardown. Not the current red (core_sched tears down only tasks it creates), but the tripwire is the detector — if it fires post-fix, boundary is the harness contract, not the pairing.
- **[S2] Reviewer confusion between "budget inflation" and "unaccounted consumers":** without the §5 scope proof an auditor could demand user-stack/table symmetry; mitigation: INV-BUD-10 printed in the spec with the four-point proof.
- **[S2] Release-build timing:** all new code is `CONFIG_DEBUG` or compile-time `#if`; the release leg's critical path (one atomic load + compare in `release_memory_pages`) must be confirmed unchanged by diff review, since the semester release gate is timing-sensitive.
- **[S3] `docs/specs/memory.md` §3.2 tier table was stale** (documented `{4096,4096,16384,…}`, real `{65536,16384,65536,…}`) — corrected; a doc-lie that directly obscured this defect.
- **[S3] Unclamped `release_memory_pages` intentionally retained** — a clamp would hide future pairing defects; observability is provided by the one-shot tripwire instead.

## OPEN QUESTIONS

- none (blocking). Non-blocking note for the auditor: the dev lane cannot execute the two QE asserts on `main`; acceptance evidence for the dev lane is therefore (a) the balanced ledger, (b) `135/135` core_sched, (c) zero `budget over-anchor` warnings over the full class, and QE re-gates on testbed for `139/139`.
