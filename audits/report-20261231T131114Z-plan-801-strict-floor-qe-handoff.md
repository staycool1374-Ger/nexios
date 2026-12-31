# SIL 3 PLAN AUDIT — Issue #801 revised plan (`audits/plan-801-strict-floor-qe-handoff.md`)

- Timestamp (UTC): 2026-12-31T13:11:14Z
- Auditor: nexios-audit (read-only)
- Tree audited: branch `main`, `HEAD = dd9bcb6e6` + dirty working tree
  (`git status`: `M docs/specs/scheduler.md`, `M src/kernel/task/scheduler.hpp`,
  `M src/kernel/task/scheduler_tick.cpp`; the strict-floor/READY-removal edits
  are uncommitted). `wc -l`: `scheduler.hpp` 2304, `scheduler_tick.cpp` 2008,
  `scheduler_dispatch.cpp` 140.
- Prior artifacts checked: `audits/plan-801-floor-liveness.md`,
  `audits/report-20261231T122133Z-plan-801-floor-liveness.md` (APPROVED),
  `audits/report-20261231T123244Z-code-801-floor-liveness.md` (r1 REJECTED),
  `audits/report-20261231T123621Z-code-801-floor-liveness-r2.md` (APPROVED),
  `audits/pending_patch.diff` (STALE — see F2 / verified section).

## DECISION: REJECTED

Blocking findings: F1 (footprint ceiling for `scheduler_dispatch.cpp`),
F2 (fail-closed STEP 1 gate is factually wrong against the current tree),
F3 (blocking D1 recommendation contradicts the stated invariant/test and has
no implementation design), F4 (`request_yield_to` is a silent no-op for EDF
targets while the invariant promises otherwise), F5 (blocking D2 station gate
unverified; probe log/marker path mismatch), F6 (STEP 7 builder commands do
not exist in this repository). Non-blocking precision/process findings:
F7–F10.

## FINDINGS (required changes)

### F1 — BLOCKING [S2, footprint gate] `scheduler_dispatch.cpp` has only 1 line of headroom; STEP 3 puts the fallback lambda there
Evidence:
- `tools/meson/footprint-manifest.txt:443`:
  `src/kernel/task/scheduler_dispatch.cpp 141 0 141`; current `wc -l` = 140
  → ceiling headroom = **1 line**.
- `tools/meson/footprint-manifest.txt` other targets: `scheduler.hpp 2304 0 2304`
  (current 2304, 0 headroom), `scheduler_tick.cpp 2010 0 2010` (current 2008),
  `scheduler_queue.cpp 873 0 873` (current 873), `scheduler_switch.cpp 1586 0 1586`
  (current 1582), `scheduler_registry.cpp` 1091/1091, `scheduler_watchdog.cpp`
  569/569 — **no** scheduler file has room for the described ~10–20 line lambda.
- `tools/meson/build.sh` runs `tools/meson/check_footprint.py` (per-file
  "over per-file ceiling" error) on every build, so a ceiling overrun fails the
  build gate. The file has only 26 comment lines + 15 blank lines total.
- The plan contradicts itself: STEP 3 adds the lambda + comment fix + dispatch
  steps to `scheduler_dispatch.cpp` with **no** line-neutral requirement, while
  the risk table (plan line 62) claims "new logic goes to
  `scheduler_dispatch.cpp` (separate budget)" — there is no separate budget;
  the per-file ceiling is +1 line.
Required: state the concrete line budget for `scheduler_dispatch.cpp` and the
mechanism that fits the fallback within the 141-line ceiling (e.g., explicitly
account for condensing named comment blocks, with the paid-for line count), or
a governed manifest/`EXPECTED_DELTAS` update as a separate audited step (not
silently assumed). Add the footprint gate
(`tools/meson/check_footprint.py --root . --manifest tools/meson/footprint-manifest.txt`)
to the STEP 7 evidence list.

### F2 — BLOCKING [S2, fail-closed tree identity] STEP 1 checks (a) and (d) fail on the actual correct tree; stale `pending_patch.diff` statement partly wrong
Evidence (current working tree):
- `grep -n yield_hint src/kernel/task/scheduler_tick.cpp` returns **7** lines,
  not 4: `:97, :112, :1300, :1313, :1321, :1324, :1794`
  (`:1313` = `rate_monotonic_schedule(bool yield_hint, …)` parameter,
  `:1321` and `:1794` = comments containing `yield_hint`).
  Plan STEP 1(a) and INVARIANT line 24 state the accepted tree may have
  `yield_hint` "at :97, :112, :1300, :1324 and nowhere else". Executed as
  written, the gate rejects the correct tree and invites the dev to rename the
  parameter or edit comments in a 2-line-headroom file.
- `docs/specs/scheduler.md:107` reads `… A bare `need_resched` / `yield_hint`
  latch never lifts the floor …` — the plan's literal quote
  `"A bare need_resched / yield_hint latch never lifts the floor"` has no
  backticks and therefore does **not** match as a literal substring.
- STEP 1(b) (`:1410` = `if (harness_nonpreempt && !explicit_yield &&`) and
  STEP 1(c) (`:1529` = `if (!explicit_yield && current->state == TaskState::RUNNING) {`)
  match the tree. The stale-patch direction is correct: `audits/pending_patch.diff`
  encodes the reverted `yield_hint`-lift variant (`harness_nonpreempt &&
  !yield_hint && !explicit_yield`, spec row "with neither an entry yield_hint
  latch nor an explicit … token").
Required: correct STEP 1(a)/(line 24) to the exact 7-line expected set (or a
precise regex that distinguishes plumbing/scrub-gate/comment uses from
floor/guard expressions); replace STEP 1(d)'s literal with a regex/full exact
string (or match `never lifts the floor`); record the expected tree SHA in the
plan/audit request alongside the gate.

### F3 — BLOCKING [S1/S2 design] D1 (restrict `yield_any` to non-FIXED) contradicts the plan's own invariant/test and has no mechanism
Evidence:
- INV-801-TOKEN-1 (plan line 19): `request_yield_any()` → `floor = 0`
  "(all candidates)"; test pin `yield_any_zeroes_floor` (line 50):
  "highest READY candidate dispatched (waiver still usable for AUTO/EDF waits)".
  D1's recommended YES (floor waived only for `SchedPolicy::AUTO`/`EDF`) is a
  different contract, so the plan cannot be implemented as approved-then-D1-YES
  without restating invariants/steps/pins.
- No implementation is specified. `next_task(floor_prio, yield_target_id)`
  receives only `floor_prio`; a `yield_any` waiver and an INV-801-READY-1
  floor-0 (READY/BLOCKED current) both pass `0`, so `next_task` cannot tell
  "blanket waiver" from "non-RUNNING floor 0" without a new parameter (adds to
  files at 0/1-line caps — see F1).
- `SchedPolicy::FIXED` is only consulted in `edf_eligible()`/`set_sched_policy`
  (`scheduler_queue.cpp:56,61,649`); FIXED and non-EDF AUTO share the same
  priority bitmap. With a per-candidate policy floor, a lower-priority FIXED
  head blocks a non-FIXED candidate below it: returning `nullptr` starves the
  awaited task (liveness regression), while skipping the head violates the
  "O(1), no queue walk" invariant unless a policy-aware structure/mechanism is
  designed. Neither option is analysed.
- Also unresolved: under D1, does a READY current (floor 0 per INV-801-READY-1)
  still waive the floor for lower FIXED candidates? Answer changes the residual
  hazard record (line 58).
Required: resolve D1 in the plan. If YES: specify the exact mechanism
(interface, head-skip/starvation handling, interaction with INV-801-READY-1,
line-neutral/cap accounting) and rewrite INV-801-TOKEN-1, spec rows, and the
`yield_any_zeroes_floor` pin accordingly (candidate policy pinned non-FIXED;
assert lower-priority FIXED is not deferred to). If NO: record the accepted
residual blanket-waiver risk explicitly and keep invariant/pins consistent.

### F4 — BLOCKING [S2 semantics] `request_yield_to(<EDF target>)` is a silent no-op, contrary to INV-801-TOKEN-1/INV-801-FALLBACK-1
Evidence:
- EDF tasks are not bitmap members (`scheduler_queue.cpp:616`:
  "EDF tasks are not bitmap members"; `edf_eligible()` routing). `next_task()`
  tries `edf_preempt_candidate()` and `edf_yield_release_take()/edf_release_candidate()`
  **before** the floor/peek loop (`scheduler_dispatch.cpp:64-77,79-101`).
- INV-801-FALLBACK-1 requires `t->in_ready_queue_ == true` (bitmap queue flag).
  An EDF target that is READY but not currently a preempt/release candidate is
  in `in_edf_queue_` only, so the fallback rejects it; the RMS tail then clears
  the token. `yield_any` floor 0 likewise has no effect on EDF selection.
- The plan's own pin `yield_any_zeroes_floor` names "AUTO/EDF waits" without
  noting EDF is unaffected, and the QE handoff (9a) says use `request_yield_to`
  wherever an exact awaited id exists — QE could adopt it for a non-preempting
  EDF target and get a silent no-op/stall.
Required: either (a) scope the tokens in invariants/spec/handoff to bitmap
(FIXED/AUTO non-EDF) candidates and state EDF targets are served by
`edf_preempt_candidate()`/yield-release, or (b) extend INV-801-FALLBACK-1 to
cover `in_edf_queue_` targets (gate affinity/state, `edf_remove`, emit
Select/Dequeue) — with the EDF task still subject to normal EDF ordering
semantics. Align the `yield_any_zeroes_floor` test wording.

### F5 — BLOCKING [evidence gate D2 unverified] Station aarch64 KVM probe result is still pending; STEP 6 log/marker contract is not verified against the container
Evidence:
- No local `.log`/marker exists; `wait_station.sh` executed over
  `ssh nexios-qe docker exec <container>` against `LOG_FILE` (default
  `/tmp/jarvis-meson-nexios/serial.log`). The earlier probe wrote to
  `qe801-probe.log` (issue comment 8253980052); the plan's STEP 6 assumes
  `serial.log` and `[P801](DONE|FAIL|END|COMPLETE)` markers with `a=/b=/c=/d=/t=`
  fields emitted by the `qe-station` container. This mismatch is not resolved
  in the plan (no `LOG_FILE=` override or marker-emission confirmation).
- D2 is correctly listed as blocking; a plan audit cannot substitute for it.
Required: before STEP 7–9, post the exact D2 verdict (marker count, 6/6-ish
runs, zero `[FIRST-CHANCE] vec=0x96000004 addr=0xdddd5dddddddd000`), name the
exact `LOG_FILE` and marker format for `qe-station` (or set it in STEP 6), and
if D2 fails, stop and replan (no STEP 7+). Plan approval (were it granted)
would not waive this gate.

### F6 — BLOCKING [S2 evidence, stale builder] STEP 7 builder commands do not exist in this repository
Evidence:
- No tracked/on-disk `Makefile` (`git ls-files | grep -i makefile` empty;
  `find . -maxdepth 2 -iname Makefile` empty). The canonical entry is
  `tools/meson/build.sh`, which runs `tools/validate_style.py`, the scheduler
  lock-discipline scan, `tools/meson/check_footprint.py`, then meson compile;
  QEMU runs use `python3 tools/meson/qemu_test.py` / `scripts/run_all_classes.sh`.
- Plan STEP 7 requires "`make check-style` → Errors: 0; `make debug NO_LTO=1`
  clean"; risk line 62 also attributes the footprint failure to
  `make check-style`. Neither target can run here.
Required: replace with the current commands (e.g.
`tools/meson/build.sh build/meson-x86_64` + NO_LTO configure as documented in
`tools/meson/build.sh --help`; `python3 tools/validate_style.py --quiet`;
`python3 tools/meson/check_footprint.py --root . --manifest
tools/meson/footprint-manifest.txt`; 3-arch build dirs / cross files), and keep
the footprint gate in the STEP 7 acceptance evidence.

### F7 — NON-BLOCKING [S3 precision] Invariant wording and cited line ranges
- Plan line 16 (INV-TICK-FLOOR-1): "for a RUNNING current with no explicit
  token, `floor = effective_priority(current)`" contradicts line 20
  (`request_yield_to(id)` is an explicit token and **retains** the floor).
  Restate as "without `yield_any`" (the STEP 5 spec rewrite already does this;
  make the plan's own invariant match so the dev cannot encode the wrong row).
- STEP 5 cites §3.2 as `:376-384`; the paragraph spans 372–397 and AFFECTED
  FILES (plan line 10) cites `:366-397`. Align the ranges.

### F8 — NON-BLOCKING [S3 precision] `yield_target_cleared_at_rms_tail` pin wording conflicts with token lifecycle
Plan line 51: "a token set before a tick whose RMS early-returns (lock-contended
path) is consumed exactly once on the `consume_need_resched` tail; no stale
target bleeds into the next tick." Per line 23 / INV-YIELD-LATCH-1 the token
must survive an early-returning tick (it is loaded without clearing and the
scrub gate does not clear tokens). Restate the pin precisely: the token
survives the early-return tick, is consumed exactly once by the next completed
RMS tail (`consume_need_resched == true`), and is then cleared so no stale
target applies to the following tick.

### F9 — NON-BLOCKING [S4 process / retrieval accuracy] Plan header retrieval dispositions are inconsistent with recorded evidence
Issue comment 8253063006 records that `obsidian_search_vault` is **not**
exposed by the configured server and was substituted by
`obsidian_read_note(vault=jarvis, path=specs/scheduler.md)` + vault listing.
Plan line 4 instead claims an `obsidian_search_vault` query was used and lists
prior audit reports as used results while saying "ignored: nothing returned for
the vault path" (contradictory). Correct the header so each query, used result,
and ignored item is accurate; keep the graphify query/path dispositions (they
are recorded in #801 comment 8253063006).

### F10 — NON-BLOCKING [S4 precision] Fallback gate predicates
- INV-801-FALLBACK-1 says "`t` valid": name the exact predicate
  (`t != nullptr` and `validate_task_ptr`/`TaskControlBlock::is_valid` before
  touching `state`/`in_ready_queue_`), noting `dequeue_ready()` itself
  `ENSURE(validate_task_ptr(...))`-checks.
- `find_task()` is a bounded-probe hash lookup (`scheduler_id_table.cpp:122-139`,
  bounded by `ID_TABLE_SIZE`), not worst-case strict O(1); describe the
  fallback as "bounded, expected O(1), no queue walk/no allocation" to keep the
  invariant honest.
- Consider stating the exact `yield_target == 0` fast path (skip `find_task`
  entirely) since `next_task()` is called with default args from
  `scheduler_switch.cpp:1214` and `:1500`.

## VERIFIED (no finding)

- STEP 1(b)/(c) match the working tree (`:1410`, `:1529`); STEP 1 stale-patch
  warning is correct (`audits/pending_patch.diff` is the reverted `yield_hint`
  lift variant).
- Lock/ordering: RMS holds `scheduler_lock_` at `:1342` (`SchedulerLockGuard`
  adopt); `dequeue_ready()` is lock-agnostic (called under the same lock from
  switch/terminate paths) and its `ENSURE(validate_task_ptr)` is consistent
  with existing callers; `find_task()` performs no locking; the fallback adds
  no lock/allocation/IRQ-window change and no ResourceTracker resource.
- `next_task()` exits cited in STEP 3 are exact: floor-rejection exit
  `:92-95` returns `nullptr` without dequeue; fall-through exit `:103` returns
  `own_idle()`; the `candidate == current_task()`/inadmissible paths `:82-88`
  dequeue-drop and `continue`. The fallback's state gate (READY or RUNNING),
  `t != current_task()` and `queue_target` gates mirror the peek-loop
  admission and cannot double-dequeue a dropped target (`dequeue_ready` clears
  `in_ready_queue_`/`ready_deferred_`, removes from EDF if needed, and
  invalidates pending arms).
- Non-RMS `next_task()` callers (`scheduler_switch.cpp:1214`, `:1500`) pass
  no target (`yield_target == 0`), so the fallback is unreachable outside RMS.
- Token producer ordering is atomic under `IrqGuard`
  (`request_yield_any` clears target; `request_yield_to` clears any,
  `scheduler_tick.cpp:1575-1593`); entry snapshot loads without clearing
  (`:97-103`); RMS tail clears all three under `consume_need_resched`
  (`:1561-1568`); both tokens are test-helper-only (no production callers).
- Cross-arch: token plumbing reaches `ap_tick(yield_hint, consume, yield_any,
  yield_target)` (`scheduler_tick.cpp:112-113`; `scheduler_smp.cpp:343-344`);
  plan requires 3-arch builds and the 2×3 matrix.
- Test sanctity: dev changes are limited to `scheduler_tick.cpp`,
  `scheduler_dispatch.cpp`, `scheduler.hpp`, `docs/specs/scheduler.md` +
  `audits/qe-801-handoff.md`; no `src/kernel/test/` edits by dev; QE lane
  (testbed branch from post-STEP-3 commit, no plan/audit) owns test changes
  and `test_expected_counts.hpp` rows. Spot-checked cited helper sites
  (`test_sched_helpers.hpp:428-437` `wait_for_termination_safe` bare-latch
  loop; `test_sched_dispatch_path.cpp:77` clears the latch — correctly marked
  do-not-tokenise).
- Issue #801 process comments exist and are consistent: 8253063006 (work begun
  + graphify/path/vault dispositions), 8253980052 (root-cause evidence),
  8254196101 (prior fix landed / station probe started). The revised plan has
  not yet been posted on #801; STEP 10 covers posting after audit.

## LIMITATIONS

- A shell command containing `python3 -c` was denied by the auditor fence;
  `wc -l`, `sed`/`awk`, `grep` and the `tools/meson/check_footprint.py` /
  `footprint-manifest.txt` / `build.sh` sources were read directly instead.
  No finding depends on the denied command.
- The station probe runs inside `nexios-qe` container `qe-station`; the auditor
  cannot read its log locally (D2 remains unverified, see F5).
- No files other than this report were written; no source/test files were
  modified.
