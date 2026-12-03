# PLAN: #627 fix — fork's pre-publication hold must resolve the caller-owned unpublished child (pointer gate, not the id table)

## OBJECTIVE

Make `ProcSvc::fork` succeed for a child that is, by design, unpublished at hold time, without
weakening the hold table's fail-closed liveness contract and without touching the publication
ordering that INV-PROC-12 exists to protect.

Root cause (conviction recorded in `audits/plan-627.md` + issue #627 comments): `ProcSvc::fork`
installs the INV-PROC-12 hold **before** `Scheduler::add_task_err`, but `proc_tcb_caps::hold()`
resolves its target through `Scheduler::find_task` (the id table), and `id_table_insert` does not
run until `scheduler_registry.cpp:900` inside `add_task_err`. The unpublished child is therefore
unresolvable, the hold fails `PROC_ERR_STALE_PID` (= 3), fork fails closed with
`SYS_ERR_GENERIC_FAIL`, and `ProcSvc::fork` never returns a pid. Deterministic on every arch that
exercises fork; activated by the 11-25 `CONFIG_PROC_MGR` debug flip, which is also why the surface
is a *debug-only* regression (release ships `CONFIG_PROC_MGR=0`, `nexios_config.h:1899-1905`).

## SCOPE

### In (this cycle)

- Production fix in `src/kernel/proc/proc_svc.cpp`, `src/kernel/proc/proc_tcb_caps.{hpp,cpp}`,
  `src/kernel/cap/tcb_cap.{hpp,cpp}`.
- Contract/spec text in `docs/specs/microkernel-transition.md` (§8.8.2/§8.8.3) and
  `docs/specs/cspace.md` (§2.6 TcbCap factories).
- One `arch_aarch64` station gate run set, x86_64 no-regression suites, 3-arch build/link, style gate.
- QE-lane (separate, testbed branch, **not** this dev diff): one regression test pinning
  unpublished-target refusal on `hold()` plus table consistency of the new pointer entry point.

### Out

- Zero `src/kernel/test/**`, `src/lib/test.*`, initrd test-config, or `test_expected_counts` hunks
  from the dev lane (test sanctity). The QE test above is delivered on `testbed`.
- No change to `Scheduler::add_task_err` / `register_task` / `id_table_*` ordering, no new
  scheduler API, no knob change, no release-matrix rerun.
- `#644`, `#645`, `#655`, `#656`, `#614` — untouched (rationale in NON-GOALS).
- No `prompts/*`, ROADMAP, BUGS edits; no commits outside this cycle's own branch.

## RETRIEVAL ARTIFACTS (audit check-7)

- graphify `query_graph` "ProcSvc::fork pre-publication hold INV-PROC-12 id_table_find
  resolve_live_target" (depth 2) — **used**: landed on `carve_fork`
  (`proc_fork_carve.cpp:278`), `checked()/safe_copy_*` (not relevant), `find_task`
  (`scheduler.hpp:121`), `validate_id` (`:131`).
- graphify `query_graph` "hold() PID hold guard scheduler_registry add_task_err id_table_insert
  publication" (depth 2) — **used**: confirmed `Scheduler::add_task_err`
  (`scheduler_registry.cpp:866`), `id_table_insert`, `scheduler_lock_guard`,
  `validate_task_ptr`; this is the path that pins the 900-line insertion point.
- graphify `shortest_path` hold → add_task_err: not queried (the two nodes are already adjacent in
  the second subgraph) — **ignored**.
- obsidian `obsidian_search_vault` (vault `jarvis`) `"INV-PROC-12 pre-publication hold"` → 0
  matches — **ignored** (no vault note uses the invariant name); replaced by in-repo audit prior art
  `audits/plan-564-stageB.md:64` (INV-PROC-12 definition), `audits/plan-564-stageC.md:75`
  (INV-CARVE-3 "unpublished until complete"), `audits/plan-564-stageD.md:26`.
- obsidian `"627"` → 10 matches — **used**: `audits/plan-564-stageE.md` (aarch64 class is
  knowingly red and #627 owns it), `audits/report-2026-11-24T10-25-35Z-607.md:10,16` (#614 owns the
  `:415` leg, base-tree reproduction) — this settles the `:415` non-conflation below.
- Read directly (no vault substitute): `audits/plan-627.md` (the hunt), `proc_svc.cpp:82-139`,
  `proc_tcb_caps.cpp:49-476`, `tcb_cap.cpp:38-115`, `scheduler_registry.cpp:672-737,866-931`,
  `scheduler_id_table.cpp:36-139`, `task.cpp:1998-2049`, `test_process.cpp:856-993`,
  `test_aarch64.cpp:124-195,355-417`, `cap_broker.hpp:100-181`.

## MECHANISM RESTATEMENT (brief, cites the hunt)

1. `fork` verdict (deny-only, INV-PROC-11) → `carve_fork`/`clone` produces a TCB with a fresh
   monotonic id and a fresh generation, `state == READY`, **in no table**: `task.cpp:2024,2029,2049`
   and the carve analogue. INV-CARVE-3: "unpublished until complete".
2. `proc_svc.cpp:114-118` resolves the holder (`proc_mgr_holder()`, published PD task — fine).
3. `proc_svc.cpp:120-124` calls `proc_tcb_caps::hold(*holder, child->id, child->generation, &err)`.
4. `proc_tcb_caps.cpp:196` → `resolve_live_target` (`:90-108`) → `Scheduler::validate_id` **passes**
   (the id is below the `next_task_id_` high-water, `scheduler_id_table.cpp:46-48`) → `find_task`
   returns **nullptr** (no `id_table_insert` yet) → `PROC_ERR_STALE_PID` (= 3,
   `proc_errors.hpp:41`).
5. `proc_svc.cpp:122-123` destroys the unpublished child and returns `SYS_ERR_GENERIC_FAIL`.
   Consequence: no pid reaches userspace; `userspace/fork-marker.c` takes its `FORK-FAILED` leg, and
   `test_aarch64.cpp:192` sees `exit_code != 0` — the #627 signature (37/1 + PMM/Tasks leak).
6. **Second, load-bearing probe nobody has counted yet:** even if the `:196` gate were skipped, the
   mint at `proc_tcb_caps.cpp:258` → `TcbCap::create` → `tcb_cap.cpp:44-73` repeats the same
   `Scheduler::find_task` probe at `:48`. A "skip the resolve" fix therefore still fails, one error
   code later, as `PROC_ERR_HOLD_INSTALL_FAILED` (= 5). Both probes must be handed the pointer; this
   is the single most likely way a naive fix is misdiagnosed as "not the fix".

### (1) Is the id-table re-resolve load-bearing for a caller-owned unpublished child?

**No — and for that population it is a publication predicate wearing a liveness predicate's clothes.**

- The child's only reference is the `fork` frame's local `child` pointer. It is absent from
  `all_tasks_`, `id_table_`, the ready queues, `deadline_list_`, and the zombie list; nothing in the
  system names it. No ISR, no other CPU, and no userspace thread can obtain a reference, so it cannot
  be reaped, recycled, or terminated concurrently by anything except this very call frame.
- PID reuse is definitionally impossible in this window: `alloc_id` (`scheduler_id_table.cpp:72-94`)
  is monotonic with a live-id skip, so a never-published id cannot alias a live or tombstoned entry,
  and `validate_id` (high-water range gate) already passes for it. The generation check the re-resolve
  performs is a tautology at hold time (the caller reads `child->generation` two instructions earlier
  and nothing writes it).
- What the re-resolve *does* enforce here is **"is this id published?"** — exactly the dependency
  INV-PROC-12 forbids the pre-publication hold to have. For a *published* target the re-resolve is
  correct and must be kept: it is the generation/state gate for `hold()` proper and for `lookup()`
  (`proc_tcb_caps.cpp:422`). It is misplaced at the fork call site, not vestigial in the API.
- The property the probes were buying — "never mint a cap for a non-live TCB" — is fully preserved by
  validating the caller's pointer instead: magic, id equality, issued-id range, generation equality,
  and not-TERMINATED/REAPED are all checkable on the pointer without a publication probe (shape A).

## SHAPES AND TRADEOFFS

### Shape A — caller-owned pointer gate (RECOMMENDED)

Add a second, explicitly-scoped entry point that validates the **caller-supplied TCB pointer** in place
of the id-table probe, then runs the **identical** claim/mint/derivation/publish tail:

- `proc_tcb_caps::hold_unpublished(holder, target, err_out)`: gate =
  `validate_caller_owned_target(target)` ≡ `resolve_live_target` **minus** the `find_task` step
  (magic, `id != 0`, `validate_id(id)`, not TERMINATED/REAPED); then reads `id`/`generation`
  **once** into locals and calls the shared tail with `live_target = &target`.
- `cap::TcbCap::create_unpublished(live, target_id, target_gen)`: same shared alloc core, same
  checks, replacing only the `find_task` lookup with the supplied pointer (and adding the inert
  `target->id == target_id` identity assertion).
- `hold(pid, gen)` keeps the table probe verbatim: **byte-identical semantics.**

Tradeoffs: +1 file (`cap/tcb_cap.*`) in the diff; a new kernel-only factory with a lifetime contract
("the pointer must be the caller's own live, unreaped TCB"). Both are auditable in one screen. The
publication order, the hold table's state machine, the funnel, `release()`, and the guard test are
all untouched. Audit surface: the extraction must be a pure cut of `proc_tcb_caps.cpp:202-370` — no
lock hoisting, no reordering of the leaf-lock/CNode/derivation sequence (INV-DERIV-1).
S1 impact: none new; it removes an S1-class failure (fork always fails closed) and does not weaken a
single existing predicate.

### Shape B — move `id_table_insert` before the hold (fork path only) — REJECTED

Requires a new scheduler entry point ("reserve id") plus a rollback, because `add_task_err` does the
duplicate check and admission *before* insert (`scheduler_registry.cpp:873-895`).

- **Violates INV-PROC-12 by construction**: the invariant *is* hold-before-publication; this shape
  publishes first and then authenticates, so the invariant's text would have to be rewritten to
  describe a window it exists to forbid.
- **New resolvable-but-unadmitted window**: with an id_table entry in place, `Scheduler::find_task`
  succeeds from any CPU while `all_tasks_` does not yet contain the task (insert at `:900` sits
  after `all_tasks_.append` at `:896`). `kill(child_pid)` or any find_task-resolved operation can
  then terminate a task that was never published → `publish_task_death` fires for a non-task: death
  record + waiter wake for a pid userspace never received. That is exactly the fail-closed guarantee
  `proc_svc.cpp:110-113` documents as the reason for the ordering.
- **Circular value**: the hold would then resolve against a table entry this same code just wrote —
  the re-resolve authenticates nothing it did not author seconds earlier.
- Audit/S1: new S1 (death record for an unpublished task), new rollback path in an admission-critical
  function, and the invariant text degrades. Not acceptable for a one-cycle fix.

### Shape C — hold after `add_task_err`, roll back on hold failure — REJECTED

- **Death window**: the child is READY and enqueued (`scheduler_registry.cpp:907`) before the hold
  exists. On SMP another CPU may dispatch it, run its EL0 frame, and even terminate it before `:120`
  runs. The hold then either lands as `occupied` naming a dead target (permanent stale slot: the
  funnel already ran, `release_on_death` found nothing, and nothing re-runs it) or fails, forcing a
  rollback that must terminate a *live, possibly running* task.
- **Rollback cost/contract**: rollback = terminate + remove + death publication + waiter wake + PMM
  teardown for a child that was already admitted (quota consumed). INV-PROC-12's "no zombie birth, no
  parent wake" fail-closed contract is gone, and `ProcSvc::fork` would need a post-publication
  terminate path it does not have.
- Audit/S1: two S1s (slot leak on a dead target; terminate-a-published-child rollback). Rejected.

### (3) Guard-test semantics — which shapes preserve `test_process.cpp:881`?

The in-tree guard pins two things: (a) a hold on a **published, live** target succeeds and
(b) generation/pid mismatches refuse (`:978-992`). Its fixture comment (`:913-916`) states the
design rule "the hold target must be resolvable via the id table; an unpublished `create()`'d fixture
is unresolvable by design and `hold()` must refuse it" — note the test body does **not** currently
execute that refusal leg (the holder is the `create()`'d fixture; the *target* is
`Scheduler::current_task()`). That gap is what QE closes.

- Shape A: `hold()` is untouched → the documented refusal stays exactly true, and the new refusal test
  passes unmodified. `hold_unpublished` is a *separate* symbol, so the guard cannot go permissive.
- Shape B: `hold()` behavior is preserved but the *fork path* now depends on a table entry that the
  test's fixture would need published before the hold — the guard's premise ("unpublished ⇒ refuse")
  silently stops describing any live code path, and the QE test becomes unfalsifiable.
- Shape C: the guard still passes, but the invariant it guards is inverted in production. Worst case.

## RECOMMENDATION

**Shape A.** It fixes the defect at the call site that owns the lifetime, keeps publication order
(and therefore INV-PROC-12, the death-funnel contract, and the guard test) intact, adds no rollback
path, and confines the semantic delta to one new kernel-only factory plus one new hold entry point
whose accepted-target set is provably *identical* to `resolve_live_target`'s minus the publication
requirement. Nothing else in the tree changes behavior, including the `hold()` call in the guard test.

## AFFECTED FILES

- `src/kernel/cap/tcb_cap.cpp` — split `tcb_cap_alloc` (`:44-73`) into a shared core that takes an
  optional `const TaskControlBlock *live`; keep the existing check set and order for the
  `live == nullptr` leg (find_task path) so `create`/`create_supervised` are behavior-identical; add
  `create_unpublished` on the same core so `track_cap_object_add` fires exactly once per wrapper.
- `src/kernel/cap/tcb_cap.hpp` — declare `create_unpublished` with the lifetime contract documented
  (caller-owned live TCB, CREATOR_ONLY scope, same liveness checks against the supplied pointer).
- `src/kernel/proc/proc_tcb_caps.cpp` — add `validate_caller_owned_target` (the pointer twin of
  `resolve_live_target` minus `find_task`); extract `hold()`'s body `:202-370` into a file-static
  `install_hold(holder, target_pid, target_gen, live_target, err_out)` with **no** reordering; add
  `hold_unpublished` = gate + single-read of `id`/`generation` + `install_hold(..., &target, ...)`;
  select the mint factory inside `install_hold` on `live_target`.
- `src/kernel/proc/proc_tcb_caps.hpp` — declare `hold_unpublished`; extend the `hold()` doc block with
  the two-entry-point rule (pid+gen callers keep the table probe; ownership callers use the pointer
  path) and `@param` for the pointer precondition.
- `src/kernel/proc/proc_svc.cpp` — `fork()` `:120-121` calls `hold_unpublished(*holder, *child, …)`;
  update the INV-PROC-12 comment (`:110-113`) to name the pointer gate as the pre-publication
  resolution mechanism and to state why the id table cannot serve.
- `docs/specs/microkernel-transition.md` — §8.8.2 (`:875-877`) one clause: pre-publication target
  resolution is by caller-owned pointer, id_table membership being a *consequence* of publication;
  §8.8.3 protocol (`:883-890`) one sentence naming `hold_unpublished` as the fork-path entry point.
- `docs/specs/cspace.md` — §2.6 (`:242-255`) one sentence: `create_unpublished` is the third
  kernel-only TcbCap factory, CREATOR_ONLY, caller-owned live target, no syscall producer.

## INVARIANTS & CONCURRENCY BOUNDARIES

- **INV-627-1 (ordering preserved).** The hold is still installed before `add_task_err`
  (`proc_svc.cpp:120` before `:130`); `id_table_insert` stays at `scheduler_registry.cpp:900` after
  the duplicate check (`:873`) and admission (`:884-895`). No scheduler file is edited.
- **INV-627-2 (single binding read).** `hold_unpublished` reads `target.id` and `target.generation`
  **once** into locals and passes them by value into `install_hold`; the table entry and the wrapper's
  `(target_id, target_gen)` are the same read. No re-read after the mint window.
- **INV-627-3 (no acceptance-set widening).** `hold_unpublished`'s accepted set =
  `resolve_live_target`'s accepted set **minus** the publication requirement: magic == `TCB_MAGIC`,
  `id != 0`, `validate_id(id)`, `generation` equality, state ∉ {TERMINATED, REAPED}. It must not
  accept anything `hold()` would refuse on liveness grounds.
- **INV-627-4 (guard invariance / `hold()` byte-identical).** `hold(pid, gen)` keeps the table probe
  as its first statement; `lookup()` keeps `resolve_live_target` at `:422`. The guard test
  (`test_process.cpp:881-993`) must pass with **zero** test-file edits.
- **INV-627-5 (lock sequence unchanged).** `install_hold` preserves the exact take/release order of
  `proc_tcb_caps.cpp:202-370`: table Leaf lock → release → CNode `install` → derivation table →
  table Leaf lock (publish re-check). The table lock is never held across a CNode or derivation call
  (INV-DERIV-1); no new lock, no `IrqGuard` added, no logging inside any lock.
- **INV-627-6 (accounting).** One `track_cap_object_add` per minted wrapper (shared core only), one
  `g_live_holds` increment per claim; the admission-denial leg (`proc_svc.cpp:133`) releases through
  the unchanged table scan, which is keyed on `(holder, target_id, target_gen)` and therefore
  path-agnostic — it must return the slot to free for a hold created by either entry point.
- **INV-627-7 (allocation/blocking).** No allocation outside `MemPool::alloc(sizeof(TcbCap))`
  (already in the mint), no logging, no IPC, no blocking on the new path — it runs in syscall context
  exactly where `hold()` runs today.
- **Concurrency boundaries not crossed:** the child is unreachable by any other context for the whole
  window (no table, no queue, no link); `proc_mgr_holder()` resolution and the verdict RPC stay where
  they are (outside any lock, `proc_svc.cpp:86-93,114-118`); the death funnel
  (`release_on_death`, `:478+`) is untouched and cannot observe an unpublished target.

## STEP-BY-STEP CHANGES

1. **S0 — evidence gate before any production edit (mandatory, throwaway).** In a worktree, add one
   `[TEMP-627F]` serial print in the hold-failure branch `proc_svc.cpp:122-123` dumping
   `(int)hold_err`, `holder->id`, `child->id`, `child->generation`,
   `Scheduler::find_task(child->id) == nullptr`. Build `--arch aarch64 --build debug`, run
   `--class arch_aarch64` once on the station, tee the log. **Hard stop if** `hold_err != 3` or
   `holder->id == 0` or `find_task(child) != nullptr` (that would mean the holder-null leg
   `:115-118` or the mint leg `:258` is the fatal one → re-plan, do not proceed). Revert the
   instrument (`git checkout -- src/kernel/proc/proc_svc.cpp`), `grep -rn TEMP-627F src/` = 0, then
   start the real diff from a clean tree.
2. **`src/kernel/cap/tcb_cap.cpp`** — inside the anonymous namespace, rename `tcb_cap_alloc`
   (`:44-73`) to `tcb_cap_alloc_checked(uint64_t target_id, uint32_t target_gen,
   const TaskControlBlock *pinned_live)`; replace only the target-resolution step: `auto *target =
   pinned_live != nullptr ? pinned_live : Scheduler::find_task(target_id);` and insert
   `if (target->id != target_id) return nullptr;` immediately after the magic check (inert for the
   `find_task` leg, identity-binding for the pointer leg). Keep every other check, its order, the
   `MemPool::alloc` + placement-new + `mark_pool_backed` + `track_cap_object_add` sequence
   byte-identical. Keep a thin `tcb_cap_alloc(id, gen)` wrapper calling the core with `nullptr` so
   `create` (`:77`) and `create_supervised` (`:89`) are untouched.
3. **`src/kernel/cap/tcb_cap.cpp` / `.hpp`** — add
   `TcbCap *TcbCap::create_unpublished(const TaskControlBlock &live, uint64_t target_id,
   uint32_t target_gen)`: call the core with `&live`, then set `scope = CREATOR_ONLY`,
   `grantee_id = 0`, `grantee_gen = 0` exactly as `create()` does. Header doc: kernel-only, no
   syscall producer, the pointer must be a caller-owned live TCB the caller has not published or
   destroyed, same liveness checks as `create` but resolved from the pointer.
4. **`src/kernel/proc/proc_tcb_caps.cpp`** — add, in the anonymous namespace next to
   `resolve_live_target`, `bool validate_caller_owned_target(TaskControlBlock &target) noexcept`
   implementing INV-627-3 (`magic`, `id != 0`, `Scheduler::validate_id(target.id)`, generation is
   read by the caller, state ∉ {TERMINATED, REAPED}); no `find_task`.
5. **`src/kernel/proc/proc_tcb_caps.cpp`** — cut `:202-370` verbatim into a file-static
   `int install_hold(TaskControlBlock &holder, uint64_t target_pid, uint32_t target_gen,
   const TaskControlBlock *live_target, errors::ProcError *err_out) noexcept`; single edit inside:
   the mint at `:258` becomes
   `live_target != nullptr ? cap::TcbCap::create_unpublished(*live_target, target_pid, target_gen)
   : cap::TcbCap::create(target_pid, target_gen)`. Every lock take/release, `drain_reclaim` call,
   rollback, derivation step, publish re-check and return value stays where it is (INV-627-5).
6. **`src/kernel/proc/proc_tcb_caps.cpp`** — reduce `hold()` to: the unchanged
   `resolve_live_target` gate (`:194-201`, same `STALE_PID` on failure) followed by
   `return install_hold(holder, target_pid, target_gen, nullptr, err_out);`. Add
   `hold_unpublished(holder, target, err_out)`: gate → on failure set `STALE_PID` and return -1
   (the same typed error the publication probe used to produce) → else `const uint64_t pid = target.id;
   const uint32_t gen = target.generation;` → `return install_hold(holder, pid, gen, &target,
   err_out);` (INV-627-2).
7. **`src/kernel/proc/proc_tcb_caps.hpp`** — declare `hold_unpublished` with: role (pre-publication
   INV-PROC-12 entry point for a caller-owned, not-yet-published target), precondition (the caller
   holds the only reference and has not published/destroyed/terminated it; no other context can name
   it), accepted-set rule (INV-627-3), same return/err contract as `hold`, same lock discipline, and
   the explicit statement that `hold(pid, gen)` keeps the id-table probe and that callers holding only
   a `(pid, gen)` MUST keep using it.
8. **`src/kernel/proc/proc_svc.cpp`** — `:120-121`: `proc_tcb_caps::hold_unpublished(*holder, *child,
   &hold_err)`; extend the `:110-113` comment to: hold installed pre-publication; the target is
   caller-owned and cannot be published yet (`id_table_insert` happens at `add_task_err`), so the hold
   resolves it by pointer with the same liveness checks; failure still destroys the child with no
   death record and no waiter wake. No other line in `fork()` changes (verdict, carve/clone,
   holder-null, admission, release-then-destroy all untouched).
9. **Docs** — the three text edits listed in AFFECTED FILES; keep them to one clause/sentence each,
   invariant names spelled as in the spec (`INV-PROC-12`), no new invariant numbering introduced
   (the `INV-627-*` labels above are plan-internal and belong in code comments only where they already
   exist in this subsystem's style).
10. **Static self-check before audit** — `git diff` shows exactly 6 files; `grep -rn TEMP-627F` = 0;
    no `src/kernel/test/**` hunk; no `scheduler_*.cpp` hunk; `make check-style` Errors 0;
    `tools/meson/build.sh` green on x86_64 + aarch64 + riscv64 (debug) and `make release` link green
    with `CONFIG_PROC_MGR=0` (`cap/tcb_cap.cpp` must not acquire any proc/TU dependency).

## TEST STRATEGY

### New tests (QE lane, testbed branch — dev delivers the stub spec only, zero test/ hunks)

- `proc_hold_unpublished_gate` — in `test_process.cpp` beside `proc_hold_generation_guards_reuse`.
  Asserts, with a `create()`'d unpublished fixture as the *target*:
  (a) `hold(holder, fixture->id, fixture->generation)` returns -1 with `PROC_ERR_STALE_PID` and
  `live_hold_count()` unchanged — pins the design rule the existing test only documents;
  (b) `hold_unpublished(holder, *fixture)` returns a slot ≥ 0 with `PROC_ERR_OK` and
  `live_hold_count() == 1`;
  (c) `release(holder, fixture->id, fixture->generation)` returns `PROC_ERR_OK` and
  `live_hold_count() == 0` — proves the admission-denial release leg is path-agnostic (INV-627-6);
  (d) teardown: `fixture->cleanup(); delete fixture;` and ResourceTracker delta 0.
- `fork_marker_publishes_hold` (optional QE follow-up, needs a live PD): after a successful
  `ProcSvc::fork` the hold count is +1 and `lookup(child_pid, child_gen)` resolves; after the child
  is reaped the count returns to baseline. Stub-first; skip if the PD is unreachable (FALLBACK note).

### Verification matrix

| # | Host | Target | Runs | Pass rule |
|---|---|---|---|---|
| V0 | station | aarch64 debug, `--class arch_aarch64`, TEMP instrument | 1 | `hold_err == 3`, `holder->id != 0`, `find_task(child) == nullptr` (S0 gate) |
| V1 | station | aarch64 debug, `--class arch_aarch64` | 2 consecutive on the **identical** ISO sha256; a 3rd run if either differs | `38/0` (`test_expected_counts.hpp:276`) **and** the per-test PASS line for `aarch64_fork_marker_smoke` present in the serial |
| V2 | Mac or station | x86_64 debug, `--class process_lifecycle` | 1 | `20/0` (`:81`) |
| V3 | Mac or station | x86_64 debug, `--class proc_elf` | 1 | `147/0` (`:317`; debug-only per `test-policy.tsv:63`) |
| V4 | Mac | x86_64 debug, `--class selftest` | 1 | 0 failures |
| V5 | any | `tools/meson/build.sh` x86_64 + aarch64 + riscv64 (debug) and release link | 1 each | all green (release proves the `CONFIG_PROC_MGR=0` leg compiles the new code) |
| V6 | any | `make check-style` | 1 | `Errors: 0` |
| V7 (cost-gated) | station | riscv64 debug, `--class arch_riscv64` | 1 | `31/0` (`:279`); the riscv64 fork-marker sibling (`test_riscv64.cpp:~1313`) is the only other in-tree fork exerciser — run it if a station slot ≥ 400 s exists, otherwise record it as untested-off-x86 with the arch-neutrality argument |

- **Gate hierarchy:** V1 is the only functional gate for this defect. On x86_64 no scheduled class
  calls `ProcSvc::fork` at all (`test_process.cpp` exercises `TaskControlBlock::clone` +
  stubs, e.g. `:1014`), and the fork-marker binary is embedded for aarch64/riscv64 only
  (`packaging/meson.build:111-121`) — so V2-V4 are **no-regression** evidence, not fix evidence.
  State this plainly in the audit report so a green x86_64 run is never mistaken for proof.
- **Identical-binary rule:** record `sha256sum` of every built ISO/kernel per run; a green that
  contradicts an earlier red at the same sha256 is a flake and needs a 3rd run; never exonerate on a
  single green, never convict on a single red.
- **`:415` watched, not gated:** `aarch64_el0_fault_wakes_waitpid_parent` (`test_aarch64.cpp:355`,
  assert `:415` "saved-x0 PID return missing") lives in the same class. If it alone is red, record the
  row, cite `#614` (`audits/report-2026-11-24T10-25-35Z-607.md:10,16`; base-tree reproduction exists)
  and do **not** attribute it to this diff — but also do not silently pass the class: the fork-marker
  per-test line is the gate, and the `:415` red is reported on #627 as "pre-existing #614 leg
  observed in the same run". Never dismiss without the reference; never conflate.
- One `test_history.py` row per class run (harness default), measured wall time, `STATUS:` on any
  abnormal termination. No hand-edited rows.

## SIL 3 / SAFETY RISKS

- [S1] **Half-fix: only the `:196` resolve is bypassed, the mint probe at `tcb_cap.cpp:48` still
  fails** → fork fails with `HOLD_INSTALL_FAILED` (5) instead of `STALE_PID` (3), looks like "the fix
  did not work", and invites the shape-B/C drift on the second attempt. — *Mitigation:* both probes
  receive the pointer through one shared core (steps 2, 5); S0 pins the error code before/after with a
  throwaway instrument; the audit diff must show `find_task` absent from the `live != nullptr` path
  of `tcb_cap_alloc_checked` and present on all other paths.
- [S1] **Shape-B/C drift** (publication moved ahead of the hold, or hold moved after publication) —
  death record / waiter wake for an unpublished task, or a stale hold slot on a target that died in
  the window. — *Mitigation:* plan explicitly rejects both; the diff touches no scheduler file, so the
  `id_table_insert` site cannot move; `proc_svc.cpp` line order (`:120` before `:130`) is part of the
  audit checklist.
- [S1] **`hold_unpublished` accepting a non-caller-owned / freed pointer** (future misuse) → hold
  naming a recycled TCB, i.e. a lifecycle hole rather than a fail-closed refusal. — *Mitigation:*
  kernel-only factory + file-static gate; header contract states the single-reference precondition;
  the only in-tree caller is `fork` with a same-frame `clone`/`carve_fork` result; the `(pid, gen)`
  API keeps its probe so no external caller can reach the pointer path at all.
- [S2] **Torn binding**: re-reading `target.id`/`generation` between gate and table write. —
  *Mitigation:* INV-627-2 single read into locals before `install_hold`.
- [S2] **Lock-sequence drift during the extraction** (table lock hoisted across `CNode::install` or
  `DerivationTable::record` → INV-DERIV-1 violation, potential self-deadlock with the leaf rank). —
  *Mitigation:* pure cut of `:202-370`; audit instruction: diff the acquire/release lines one by one,
  expect an empty delta other than the mint call.
- [S2] **Accounting split**: a second mint body that forgets `track_cap_object_add` /
  `g_live_holds` → silent ResourceTracker leak that only shows up as a delta in an unrelated class. —
  *Mitigation:* one shared core; `create_unpublished` is three lines on top of it; V2 class delta 0.
- [S2] **Release-leg mismatch**: the admission-denial release (`proc_svc.cpp:133`) not matching an
  entry created by the new path → slot leak on every denied fork. — *Mitigation:* `release()`
  (`proc_tcb_caps.cpp:425-476`) scans by `(holder, target_id, target_gen)` only, never the id table;
  QE test leg (c) pins exactly this; a denied-fork scenario keeps `live_hold_count()` at 0.
- [S3] **No permanent observability** for a pre-publication hold failure (today it is silent; after
  S0's revert it stays silent) — a future regression of this exact kind is again invisible except as a
  userspace `FORK-FAILED`. — *Mitigation:* documented as a follow-up (a rate-limited
  `TASK + 19` dmesg row in the fork failure branch); deliberately **not** added here to keep the diff
  minimal and the audit surface small.
- [S3] **Off-x86 fork coverage is thin** (only aarch64/riscv64 embed the fork-marker). — *Mitigation:*
  V1 + optional V7; the fix is arch-neutral (no arch file touched); the 3-arch build/link leg is the
  parity proof, and the audit report states the coverage boundary rather than implying x86_64 proof.
- [S3] #627 is labelled *not* SIL 3, but the edited files are on the hold/lifecycle path
  (`proc_tcb_caps`, `cap/tcb_cap`, `proc_svc`) — treat this cycle as SIL 3 and run the full
  plan-audit → code-audit chain regardless of the label.

## ROLLBACK

- Single commit (or a 6-file patch) → `git revert <sha>` restores byte-identical behavior: no schema,
  ABI, table layout, dmesg code, or config key changes, so a revert needs no data migration and no
  follow-up cleanup. `git checkout -- <6 files>` is the equivalent in a worktree.
- Triggers for immediate rollback: V0 fails its gate; V1 red on the identical binary after the 3-run
  rule; any ResourceTracker delta in V2/V3; any `[SCHED] switch` / `report_corruption` / TIMEOUT in
  V1. Revert first, then re-hypothesise — never stack a second change on a disproven one.
- No knob/config to un-flip; no test-tree artifact to clean (`grep -rn TEMP-627F src/ tools/` = 0 is
  the pre-commit gate).

## NON-GOALS

- `#644`, `#645`, `#655`, `#656` untouched.
- **`#656` / FALLBACK-2 verified disjoint:** FALLBACK-2 is the cap-broker unreachable fallback
  (`cap_broker.hpp:121-135` gate doc, `:163-181` the FALLBACK-1..4 contract, `policy_gate`), reached
  from cap-enforcement call sites. This fix edits `cap/tcb_cap.*` (a wrapper factory whose include
  list is `tcb_cap.hpp, scheduler.hpp, task.hpp, mempool.hpp, resource_tracker.hpp, constants.hpp` —
  it never consults the broker) and `proc/*`. No `cap_broker` file is touched, no new `policy_gate`
  caller is introduced, and the broker-unreachable path is byte-identical.
- **`#614` / the `:415` leg is a separate follow-up, not covered:** that leg's child is produced by
  `ElfLoader::take_completed` + `Scheduler::add_task` (`test_aarch64.cpp:371-392`) — no
  `ProcSvc::fork`, no `proc_tcb_caps::hold`, no proc-mgr verdict (kernel caller bypasses it). The
  fixed path is not on its stack, so a green `:415` after this fix would be coincidence and a red one
  is not a regression from this diff. It stays with `#614` (already open, base-tree reproduced).
- No test-tree hunks by dev; no new test class; no knob flip; no release 2×3 matrix rerun (release
  ships `CONFIG_PROC_MGR=0`; only *build/link* is required); no `prompts/*`, ROADMAP, or BUGS edit;
  no `add_task_err`/`register_task`/`release_on_death`/`lookup` change; no dmesg code addition.

## OPEN QUESTIONS

- None blocking. Two plan defaults already fixed: (i) the S0 instrument is throwaway and the permanent
  `TASK + 19` fork-hold-failure dmesg row is a follow-up issue, not part of this diff; (ii) the
  riscv64 `arch_riscv64` leg (V7) is cost-gated on a ≥ 400 s station slot and is optional-but-recorded.
