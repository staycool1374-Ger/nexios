# PLAN: Issue #654 — R-MEM tick tail reads PMM `free_pages_` non-atomically (§11.6) + byte-vs-page comment drift

**Objective:** close the two S3 §11.6 / docs-hygiene findings still open in-tree from
`audits/report-20261127-575-inc2-code.md` (lock-free tick-tail read of the PMM free counter;
"page counts" comment over byte operands) plus the third one in the same file (plain slot reads
under the Leaf lock) — with **zero PMM writer changes, zero test-file edits, zero arch divergence**.

**Scope in:** `pmm.hpp` read side (snapshot accessor + byte projection + access discipline),
`mem_pressure_notify.cpp` reads + comments, `docs/specs/{memory,oom-rt}.md` + vault mirrors,
one QE-owned stub test.
**Scope out:** any writer of `free_pages_`, the `free_pages_ref()` seam shape, `pmm.cpp`,
SMP enablement, `supervisor.cpp`, procfs/shell read sites (they inherit the accessor),
issues #648–#653.

## Retrieval record (check-7)

| Query | Disposition |
|---|---|
| graphify `query_graph` "PMM free_pages_ counter free_memory readers writers pmm_lock_" (BFS d3, 137 nodes) | **USED** — located `free_pages_`/`.free_memory()`/census nodes with pmm.hpp anchors (L233/325/409/457); graph has no `mem_pressure_notify`→PMM edge ⇒ files read as well (staleness doctrine) |
| graphify `query_graph` "mem_pressure_notify tick tail service_pending supervisor slot registration" (DFS d3, 100 nodes) | **USED** — community 275 (`service_pending`, `pulse_for`, `register_supervisor`, `latch`) confirms the poke path is Notify→`set_task_ready`, i.e. the tail must stay lock-free |
| obsidian search "free_pages_" / "byte-vs-page" / filename "575" | **USED** — `audits/report-20261127-575-inc2-code.md` (both findings verbatim, with the exact line refs), `audits/plan-575-closeout.md` steps 7/8, `audits/attribution-575-pmm.md` ("No free_pages_/bitmap_/owner_ writer: class (d) EMPTY") |
| obsidian filename "memory.md" / "oom-rt.md" | **USED** — vault mirrors `specs/memory.md` and `specs/oom-rt.md` exist ⇒ doc edits require a vault mirror in the same cycle |
| obsidian search "R-MEM" (scope audits) | **IGNORED** for spec authority — no R-MEM atomicity contract exists beyond `prompts/CODING_STYLE.md` §11.6; used only as issue history |

## AFFECTED FILES
- `src/kernel/memory/pmm.hpp` — new public `free_pages_snapshot()` (relaxed `__atomic_load_n`, header-inline, no lock/no alloc/no arch code); `free_memory()` becomes the **single** byte projection of that snapshot; access-discipline doc block on the `free_pages_` declaration and on `free_pages_ref()`.
- `src/kernel/memory/mem_pressure_notify.cpp` — three plain slot reads (`:40` used, `:41` id, `:44`/`:50` gen) → relaxed `__atomic_load_n`; `:91-92` comment rewritten to the byte domain with a provable bound; one line added to the `register_supervisor` doc. The two `PMM::free_memory()` call sites (`:87`, `:95`) are **unchanged** — they inherit the snapshot (rationale in step 5).
- `docs/specs/memory.md` — §5.1 consumer note: name the publish rule (snapshot accessor is the only lock-free read) and the seam contract (`free_pages_ref()` = quiesced snapshot boundary only).
- `docs/specs/oom-rt.md` — bounds sentence (`:128-132`) restated in the byte domain with the window-capped overflow proof (replaces "no overflow for any sane RAM size").
- Vault mirror `specs/memory.md`, `specs/oom-rt.md` — identical two edits via `obsidian_edit_note` (preserve frontmatter + wikilinks; vault is authoritative).
- `src/kernel/test/test_mem_handover.cpp` — **QE-owned**; dev lane supplies the stub spec (step 9) and never edits the file (test sanctity).
- **Untouched:** `src/kernel/memory/pmm.cpp` (all writers), `src/kernel/test/test_isolate.cpp` (seam call sites `:465`, `:1334`), `src/kernel/task/scheduler_tick.cpp`.

## INVARIANTS & CONCURRENCY BOUNDARIES

**Mechanism inventory (evidence, read-only):**
- Writers: every mutation of `free_pages_` in `pmm.cpp` (`:124`, `:196-197`, `:287`, `:301`, `:324`, `:388`, `:662`, `:1031`, `:1073`, `:1145`, `:1227`, `:1285-1286`, `:1469`, `:1500`) is a plain RMW executed inside `sync::IrqSpinLockGuard(pmm_lock_)` — `irq_spinlock_guard.hpp:11-24` ("disables interrupts (prevents ISR preemption on UP), then acquires the SpinLock"). Single writer domain, lock-serialized, IRQ-masked.
- Production readers: `mem_pressure_notify.cpp:87,95` (timer-ISR tick tail, lock-free), `procfs.cpp:847`, `shell.cpp:855,1942` (task context). Test readers: many, all quiesced or same-task.
- The tick tail is the **only ISR-context reader**; it cannot be the only plain reader (§11.6 is per *index*, not per severity).
- `free_pages_ref()` (`pmm.hpp:325`) returns `uint64_t&`; `test_isolate.cpp:1334` *assigns* through it. This is the seam that forbids a type change (candidate B).
- `std::atomic` is unavailable in this build: `src/kernel/vfs/vfs.hpp:129` — "`std::atomic` is unavailable under `-nostdinc`; `__atomic_*` builtins". The `__atomic` idiom is already used for the exported PMM words (`g_handover_pages_total`: plain write under the lock at `pmm.cpp:667`, relaxed read at `:680`) — the exact write-plain-read-atomic shape this plan adopts.
- `-smp` classes exist (BSP+APs, `MADT_MAX_CPUS`), so cross-CPU concurrency is a live forward risk even though the counter's writers stay lock-serialized.

**Candidate shapes:**
- **(A) snapshot accessor, writers untouched** — read side becomes a single relaxed `__atomic_load_n`; writers keep plain RMW under the IRQ-masked lock. Cost: ~6 lines. Risk: formal mixing (atomic read / plain write) remains under the C++ model — mitigated by 8-byte-aligned hardware atomicity on all three arches (a load is always a value the word actually held, never a bit mixture), by the single lock-serialized writer domain, and by an explicit ownership note (CODING_STYLE §11.6 second exit: "document single-threaded ownership explicitly").
- **(A′) A refined — one access point**: also route `free_memory()` through the snapshot, so *every* reader of the index (tick tail, procfs, shell, tests) uses the same atomic access. Strictly closer to "all-or-nothing per index" than literal A (which would leave three plain readers beside the new atomic one), zero call-site churn, byte domain preserved by construction.
- **(B) `std::atomic`/`__atomic` conversion of the counter** — the only *formal* closure, but: (i) `free_pages_ref()` becomes impossible as `uint64_t&` ⇒ `test_isolate.cpp:1334` + ~20 test files must change = QE-lane migration, multi-cycle; (ii) writers' plain `--/++` on an atomic is `seq_cst` RMW by default — a `lock xadd`-class instruction per page alloc/free on the RT allocation path (WCET regression) unless writers are annotated, which contradicts the issue's "writers untouched either way"; (iii) no behaviour gain today because writers are already IRQ-masked.

**Verdict: A′.** It removes every plain access on the read side, leaves the writer domain untouched and IRQ-masked, keeps `free_pages_ref()` byte-identical for the QE seam, is arch-neutral (compiler builtin, 8-byte aligned load on x86_64/aarch64/riscv64), and adds no lock, no allocation and no error path. **Residual (recorded as risk, not hidden):** formal atomic-read/plain-write mixing stays until SMP enablement makes B necessary — that is a follow-up, not a silent exception.

**Invariants:**
- **INV-654-1 (access discipline):** `free_pages_` is written only under `IrqSpinLockGuard(pmm_lock_)`; every read from a context that does not hold that lock goes through `free_pages_snapshot()`; `free_pages_ref()` is used only at quiesced test-snapshot boundaries.
- **INV-654-2 (byte domain):** the waterline compares bytes to bytes at every site. Pages never enter `mem_pressure_notify.cpp:97`; the only byte projection is inside `free_memory()`, so a page/byte mix-up is unrepresentable rather than merely commented.
- **INV-PMM-1 unchanged:** `free_pages_ == |{p in window : bitmap clear}|`; no writer, bitmap, census, or handover accounting is touched (the counter's derivation and maintenance text in `docs/specs/memory.md:140-151` stays true).
- **R-MEM INV-6 unchanged:** the waterline baseline remains the post-freeze free value (kept across `supervisor_snapshot_reset`); trip condition unchanged.
- **§11.6 complete for the slot indices:** after the change every access to `g_supervisor_used`/`g_supervisor_id`/`g_supervisor_gen` is an `__atomic` access (writers already were); no writer, no lock and no ordering changes.
- **Concurrency boundaries:** the read path takes no lock, no `IrqGuard`, no `pmm_lock_` from ISR context (INV-2 poke-path discipline, `scheduler_tick.cpp:1236-1239`), allocates nothing, and cannot reorder the poke. `ResourceTracker` is not touched. No new lock rank is introduced anywhere.

## STEP-BY-STEP CHANGES

1. `pmm.hpp`, `public:` immediately **before** `free_memory()` (~L230): add
   `static uint64_t free_pages_snapshot() noexcept { return __atomic_load_n(&free_pages_, __ATOMIC_RELAXED); }`
   with a Doxygen block stating: relaxed single-word snapshot; the only sanctioned lock-free read
   of the counter; safe from any context incl. ISR/panic; no lock, no allocation, no arch code;
   the value is one the counter actually held (8-byte aligned load), so worst case is one tick of
   waterline latency or earliness — never a torn value.
2. `pmm.hpp`, `free_memory()` body (~L233-235): replace `free_pages_ * arch::PAGE_SIZE` with
   `free_pages_snapshot() * arch::PAGE_SIZE`; append to its doc block: "Reads the counter through
   `free_pages_snapshot()` (issue #654) — this function is the single byte projection of the
   page counter; do not multiply the snapshot at a second site."
3. `pmm.hpp`, `free_pages_` declaration doc block (~L405-409): append the access-discipline
   paragraph (INV-654-1): plain RMW only under `IrqSpinLockGuard(pmm_lock_)`; all off-lock reads
   via `free_pages_snapshot()`; §11.6 disposition (atomic readers + lock-serialized writer domain;
   full atomic-object conversion is the SMP-enablement prerequisite, tracked as a follow-up).
4. `pmm.hpp`, `free_pages_ref()` doc (~L323-327): append "Mutable reference — test-isolation seam
   only (`snapshot_create`/`snapshot_restore`). Callers must be quiesced at a snapshot boundary;
   never call it from a concurrent or ISR context — that would reopen §11.6 on this index."
5. `mem_pressure_notify.cpp:83-100`: keep both `PMM::free_memory()` calls **as-is** (deliberate:
   step 2 makes them the snapshot projection; a second read shape at the call site would re-create
   the mixed-reader state this plan removes). Rewrite the `:91-92` comment to:
   "// (b) Waterline evaluation. Both operands are BYTES: the baseline was stored from
   `free_memory()` and `free_now` is the same accessor. No division. No overflow — window-capped:
   free <= HHDM_WINDOW_SIZE = 128 MiB, so `free_now * 100 < 2^34`; `100 - pct` cannot underflow
   (`CONFIG_MEM_PRESSURE_THRESHOLD_PCT` is `#error`-guarded to 1..100, `nexios_config.h:1560-1561`)."
6. `mem_pressure_notify.cpp:38-55` (`register_supervisor`): replace the three plain reads —
   `:40` `g_supervisor_used`, `:41` `g_supervisor_id` (hoist into a local first), `:44` and
   `:50` `g_supervisor_gen` — with `__atomic_load_n(&x, __ATOMIC_RELAXED)`; use the hoisted id
   local for `Scheduler::find_task()` and the hoisted gen local for both comparisons. Add one
   line to the function doc: "Every slot index is accessed atomically from every context (§11.6);
   the Leaf lock supplies the ordering, the loads are relaxed." No logic, no control flow, no
   write, no lock change (relaxed load is the identical instruction on all three arches).
7. `docs/specs/memory.md` §5.1 consumer note (~L156-160): insert two sentences — "The counter is
   published read-only through `free_pages_snapshot()` (relaxed atomic load); `free_memory()` is
   its only byte projection. `free_pages_ref()` is the quiesced snapshot/restore seam and must
   never be used as a live reader (INV-654-1)."
8. `docs/specs/oom-rt.md` (~L128-132): replace "No division, no overflow for any sane RAM size"
   with "Both operands are byte counts. No division. No overflow: the window is capped at
   `HHDM_WINDOW_SIZE` = 128 MiB, so `free_now * 100 < 2^34`; `(100 - pct)` cannot underflow
   (config guard 1..100)."
9. Vault mirror: apply the same two texts to `specs/memory.md` and `specs/oom-rt.md` with
   `obsidian_edit_note` (read etag first; preserve frontmatter and wikilinks).
10. QE hand-off (stub-first; dev lane only files the spec, QE writes the test on `testbed`):
    `JARVIS_TEST(mem_pressure_snapshot_byte_domain)` in `test_mem_handover.cpp` (class
    `mem_handover`) asserting (a) `free_pages_snapshot() == free_pages_ref()` at a quiesced point,
    (b) `free_memory() == free_pages_snapshot() * arch::PAGE_SIZE`, (c) after one `alloc_page()`
    the snapshot is `before - 1` and `free_memory()` is `before_bytes - PAGE_SIZE`, and (d)
    ResourceTracker delta 0 through `snapshot_restore`. Body may ship as `JARVIS_TEST_PASS()` first.

## TEST STRATEGY
- **New tests (QE-owned, stub-first per PROMPT-dev.md):** `mem_pressure_snapshot_byte_domain` —
  asserts the accessor/ref agreement, the byte projection identity, the ±1-page delta in both
  domains (this is the direct regression guard for the `:91-92` drift class), and a zero
  ResourceTracker delta. No new test for step 6: the slot reads are a codegen-identical
  annotation change, and `mem_handover` registration tests (idempotent, fail-closed other-live,
  takeover-on-death, poke) already exercise every read branch.
- **Classes to run (x86_64 debug, minimum):** `memory_pmm` (accessor + census/recount oracles,
  `test_pmm.cpp:243-284`), `mem_handover` (the whole R-MEM face: waterline, latch, poke,
  handover), `core_memory` (aggregate), `selftest` (CI gate). Rationale: these are the classes
  whose assertions read `free_memory()`/`free_pages_ref()` (`test_pmm`, `test_mem_handover`) or
  that house the R-MEM tests; no other class observes the counter's access shape.
- **Off-x86 (parity, debug):** `mem_handover` and `memory_pmm` on `aarch64` and `riscv64`
  (R-MEM is arch-neutral and #575 used `mem_handover` on all three arches).
- **Note on naming:** there is no `mem_pressure` class — the pressure/R-MEM tests live in
  `mem_handover` (`test_registry.cpp:932`); `memory_pmm` is the fine class, `core_memory` the
  aggregate (`:931`, `:1199`).
- **Builds:** `tools/meson/build.sh --arch {x86_64,aarch64,riscv64}` all green; `make check-style`
  Errors: 0 (the change adds no warning-class construct; `__atomic_load_n` is the in-tree idiom).
- **Identical-binary flake rule:** on any failure, rerun the *same* build artifacts twice *without*
  rebuilding before forming a new hypothesis; a failure that reproduces on the identical binary
  with the change reverted is still investigated (Rule B) but is not attributable to this diff.
  One test-history row per class run is mandatory.

## SIL 3 / SAFETY RISKS
- [S1] A lock-taking read (e.g. `IrqSpinLockGuard(pmm_lock_)` inside `service_pending()`) would put
  a spinlock take in the timer-ISR tail and violate the INV-2 poke discipline (`pmm_lock_` rank vs
  the Notify/scheduler path) — deadlock/rank-inversion class. Mitigation: the accessor is a bare
  relaxed load: no lock, no IRQ mask, no allocation, no error path; step 1 makes that explicit.
- [S1] Take-the-atomic-type route (B) breaks `free_pages_ref()`'s `uint64_t&` seam
  (`test_isolate.cpp:1334` assigns through it) — ~20 test classes would need edits the dev lane is
  not permitted to make, and an unannotated `std::atomic` would put a `seq_cst` RMW in the
  per-page alloc/free path (WCET regression). Mitigation: A′; B is deferred to the SMP-enablement
  prerequisite as a QE-lane migration + annotation change.
- [S2] Byte/page domain regression at a future call site: multiplying the snapshot by `PAGE_SIZE`
  next to a byte operand yields a 4096× mis-scale, i.e. a silent always-on or never-on waterline.
  Mitigation: single projection inside `free_memory()` (step 2 doc), byte-domain comment (step 5),
  and the new test's identity assert `free_memory() == snapshot * PAGE_SIZE`.
- [S2] Residual §11.6 formality: reads atomic, writes plain. Under the C++ model this is still
  mixed access; on hardware it degrades to a stale-but-real value (8-byte aligned load; writer
  serialized by an IRQ-masked spinlock). Mitigation: INV-654-1 doc at the declaration, ownership
  finding recorded here, follow-up issue for the atomic-object conversion before SMP enablement —
  the auditor must see this as a *bounded, documented* residual, not a closure claim.
- [S2] `free_pages_ref()` remains a plain writer reachable only from `test_isolate`; a future
  non-quiesced caller silently reopens the race. Mitigation: the seam doc in step 4 (grep shows the
  only production-adjacent users are the two `test_isolate` sites; nothing in `src/kernel` outside
  `test/` uses it).
- [S3] Doc/vault drift is how the `:91-92` finding was born. Mitigation: steps 7-9 land in the same
  commit as the code; vault mirror is part of the definition of done.
- [S3] `free_memory()` now carries a relaxed load where it previously read a plain word: on x86 the
  codegen is identical, on aarch64/riscv64 a plain `ldr`/`ld`; no debug/release divergence
  (CODING_STYLE §6) because the change is unconditional, not behind `CONFIG_DEBUG`.

## OPEN QUESTIONS
- Does the plan audit accept A′ as the §11.6 disposition for this S3 cycle (bounded residual +
  follow-up issue), or does it require formal atomic-object closure (B) now? If B is required, the
  cycle must widen to a QE-lane `free_pages_ref()` seam migration and a WCET annotation decision —
  confirm before implementation starts.
