# PLAN: #657 — aa64/rv64 release link: register_supervisor_tests undefined (registry-vs-TU skew)

## PROBLEM

**Symptom (convicted twice by the dev lane, station logs).** `meson compile -C build/meson-aarch64-release`
and `-C build/meson-riscv64-release` fail at link with exactly one undefined reference:
`register_supervisor_tests()` from `src/kernel/test/test_registry.cpp:475`. x86_64-release links clean.
Same family as #655, different symbol set.

**Issue-body mechanism (as filed)** — "`test_supervisor.cpp` is excluded from the aa64/rv64 release TU set
(per-arch test file lists)". **That mechanism does not exist in this tree**, so this plan is built on
proving/disproving it before any edit:

1. `src/meson.build:20-41` discovers test TUs with a configure-time `find` over `src/kernel/test/*.cpp`
   whose **only** exclusions are the five FPU/SSE TUs. There is **no arch predicate and no buildtype
   predicate**. `src/meson.build:64-81` builds `generic_srcs` the same way (single gate:
   `external_test_dir == ''`, default `''`, `meson.options:17-19`; qemu_test.py never sets it).
   `src/meson.build:178-180` feeds that list to the link. ⇒ There are **no per-arch release TU lists**.
2. Independent of source inspection, the runtime class lists prove the TU is in the off-x86 set in debug:
   `AARCH64_CLASSES` / `RISCV64_CLASSES` both contain `servers` (`tools/meson/list_tests.py:24-43`), and
   the `servers` aggregate calls `run_supervisor_group()` (`test_registry.cpp:1312-1321`). Those classes are
   measured-green off-x86, so `test_supervisor.cpp` **links off-x86 today**.
3. The definition is unconditional: `test_supervisor.cpp:207 void register_supervisor_tests()`; the only
   guards in the file are `CONFIG_CAP_BROKER` (:32/:136) and `CONFIG_SUPERVISOR` (:92/:113) **inside test
   bodies**, never around the registration. The registry side is unconditional at all four reference
   points (`:254` decl, `:475` group fn, `:869` class row, `:1320` `servers` aggregate).
4. Precedent that this was already audited: `audits/plan-655.md:55-56` ("Test TUs enter the release link
   because `src/meson.build:20-41` puts **every** `src/kernel/test/*.cpp` into `generic_srcs` with no
   build-type filter; only the *registry* filters (`TF_RELEASE`)").

**Actual mechanism (the only one consistent with all four facts).** The configure-time `find` result is
baked into `build.ninja`. A builddir configured **before** `test_supervisor.cpp` landed keeps compiling the
registry (an older path, whose *content* changed and therefore recompiles) while never adding the new TU to
the graph ⇒ exactly one undefined symbol, on exactly the dirs that are stale. `.test-file-list-<arch>`
(`src/meson.build:43-47`) is the frozen artifact that records it. `tools/meson/qemu_test.py:344-375`
(`ensure_fresh_builddir`) wipes only on an LTO/buildtype *marker* mismatch, never on source-set drift, and
`tools/meson/build.sh` has no drift check at all. The defect is therefore a **build-graph desync with no
detector on the link path** — not a test-tree defect.

**Two in-tree detectors already exist and already catch this class; neither is wired to the link path:**
`tools/meson/tests/test_source_set.py:96-108` (`missing = expected_find − meson_introspect`, returns 1) and
`tools/meson/tests/test_gen_registry.py:7-13` (builddir file list vs fresh `find`, "fail-closed, no boot with
a divergent registry"). They run only under `meson test --suite host` (`tests/meson.build:37-53`).

## RETRIEVAL

Prior (cited, reused):
- graphify query `register_supervisor_tests test_registry release TU skew` → **USED** `test_registry.cpp`
  (community 38) + `test_expected_counts.hpp` (community 299) node set; **IGNORED** scheduler/vfs/logger
  noise (340 nodes cut).
- vault grep `supervisor.*release|registry-vs-TU` → **USED** `audits/plan-191-515-supervisor-m5.md`
  (supervisor registration provenance); no other coverage.

This run (planner, before first source read):
- `graphify query_graph "test_registry.cpp supervisor group test registration TF_RELEASE build inclusion"` →
  **USED** node set (`test_registry.cpp:319/1496/1469`, `test_expected_counts.hpp:15/344/365`) to target the
  registry/counts reads; **IGNORED** the 479-node BFS tail (syscall/scheduler/ipc).
- `graphify shortest_path "test_registry.cpp" → "test_supervisor.cpp"` → **USED** confirmation that the only
  edge between the two files is the symbol reference (no build-graph edge exists in the graph); **IGNORED**
  the rest.
- `obsidian_search_vault "supervisor"` → **USED** `audits/plan-191-515-supervisor-m5.md` (registration
  origin); **IGNORED** `audits/design-193-memmgr.md` (supervisor PD / mem-pressure, unrelated surface).
- `obsidian_search_vault "test_registry"` → **USED** `audits/plan-194.md:159` (the "registry call + TU +
  counts row land together" checklist) and `audits/plan-515*.md` (QE-owned-file boundary precedent);
  **IGNORED** design-review-554/558/590 (gate lists, unrelated).
- `obsidian_search_vault "undefined reference"` → **USED** `audits/report-20260921-191224.md` (**S2
  precedent**: release link input omitted → undefined refs; the fix was a build-input fix, not a test edit)
  and `audits/report-2026-10-10T12-51-42Z.md` (**S2**: guard asymmetry → undefined ref in a supported
  config). **Disposition:** both precedents say *fix the build input and pin the mechanism with
  nm/introspect evidence* — neither supports editing the test tree.
- Vault `audits/report-20261203-101500-655-code.md:24` → **USED**: the auditor explicitly recorded that the
  aa64/rv64 `register_supervisor_tests` gap was "not independently verifiable from this lane" ⇒ the
  mechanism is **unverified**, which is why step E below is a falsifier, not a confirmation.
- Vault `audits/plan-573-residuals.md:44` (E8) → **USED**: #657 already cited as the remaining link class,
  pre-existing, not absorbed into #655.

## AFFECTED FILES

Dev-owned (recommended path — **zero** `src/kernel/test/**`, zero kernel source, zero binary semantics):
- `tools/meson/test_tu_drift.py` — **new** host helper: configured-vs-on-disk test-TU comparison (single
  source of truth for the FPU exclusion set).
- `tools/meson/build.sh` — drift check + one `meson setup --reconfigure`, before `meson compile`.
- `tools/meson/qemu_test.py` — same check inside `ensure_fresh_builddir` (station/gate entry point).
- `tools/meson/tests/test_registry_tu_coverage.py` — **new** host test: every `register_*_tests()` referenced
  by `test_registry.cpp` has a definition somewhere under `src/kernel/test/` (tree-based, builddir-free).
- `tests/meson.build` — add that host test to the `host_tests` list (`:37-46`).
- `docs/specs/build-system.md` — configure-time-discovery caveat + the self-heal contract.
- `audits/plan-657.md` — this plan.

Explicitly **not** touched: `src/kernel/test/**` (QE/testbed-owned: `PROMPT-testdev.md:59` "All work occurs in
`src/kernel/test/`"), `src/kernel/test/test_expected_counts.hpp`, `tools/test-policy.tsv`, initrd test
config, `src/kernel/task/boot_sdf.*` (#655 stays scoped). **No QE code edit is expected this cycle** —
QE's deliverable is independent verification (see TEST STRATEGY).

## INVARIANTS & CONCURRENCY BOUNDARIES

- **No kernel-binary change.** On a correctly configured builddir the drift check is a no-op: identical TU
  set, identical objects, identical symbols. The reconfigure only restores the set the tree already defines.
- **Idempotency / zero extra invocations.** Drain-zero must not invoke meson at all (gate wall-clock and
  `outer_timeout` budgets depend on it). The check is one read of `.test-file-list-<arch>` + one `find`.
- **Fail loud, never silent; never wipe on drift.** A persistent drift aborts with the missing names; the LTO
  marker wipe stays the *only* wipe trigger (`qemu_test.py:344-375`). Doctrine precedent:
  `test_gen_registry.py:15-16` "fail-closed, no boot with a divergent registry".
- **No preprocessor-visible TU predicate may be invented.** The registry call stays unconditional; class
  membership stays arch-only (`test_expected_counts.hpp:15-20`, arch columns only) — the counts table cannot
  express a build-conditional registration, so no guard may be added.
- **ResourceTracker / RT paths:** untouched (host-side tooling only — no allocation, no locks, no IRQ-off
  window, no new syscall/errno, no scheduler interaction).
- **Cross-arch parity:** the helper is arch-neutral; acceptance runs on all three arches.

## OPTIONS

### Option A — QE guards the registry call "with the same TU-inclusion condition" (issue shape a)

- **Advantages:** smallest conceivable test-tree diff; zero build-system change.
- **Disadvantages:** **not expressible.** There is no preprocessor symbol for build-graph membership; any
  stand-in is semantically wrong: `CONFIG_SUPERVISOR` (1 debug / 0 release, `nexios_config.h:1761-1765`)
  or an arch macro would drop **8 registered supervisor/fail-safe tests** on the affected legs while
  `k_expected_counts` still declares `{"supervisor", 8, 8, 8}` (`test_expected_counts.hpp:174`, arch-only
  columns) ⇒ `[TCOUNT]` warning + silent coverage loss. It also does not fix the desync: the stale builddir
  simply stops complaining.
- **Audit impact:** would fail SIL 3 audit on two counts (count drift; masking a build-graph defect).
- **Test impact:** release legs lose the #191/#634 contract coverage; debug counts unchanged, hiding it.
- **Reversibility:** trivially revertable, but the drift class stays undetected.
- **Verdict:** **REJECTED** (this is the "do not stub the registration" boundary in a subtler form).

### Option B — "Include the TU in the release set with TF_RELEASE-appropriate registration" (issue shape b)

- **Advantages:** correct end state (TU compiled, registration unconditional, counts faithful).
- **Disadvantages:** **already true** in the build definition (`src/meson.build:20-41/64-81/178-180`); a QE
  edit adding `JARVIS_REGISTER_RELEASE_TEST` would *change* the release test subset (a behavioural change to
  the version gate) for a problem it does not have. As a *build-system* action it degenerates to "refresh the
  frozen discovery" — i.e. Option C.
- **Audit impact:** the QE-edit reading is REJECTED (unnecessary semantic change); the build-system reading
  is Option C.
- **Test impact:** none if not edited; count drift if edited.
- **Reversibility:** high, but it is a no-op.
- **Verdict:** **REJECTED as an edit; absorbed into C.**

### Option C (RECOMMENDED) — dev-owned drift guard on the link path + tree-based registry/TU coverage test

- **Advantages:** fixes the actual mechanism (frozen configure-time discovery); leaves the registry
  unconditional (no count drift by construction); converts a recurring, cross-issue S2 family (#655 sibling,
  `report-20260921-191224` sibling) into a one-line diagnostic; the detectors already half-exist
  (`test_source_set.py`, `test_gen_registry.py`) — this only wires them into the path that actually breaks.
- **Disadvantages:** touches host tooling that sits under the kernel-binary build path ⇒ full SIL 3 audit;
  one extra `find` per build (sub-second).
- **Audit impact:** production build/tooling ⇒ full chain (planner → plan audit → dev → code audit). No
  runtime code, no config change.
- **Test impact:** adds one host test (all three arches, host suite); QEMU classes unaffected.
- **Reversibility:** high (2 host scripts + 1 test + 1 doc paragraph; no kernel source).

### Option D — Ops-only: `meson setup --reconfigure` the two stale dirs, no code

- **Advantages:** unblocks the 2×3 gate today; zero diff; provable in one command.
- **Disadvantages:** recurs on every future TU addition (this is #655 → #657 → next sibling); leaves the gate
  able to report a link failure whose cause is a week-old configure.
- **Audit impact:** none (no diff to audit) — which is also why it cannot be *the* deliverable.
- **Test impact:** none.
- **Reversibility:** n/a.
- **Verdict:** **necessary first action, insufficient as the deliverable** ⇒ executed as E-gate step 5, then
  absorbed by C.

## RECOMMENDATION

**C, preceded by the mandatory falsifier E (no code before E).** Summary for the dev lane:

1. Run the **E-gate** (below) on the station. If it reproduces the mechanism (configured file list lacks
   `test_supervisor.cpp`, `test_source_set` fails naming it, reconfigure+compile links green with **zero**
   source edits) → implement C. This makes #657 a **build-system** issue: dev-owned, no QE code, no test-tree
   hunk, no count change (supervisor stays 8/8/8).
2. If E-gate **does not** reproduce (fresh reconfigure still yields the undefined symbol, or
   `test_source_set` passes while the TU is absent) → **HALT**, write the evidence into #657, do not edit
   code, and re-plan (revert discipline: no stacked guesses). Only in that branch does the defect live inside
   the test tree, and only then is a QE spec written — still **not** a guard; the shape would be a
   compile-visibility fix that keeps the registration unconditional.
3. Shape (a) and shape (b) as phrased in the issue body are **rejected** (see OPTIONS A/B).

## STEP-BY-STEP CHANGES

**E-GATE (mandatory evidence, station, read-only, zero edits — run before any code):**

1. `ls -l src/kernel/test/test_supervisor.cpp` — the TU is on disk (tree side OK).
2. `grep -c test_supervisor build/meson-aarch64-release/src/.test-file-list-aarch64` → **expect 0**
   (configured side stale); same for `build/meson-riscv64-release/src/.test-file-list-riscv64`.
3. `meson introspect build/meson-aarch64-release --targets | grep -c test_supervisor` → **expect 0**
   (absent from the link graph, not merely uncompiled).
4. `meson test -C build/meson-aarch64-release --suite host test_source_set` → **expect FAIL** printing
   `missing: ['…/src/kernel/test/test_supervisor.cpp']`; the same command on
   `build/meson-x86_64-release` → **expect PASS** (dir-age hypothesis; a PASS/PASS/PASS triple falsifies it).
5. **Falsifier:** `meson setup build/meson-aarch64-release --reconfigure && meson compile -C build/meson-aarch64-release`
   → **expect link green with zero source edits**; repeat for riscv64. If either run still reports
   `register_supervisor_tests`, stop at RECOMMENDATION item 2.
   Record all outputs in #657 (station evidence; local-only runs are not gate evidence).

**Implementation of C (only after E-gate reproduces):**

1. `tools/meson/test_tu_drift.py` (new): expose `FPU_EXCLUDED` (the five TU basenames), `on_disk_tus()`
   (walk `src/kernel/test/*.cpp`, apply `FPU_EXCLUDED`) and `configured_tus(builddir, arch)` (read
   `<builddir>/src/.test-file-list-<arch>`, drop empty lines); return `(missing, extra)` sorted. No side
   effects, no exit.
2. `tools/meson/build.sh`: after the `.lto-mode` block (`:49-61`) and before `exec meson compile` (`:62`):
   call the helper; on empty drift proceed unchanged; otherwise print
   `[HOST] test TU set drift (<arch>): N missing, M new` plus up to 10 names, run
   `"$MESON_BIN" setup "$BUILD_DIR" --reconfigure`, re-read the list, and on persistent drift print the exact
   `find`/`meson setup` remedy and `exit 3`. Never `rm -rf` here.
3. `tools/meson/qemu_test.py` `ensure_fresh_builddir` (`:344-375`): insert the same drift check after the
   marker logic; on drift print the same `[HOST]` line and run `meson setup … --reconfigure` (not
   `shutil.rmtree`), then re-verify and `raise SystemExit(3)` if still drifted. Keep the existing
   no-reconfigure path when drift is empty (idempotency invariant).
4. `tools/meson/tests/test_registry_tu_coverage.py` (new): parse `src/kernel/test/test_registry.cpp` for
   `register_([A-Za-z0-9_]+)_tests` **call sites** (strip `//` comments first — `:248` carries two
   declarations on one line), parse every `src/kernel/test/*.cpp` for
   `void register_([A-Za-z0-9_]+)_tests()` **definitions** (include `test_weak_stubs.cpp`; keep an explicit
   allowlist file for any future macro-generated symbol), and assert call sites ⊆ definitions with a
   named-symbol failure message. Exit 1 on a gap.
5. `tests/meson.build`: add `'test_registry_tu_coverage'` to `host_tests` (`:37-46`).
6. `docs/specs/build-system.md`: one paragraph — test-TU discovery runs at configure time
   (`src/meson.build:20-41`, frozen into `.test-file-list-<arch>`); a new test TU requires a reconfigure;
   both runners self-heal by reconfiguring and fail loud if drift persists; `host/test_source_set`,
   `host/test_gen_registry`, `host/test_registry_tu_coverage` are the detectors.

**Immediate unblock (ops, no diff):** after step 2 lands, `tools/meson/build.sh build/meson-aarch64-release`
and `… build/meson-riscv64-release` perform the reconfigure themselves; before that, run the E-gate step-5
commands.

## TEST STRATEGY

- **New tests (host, dev-owned):**
  - `tools/meson/tests/test_registry_tu_coverage.py` — asserts (i) every `register_*_tests()` referenced by
    `test_registry.cpp` has a definition under `src/kernel/test/`; (ii) `supervisor` specifically resolves
    (`:254/:475/:869/:1320` ↔ `test_supervisor.cpp:207`); (iii) a synthetic fixture (a registry line naming an
    undefined `register_zzz_tests()`) makes it exit 1 — detector self-test, so the gate cannot rot.
  - `tools/meson/test_tu_drift.py` — exercised through the two runners; plus a fixture-based check in the
    same host test file: a temp dir with a truncated `.test-file-list-<arch>` must report the TU as *missing*
    (positive control for the E-gate command itself).
- **Existing classes to run (station, one line each, test-history row mandatory per AGENTS):**
  - Link proof: `meson compile -C build/meson-aarch64-release`, `…-riscv64-release`, `…-x86_64-release` — the
    undefined set must be **empty** and `aarch64-elf-nm`/`riscv64-elf-nm` on `src/kernel-debug.elf` must show
    `register_supervisor_tests` as `T`.
  - Counts: `python3 tools/meson/qemu_test.py --arch aarch64 --build release --class dump-counts` → supervisor
    **8**, no `[TCOUNT]` warning; same for `riscv64`; `--arch x86_64 --build release --class dump-counts`
    unchanged.
  - x86_64 release regression: `--arch x86_64 --build release --class all` → 84/84 (release-gate baseline).
  - x86_64 debug contract: `--arch x86_64 --build debug --class servers` (83, contains supervisor x8) and
    `--arch x86_64 --build debug --class selftest` (CI gate class).
  - Host suites: `meson test -C build/meson-{x86_64,aarch64,riscv64}-release --suite host` → all green
    **including** `test_source_set` / `test_gen_registry` / `test_registry_tu_coverage`.
  - Style: `tools/meson/build.sh` / `make check-style` → **Errors 0**.
  - Off-x86 release *class* legs stay unmeasured ({core_basic,storage,ui} lists); this fix does not extend
    them — the 2×3 matrix gate is unblocked, not re-scoped.

## SIL 3 / SAFETY RISKS

- [S1] **A registry guard destroys safety-contract coverage invisibly.** Shape (a) would drop the 8
  #191/#634 supervisor/fail-safe tests from release legs while `k_expected_counts` (arch-only) still expects
  8 → WARN, not failure, and the loss is attributed to "config". — Mitigation: no guard; registry stays
  unconditional; acceptance pins `supervisor 8/8/8` via `dump-counts`.
- [S1] **Masking a build-graph desync is worse than the link error.** The link error is the only thing
  currently stopping a divergent registry from booting; a guard converts a loud stop into a silent partial
  suite (`test_gen_registry.py:15-16` doctrine). — Mitigation: Option C keeps the symbol required and adds a
  pre-boot detector.
- [S2] **Auto-reconfigure inside a gate path silently changes the graph under a measurement.** Evidence could
  be attributed to a configuration that was never the one built. — Mitigation: always print
  `[HOST] test TU set drift …` plus the reconfigure; never wipe; host parity tests must be green before the
  link result is accepted; record both in #657.
- [S2] **Mechanism may be wrong** (the failure could come from tree/container skew rather than builddir age —
  `report-20261203-101500-655-code.md:24` records the claim as unverified). — Mitigation: E-gate is a
  falsifier with an explicit HALT branch; no code before it reproduces; revert discipline applies.
- [S2] **Reconfigure blow-up on gate timeouts.** A reconfigure on a dir with changed `config_defs`/arch
  recompiles everything; station legs run under `outer_timeout`. — Mitigation: reconfigure only on detected
  drift; log elapsed; keep `.lto-mode` wipe rules unchanged.
- [S3] **Host-test parsing false positives** (`register_*` names on a shared line, macro-generated
  registrations, weak stubs). — Mitigation: comment stripping, multi-match per line, explicit allowlist
  seeded with `test_weak_stubs.cpp`, and the fixture self-test (iii).
- [S3] **Partial-guard regression risk** — four reference sites exist (`:254/:475/:869/:1320`); the coverage
  test must assert on the *set*, not on `:475` alone, so nobody can later guard a single site.
- [S3] **Doc drift**: without the `docs/specs/build-system.md` paragraph the next cycle re-derives this
  mechanism a third time (#655 → #657 → sibling).

## S1/S2 PRE-VERDICT GUESS

**Expected plan verdict: APPROVED in one round.** The mechanism claim is backed by four independent
witnesses (the build definition; off-x86 debug green via the `servers` aggregate; unconditional definition
plus four unconditional references; and the audited `plan-655.md:55-56` statement), the two rejected shapes
are rejected on *safety* grounds rather than style, and the E-gate is written as a falsifier with a HALT
branch.
**Likely audit challenge (one S2 round):** "why is a dev-owned host-tooling change justified when the issue
names test-tree files?" — answer pre-loaded in OPTIONS/RECOMMENDATION: the issue's stated mechanism does not
exist in the build definition, shape (a) is unimplementable without fabricating a predicate, and the counts
table is arch-only so a build-conditional registration cannot be expressed faithfully.
**Residual S2 carried into the code audit:** any silent-heal path that reconfigures without printing, and any
host test that keys on a single reference site.

## QE HANDOFF (deliverable text — no test-tree edit this cycle)

> #657 is a build-graph staleness defect, not a test defect. The registry call at
> `test_registry.cpp:475` (and `:869`/`:1320`) stays unconditional; `test_supervisor.cpp` is already in the
> release TU set by construction (`src/meson.build:20-41`). Do **not** add a `CONFIG_SUPERVISOR`/arch guard —
> it would drop the 8 #191/#634 supervisor/fail-safe tests from the release legs while
> `test_expected_counts.hpp:174` still expects `{8, 8, 8}`, i.e. exactly the count drift this issue forbids,
> plus a masked build-graph defect. QE deliverable is **independent verification only**: after the dev fix,
> re-run `--arch {aarch64,riscv64} --build release --class dump-counts` on the station and confirm
> `supervisor = 8` with no `[TCOUNT]` warning, then post the counts as the issue evidence. No
> `test_expected_counts.hpp`, `test-policy.tsv`, or initrd-config change is needed (counts unchanged).

## OPEN QUESTIONS

- Is the station's `build/meson-aarch64-release` (and `-riscv64-release`) builddir still on disk, so E-gate
  steps 2-5 can run against the exact dirs that produced the logs? If not, E-gate must recreate staleness
  (configure at a pre-#634 commit, then check out current main and compile); if that is not reproducible, the
  fallback acceptance is "fresh configure links green on all three arches + all three drift detectors green",
  and the mechanism is recorded as unreproduced-but-unfalsified.
