# PLAN: #716 — make DEBUG spinlock-order bookkeeping interrupt-atomic on the local CPU

Base: branch `main`, tip `1dd37487ea2e7559bf52773d11655fbdf783a715` (read from `.git/refs/heads/main`). Planner only writes this artifact; no code changed.

## RETRIEVAL ARTIFACTS (mandatory, this session)

| Query | Tool | Disposition |
|---|---|---|
| `spinlock order tracking per-CPU held lock stack debug INV-C1 reschedule` | graphify `query_graph` | **used** — confirms the only consumers of the DEBUG stack are `sync/spinlock_order.cpp`, `SpinLock` (`spinlock.hpp:61-148`), INV-C1 (`scheduler_tick.cpp:1798`), `park_lock.cpp:244/730`, `irq_contract.cpp:132/140/157` and tests. No other writer exists. |
| `IrqGuard cli sti interrupts_enabled save restore flags arch x86_64 aarch64 riscv64` | graphify `query_graph` | **used** — confirms `arch::interrupts_enabled()/cli()/sti()` exist on all three arches through `hal/io.hpp`; no existing raw IRQ-save HAL primitive exists. |
| `obsidian_search_vault "spinlock order held lock stack INV-C1 716 ISR interleaving"` | obsidian (vault `jarvis`) | **used (empty)** — no prior vault entry for #716; fell back to in-tree sources `docs/specs/irq-preemption-contract.md`, `docs/irqguard-ledger.md`, `prompts/LEARNINGS.md`. |
| Issue #716 + 4 comments | GitHub `issue_read` | **used** — convicting evidence: 32 INV-C1 WARNs in red runs, census torn record `addr=0x0 owner=1 rank=2`; A/B with IrqGuard probe 6/6 clean; QE census in `test_mk_death.cpp` is QE-owned and must not be edited by dev. |
| Direct source reads | read/grep | **used** — `spinlock_order.cpp/.hpp`, `spinlock.hpp`, `irq_guard.hpp`, `io_impl.hpp` (all 3 arches), `irq_contract.cpp`, `park_lock.cpp:90-273,700-769`, `scheduler_tick.cpp:1580-1859`, `scheduler_registry.cpp:889-893`, `dmesg.hpp:341-412`, `logger.cpp:240-289`, `test_lock_order.cpp`, `test_park_lock.cpp:240-659`, `test_mk_death.cpp:600-768`, `test_registry.cpp`, `docs/irqguard-ledger.md`, `docs/specs/irq-preemption-contract.md`, `CODING_STYLE.md`, `LEARNINGS.md`, `AGENTS-KERNEL-BRIEFING.md`. |

## AFFECTED FILES

- `src/kernel/sync/spinlock_order.cpp` — add the DEBUG-only local IRQ-save helper `HeldLockIrqSave`; wrap every DEBUG access to `g_held[cpu]` (push, pop, readers, annotation, dump, find) in that scope; thread the sampled entry-IF into `lock_last_take`/`lock_last_release` and `HeldLock::take_if`; defer the rare rank-inversion dmesg push and one-shot unpaired-release Logger::warn until after the IRQ-off scope. No release-build code path changes.
- `src/kernel/sync/spinlock_order.hpp` — comment-only updates to `HeldLock`, `spinlock_note_acquire`, `spinlock_note_release`, `spinlock_held_by_current_count`, `spinlock_find_holder`, `spinlock_annotate_site`, `spinlock_dump_held` (state the #716 interrupt-atomic contract and that the DEBUG API/signatures do not change; release inline definitions untouched).
- `docs/specs/irq-preemption-contract.md` — §1 line 13 add the narrowly-scoped exception for the DEBUG spinlock-order save/cli/restore scope (restores exact sampled entry IF, no locks/logging/park inside); §2 line 30 record that the DEBUG order stack is now local-CPU interrupt-atomic (issue #716).
- `docs/irqguard-ledger.md` — update the `sync/spinlock_order.cpp` row note only (still **1** production `arch::IrqGuard` instantiation: `spinlock_order_reset_for_test`; the new helper is a raw save/cli/restore scope, NOT an IrqGuard, so the ledger count is unchanged).
- `audits/plan-716.md` — this plan (uncommitted artifact).

Explicit non-scope (do not touch): `src/kernel/test/**` (QE-owned, including `test_mk_death.cpp` census); `src/kernel/sync/spinlock.hpp` (lock semantics unchanged); `park_lock.cpp`; `scheduler_tick.cpp`; `irq_contract.cpp`; `arch/**` HAL headers/impls; `spinlock_held_depth_own/bump/drop` and release-build definitions; no new TU/config knob/test counts/ResourceTracker counters.

## INVARIANTS & CONCURRENCY BOUNDARIES

### INV-716-1 (no push/pop/read can interleave with a same-CPU ISR writer — deterministic argument)

1. `g_held[cpu]` is touched only through `own_held()` = `g_held[arch::cpu_index() % CONFIG_MAX_CPUS]`; every production accessor reads/writes its own CPU slot only. Cross-CPU code never mutates another CPU's `CpuHeldLocks` (only the atomic `overflow`/`unpaired` reader accessors exist, and those use `__atomic_load_n` / `__atomic_fetch_add`).
2. Every entry point that reads or writes `g_held[cpu]` obtains `HeldLockIrqSave` before its first access and releases it after its last access. Construction samples `arch::interrupts_enabled()` and then executes `arch::cli()`; destruction executes `arch::sti()` only if the sampled entry state was enabled.
3. Therefore, on a given CPU, hardware IRQ delivery is inhibited for the whole interval between the first and last `g_held` access: no timer ISR/task-switch ISR can run at any instruction boundary in that interval. A same-CPU ISR that takes/releases any ranked lock (`SpinLock::lock/unlock/try_lock → spinlock_note_*`) therefore cannot execute inside the window. If an ISR lands between `interrupts_enabled()` and `cli()`, it runs to completion before `cli()`; it cannot observe a partially-updated `g_held` (no update has started), and it restores entry IF=1, so the subsequent `cli() → update → sti()` remains correct. If entry IF was already 0 (ISR, IrqGuard scope, bare-cli range), `interrupts_enabled()` is false and `sti()` is never emitted.
4. Consequence: each `spinlock_note_acquire` push, `spinlock_note_release` pop, and `spinlock_held_by_current_count` read is linearizable with respect to same-CPU ISR writers. A torn record such as `addr=0, owner=1, rank=2` cannot be produced because no writer can interleave field stores with another writer's zeroing/pop or depth update.

### INV-716-2 (IF preservation and ISR/nested safety)

`HeldLockIrqSave` preserves the caller's exact entry IRQ state on every exit path: IF=1 → stays IF=1; IF=0 (ISR context, nested IrqGuard, bare-cli region, nested `HeldLockIrqSave`) → stays IF=0. It never unconditionally calls `sti()`; no `return`/loop occurs between the ctor and dtor without RAII destructor execution. The helper is DEBUG-only and never touches `arch::irq_guard_depth/owner/trace_*`.

### INV-716-3 (cheap critical section: no locks, no sti, no park, no allocation, no logging inside)

Inside every masked scope: no `SpinLock`/`Mutex`/`IrqGuard`/`ParkLock`, no `reschedule()`, no `sti()`, no `Logger`/serial writes, no `dmesg_push_sev` (deferred to after the scope), no allocation, no unbounded loop (loops bounded by `kMaxHeldLocks = 8` or `4` rank slots). Only registered reads (`cpu_index`, `Timer::ticks`, current-task atomic load), fixed-size array field copies, atomic `g_violations`/`overflow`/`unpaired` increments, and `g_lock_last` slot stores. The only function calls allowed inside are lock-free helpers already present in `spinlock_order.cpp` (`resolve_owner_id`, `own_held`, `lock_last_take`, `lock_last_release`).

### INV-716-4 (diagnostic value preserved; no IrqGuard trace pollution)

`take_if` / `rel_if` must record the caller's pre-mask entry IF (sampled by the helper ctor), not the post-`cli()` IF. `HeldLock::take_if`, `lock_last_take().take_if`, and `lock_last_release().rel_if` all receive the same sampled entry-IF bit. Owner id, cpu id, rank, site, depth, overflow, unpaired and violation counters keep their exact existing semantics. `arch::IrqGuard` is deliberately NOT used in the bookkeeping path because (a) its ctor writes the per-CPU depth/owner and 32-entry trace ring *before* `cli()`, so it is itself non-atomic w.r.t. an ISR at IF=1; (b) it would add 8+ ring/depth stores per lock take/release (hot path) and flood the 32-entry evidence ring; (c) it would perturb the lock-park predicate (`irq_guard_depth_own() != 0` and owner-token checks) from every lock take. `spinlock_order_reset_for_test` keeps its existing IrqGuard and is not changed.

### INV-716-5 (scope-end ordering for side-effect diagnostics)

The rank-inversion `dmesg_push_sev` calls are collected during the scope as a bounded array of unreported outer ranks (max 4, initialized `{}`) and emitted after the scope exits. The one-shot unpaired-release `Logger::warn` is recorded as a `warn_unpaired` bool and emitted after the scope exits. The one-shot latch itself is consumed inside the scope via an atomic exchange (replace plain `static bool noted_once` with `static uint64_t unpaired_noted = 0` + `__atomic_exchange_n(..., 1ULL, __ATOMIC_RELAXED) == 0`) so concurrent CPUs cannot double-log and the latch has no data race. `spinlock_note_release` still returns no early `return` from inside the masked scope; it sets `found` and leaves the scope.

### INV-716-6 (cross-CPU and release boundaries)

- `g_violations[4][4]`: increments remain `__atomic_fetch_add`; `g_violation_reported` remains a report-once approximation (plain bool, cross-CPU race pre-existing, diagnostic-only).
- `g_lock_last[512]`: per-slot writers are now same-CPU serialized by the outer scope; cross-CPU hash-collision slot tearing remains a pre-existing diagnostic-only limitation of `spinlock_lock_last` and is NOT widened or repaired by this change (record as S3 note/follow-up only if an audit requests it).
- Release builds: all changed definitions live under `#if defined(CONFIG_DEBUG)`; the release inline `spinlock_note_acquire/release` and `spinlock_held_by_current_count` (depth counter) are byte-identical. No control-flow/failure-policy divergence is introduced (the DEBUG stack is already the diagnostic layer; INV-C1 check and its warn/panic policy are unchanged). The release depth counter's own pre-existing non-atomic bump/drop at IF=1 is out of scope for #716 (no release behavior perturbation); if the auditor wants it tracked, file a separate issue rather than widening this patch.
- ResourceTracker: no `track_*` call, no PMM/MemPool/TCB/VFS/IPC object, no dynamic allocation; zero delta by construction.
- Cross-arch parity: the helper uses only `arch::interrupts_enabled()/cli()/sti()` already implemented by x86_64, aarch64 and riscv64 `hal/io_impl.hpp`; no arch-specific code, no new primitive.

## CONTRACT — target helper shape (exact semantics; coder implements in TU-local anonymous namespace under CONFIG_DEBUG)

```cpp
class [[nodiscard]] HeldLockIrqSave {
  public:
    HeldLockIrqSave() noexcept : irq_was_(arch::interrupts_enabled()) {
        arch::cli();
    }
    ~HeldLockIrqSave() noexcept {
        if (irq_was_)
            arch::sti();
    }
    HeldLockIrqSave(const HeldLockIrqSave &) = delete;
    HeldLockIrqSave &operator=(const HeldLockIrqSave &) = delete;
    HeldLockIrqSave(HeldLockIrqSave &&) = delete;
    HeldLockIrqSave &operator=(HeldLockIrqSave &&) = delete;

    bool entry_irq_enabled() const noexcept { return irq_was_; }

  private:
    bool irq_was_ = false;
};
```

Placed inside the existing anonymous namespace under `#if defined(CONFIG_DEBUG)` near `own_held()`; no header declaration, no new symbol.

## STEP-BY-STEP CHANGES

1. `src/kernel/sync/spinlock_order.cpp`: in the anonymous namespace under `#if defined(CONFIG_DEBUG)`, add `HeldLockIrqSave` exactly as in CONTRACT above. Include comments naming #716, the local-CPU atomicity argument, and why not `arch::IrqGuard`. Verify: no new include needed (`arch/io.hpp` already included at line 7); no release compilation change.
2. `src/kernel/sync/spinlock_order.cpp`: change internal signatures `lock_last_take(const void*, uint64_t owner, uint8_t rank, uint8_t take_if)` and `lock_last_release(const void*, uint64_t owner, uint8_t rank, uint8_t rel_if)`; replace their internal `arch::interrupts_enabled()` reads with the passed value (`slot.take_if = take_if`, `slot.rel_if = rel_if`). Do not change `spinlock_lock_last` public API or field layout. Update inline comments to say IF is sampled before the bookkeeping mask.
3. `src/kernel/sync/spinlock_order.cpp` — `spinlock_note_acquire`:
   - Declare initialized locals before the scope: `uint8_t report_outer_ranks[4] = {};`, `uint64_t report_outer_count = 0;`.
   - Open a nested block with `HeldLockIrqSave irq_save{};`; inside it: obtain `CpuHeldLocks &held = own_held();`, resolve `const uint64_t owner = resolve_owner_id();`, capture `const uint8_t entry_if = irq_save.entry_irq_enabled() ? 1U : 0U;`.
   - Keep the existing report-only order-check loop and violation `__atomic_fetch_add`; instead of calling `dmesg_push_sev` inline, when `!g_violation_reported[outer][rank]` set it true and append `outer` to `report_outer_ranks[report_outer_count++]` (outer values are rank enum 0..3; guard append with `report_outer_count < 4`; all initialized). The existing check order / outer<rank skip logic is unchanged.
   - Keep push branch: write `addr`, `owner_id`, `rank`, `site = nullptr`, `cpu`, `take_if = entry_if` into `held.entries[held.depth]`, then `++held.depth`; keep overflow atomic increment in else. Call `lock_last_take(addr, owner, rank, entry_if)` inside the block.
   - Close the block; after it, loop `idx = 0 .. report_outer_count-1` and call the existing `dmesg_push_sev` with the same SYNC+23 message and ctx `(outer_rank << 8) | rank`. No early return inside the block.
4. `src/kernel/sync/spinlock_order.cpp` — `spinlock_note_release`:
   - Declare initialized locals before scope: `bool found = false;`, `bool warn_unpaired = false;`, `uint64_t release_owner = 0;`, `uint8_t release_rank = 0;`.
   - Open block with `HeldLockIrqSave irq_save{};`; inside: `CpuHeldLocks &held = own_held();`, `const uint8_t entry_if = irq_save.entry_irq_enabled() ? 1U : 0U;`, `const uint64_t owner = resolve_owner_id();`.
   - Keep top-down pop-by-address loop exact: when found capture `release_rank = held.entries[i-1].rank`, shift entries down, `--held.depth`, zero top entry, call `lock_last_release(addr, owner, release_rank, entry_if)`, set `found = true`, break. Do not return inside the block.
   - If not found: replace `static bool noted_once` with `static uint64_t unpaired_noted = 0;`; call atomic exchange inside scope: `if (__atomic_exchange_n(&unpaired_noted, 1ULL, __ATOMIC_RELAXED) == 0ULL) warn_unpaired = true;`; increment `held.unpaired` via existing atomic fetch add; call `lock_last_release(addr, owner, 0xFF, entry_if)`.
   - Close block; after it, if `warn_unpaired` call `kernel::Logger::warn("lockorder: unpaired release (init-time unlock?)")` (exact existing string). Keep `(void)found;` or use found in a comment-free way to avoid unused warning (structure with if/else and no unused variable; no warning flags).
5. `src/kernel/sync/spinlock_order.cpp` — wrap the readers/writers, each with a scope spanning all `g_held` accesses and no calls to logging/locks inside:
   - `spinlock_held_by_current_count`: `HeldLockIrqSave irq_save{};` then `own_held()`, `resolve_owner_id()`, existing count loop; return count after the scope. (Destructor restores IF before caller resumes; no early return needed if `count` declared before scope and returned after.)
   - `spinlock_find_holder`: scope the search; capture `bool found = false; uint64_t found_owner = 0; uint8_t found_rank = 0;` inside; after scope write `*owner_out`/`*rank_out` (null-checked exactly as today; zero on not-found) and return found. Output-pointer stores happen with caller IF restored.
   - `spinlock_annotate_site`: scope search + `site` store; no early return inside the scope (set `found`, break; return after).
   - `spinlock_dump_held`: scope the bounded copy loop and return `n` after the scope; output arrays written exactly as today (any null pointers still skipped).
   - `spinlock_contract_check_clean`: no edit (delegates to protected count). `spinlock_order_reset_for_test`, `spinlock_violation_count`, `spinlock_overflow_count`, `spinlock_unpaired_release_count`, `spinlock_lock_last`: no edit (test reset keeps IrqGuard; accessors already atomic).
6. `src/kernel/sync/spinlock_order.cpp` top comments: update `CpuHeldLocks` comment "own slot touched only; ISR-serialized on UP" to state per-CPU slot, mutation serialized by `HeldLockIrqSave` in DEBUG (#716); update `LockLastEvent` comment to note same-CPU writers now occluded by the caller's save/cli/restore scope, cross-CPU slot sharing remains diagnostic-only.
7. `src/kernel/sync/spinlock_order.hpp`: comment-only edits on `HeldLock`, `spinlock_note_acquire/release`, `spinlock_held_by_current_count`, `spinlock_annotate_site`, `spinlock_dump_held`, `spinlock_find_holder`: document that in DEBUG all bookkeeping access is local-CPU interrupt-atomic via a short save/cli/restore scope (#716); take_if/rel_if record pre-mask entry IF; signatures unchanged; release branch untouched. Do not add new declarations or change `kMaxHeldLocks`.
8. `docs/specs/irq-preemption-contract.md`: amend §1 line 13 with a narrow exception: "(c) a scoped IRQ-save/cli/restore helper that restores the exact sampled entry state, used by the DEBUG spinlock-order bookkeeping only (`sync/spinlock_order.cpp` #716; scope contains no lock, no logging, no park, no allocation and no sti)". Amend §2 line 30 to state the DEBUG order stack push/pop/read is interrupt-atomic on its own CPU via that scope.
9. `docs/irqguard-ledger.md`: update the `sync/spinlock_order.cpp` row note from raw line number to `spinlock_order_reset_for_test` and note "1 site unchanged; #716 bookkeeping uses raw save/cli/restore, not IrqGuard". Do not change the count or add a row (no new production IrqGuard instantiation).

## TEST STRATEGY / VERIFICATION (machine-checkable)

### New tests (QE lane only — dev must not edit test files)
- **[QE] Stub recommendation (testbed branch, not part of dev diff):** add `lock_order_if_preserve` to `src/kernel/test/test_park_lock.cpp` (register in `register_park_lock_tests`, update `test_expected_counts.hpp` on testbed): take a ranked SpinLock with IF=1, assert IF=1 after `lock()` and after `unlock()`; inside `arch::IrqGuard` assert IF=0 after lock/unlock and remains 0 inside; verify `spinlock_held_by_current_count()` preserves IF in both cases; verify `spinlock_dump_held` on a held lock reports `take_if==1` when taken with IF=1 and `take_if==0` inside IrqGuard. This deterministically catches a missing restore or an entry-IF sample taken after cli. QE owns implementation and count row; dev runs existing classes only.

### Build / static gates
- [ ] `python3 tools/validate_style.py --quiet` → exit 0 (Errors: 0).
- [ ] Build x86_64 debug/release and aarch64/riscv64 debug/release via canonical runner/build:
  `python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class synchronization_lock_order` (build + run);
  `python3 tools/meson/qemu_test.py --arch x86_64 --build release --class selftest`;
  `python3 tools/meson/qemu_test.py --arch aarch64 --build debug --class synchronization_lock_order`;
  `python3 tools/meson/qemu_test.py --arch riscv64 --build debug --class synchronization_lock_order`.
  All must compile/link green and pass.
- [ ] Verify release code is behavior-identical: inspect `spinlock_order.cpp` diff has every change inside `#if defined(CONFIG_DEBUG)`; optionally compare release object/disassembly for the changed translation unit against baseline (no new symbols/instructions in release).
- [ ] `grep` audit: all accesses to `g_held[` in DEBUG functions are within a `HeldLockIrqSave` scope; no `arch::sti()` inside a scope except helper destructor; no `Logger`/`dmesg_push_sev` inside a scope; no `arch::interrupts_enabled()` after `cli()`.

### Existing test classes (smallest applicable, x86_64 debug unless noted)
- [ ] `python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class synchronization_lock_order` — `test_lock_order.cpp` + `test_park_lock.cpp` (lock order, violation report-once, reverse release, `irq_contract_no_spinlock_at_reschedule`, `test_park_lock_if_preserve`, park tests). Must be 0 failures; watch for IF preservation, park counts, ResourceTracker delta 0.
- [ ] `python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class scheduler_core` — `resched_park` tests + scheduler core; verifies park predicate/UN-C1 interactions and no tick/park regression.
- [ ] `python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class ipc_core` — `ipc_inv4b` checks `spinlock_held_by_current_count()==0` around wake/sender paths.
- [ ] `python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class synchronization_irq_guard` — IrqGuard/irqguard-audit tests (helper must not affect depth/park predicate).
- [ ] `python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class servers_daemon_restart` — targeted `mk_death` tests including `mk_death_waiter_wake_storm` (QE census intact; dev does not edit the test).
- [ ] `python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class servers` — aggregate including mk_death; local TCG baseline pass.
- [ ] `python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class smp_multicpu` (with `-smp 2` per class gate) — SMP paths, if KVM/2-CPU runner is available; TCG baseline otherwise.
- [ ] Release: `python3 tools/meson/qemu_test.py --arch x86_64 --build release --class selftest` and `--build release --class servers` — release policy unchanged, 0 failures.
- [ ] KVM acceptance (the actual #716 gate): on the KVM station/dev scratch container with `/dev/kvm`, x86_64 debug, `-smp 2`, run `servers` 6 consecutive times (same shape as dev's A/B): `python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class servers` per run, tee each log to `/tmp/jarvis-hunt-716-<YYYYMMDD-HHMMSS>.log`; assert every run has **0** `sched: spinlock held across reschedule` WARNs, **0** `spinlock_contract_check_clean("storm")` trips (storm test reaches PASS), **no** leak line from teardown on that assert; record the 6-run tally and file path as an issue comment. Do not dismiss unrelated #647/#719/iocd shapes — note them separately per issue.
- [ ] After every class run, verify test-history row appended automatically by `qemu_test.py` (or run `python3 tools/meson/test_history.py` if invoked otherwise); never hand-edit rows.
- [ ] ResourceTracker: every listed class reports no LEAK delta attributable to the changed path; total tracker deltas 0.

### Acceptance mapping
- A1 deterministic interleave proof: INV-716-1/2/3 above + [QE] `lock_order_if_preserve` stub.
- A2 KVM repeated `servers`: 6/6 clean for INV-C1 WARN count and storm contract; keep log path/tally in issue #716.
- A3 no new ResourceTracker delta: no `track_*` edits; class runs clean.
- A4 style/validate clean: `validate_style.py --quiet` exit 0; 3-arch builds green.

## ROLLBACK

- Single-file production functional change (plus comments/docs): if any gate fails, `git checkout -- src/kernel/sync/spinlock_order.cpp src/kernel/sync/spinlock_order.hpp docs/specs/irq-preemption-contract.md docs/irqguard-ledger.md` (or revert the single commit) returns the tree byte-for-byte to baseline `1dd37487e`.
- No persistent state, no migration, no config/ABI/test-count change, no ResourceTracker impact, release paths untouched → rollback has no side effects.
- Revert discipline: if KVM evidence remains red after the fix, do not stack a second change; revert and re-form a hypothesis with the census/evidence (3-attempt circuit breaker applies).

## SIL 3 / SAFETY RISKS

- [S1] Interrupts left disabled because the save/restore scope is opened and never closed (leak or path skip): the helper is stack-RAII with a non-throwing destructor, no `return`/early exit from the scope in any modified function, no exceptions/longjmp in the code; code review + IF-preserve tests cover.
- [S1] Logging/serial or a lock inside the IRQ-off window (`Logger::warn`, `dmesg_push_sev`, `SpinLock`) could deadlock/starve the timer: keep only the fixed array/atomic bookkeeping inside the scope; rank-inversion dmesg and unpaired Logger::warn are emitted after the scope; no lock/park/sti inside; verified by grep audit and build.
- [S1] Recording `take_if`/`rel_if` after `cli()` would always store 0 and destroy the #545/#716 diagnostic: sample entry IF before cli via `HeldLockIrqSave::entry_irq_enabled()` and pass it to both the HeldLock push and lock_last_take/release; [QE] test asserts take_if values; census keeps meaning.
- [S2] Using `arch::IrqGuard` in the bookkeeping path would itself be non-atomic (its ctor writes depth/ring before cli), floods the 32-entry evidence ring, and perturbs the park predicate (`irq_guard_depth_own`): rejected; raw save/cli/restore scope touches no IrqGuard state; ledger count unchanged.
- [S2] Nested/ISR context: a naive unconditional `sti()` would enable IRQs inside an ISR or a bare-cli region: helper restores only when entry IF was enabled; ISR entry IF=0 path never emits sti; nested save scopes stack correctly; park/ISR contract tests cover.
- [S2] SMP/cross-CPU limitations: `g_held` slots are per-CPU (disjoint); `g_lock_last` hash-slot collisions across CPUs remain a pre-existing diagnostic-only race, not part of the INV-C1 path; do not over-claim; track as S3 follow-up if needed.
- [S2] Debug hot-path timing perturbation (cli/sti around every lock take/release in DEBUG only): bounded loops (≤8 entries, ≤4 ranks), no allocation/locks; release unchanged; run scheduler/lock/ipc/servers classes for timing regressions; if a timing-sensitive test regresses, inspect delta before widening scope.
- [S2] Debug/release bookkeeping divergence is intentional existing architecture (DEBUG stack vs release depth counter); failure policy unchanged; release depth counter's own non-atomic bump/drop is out of scope and not altered (no release behavior change). Flag separately if auditor requires a follow-up issue.
- [S3] Comment/spec drift: update `spinlock_order.cpp/.hpp` comments, `docs/specs/irq-preemption-contract.md` §1/§2, `docs/irqguard-ledger.md` note; keep style rules (initialized locals, descriptive names, references over pointers, no const_cast, no allocation, no exceptions/RTTI) and 3-arch compile parity.

## OPEN QUESTIONS

- none blocking. Optional QE decision: whether to add the proposed deterministic `lock_order_if_preserve` stub on `testbed` (dev does not modify `src/kernel/test`).
