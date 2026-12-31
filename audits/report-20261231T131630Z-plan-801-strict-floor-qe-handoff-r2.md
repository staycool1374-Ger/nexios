# SIL 3 PLAN AUDIT (r2) — Issue #801 strict floor + QE handoff

- Plan audited: `audits/plan-801-strict-floor-qe-handoff.md` (r2, 100 lines)
- Prior audit: `audits/report-20261231T131114Z-plan-801-strict-floor-qe-handoff.md` (REJECTED, F1–F6 blocking + F7–F10 non-blocking)
- Workspace: `/Users/arnold/jarvis` (read-only on source/test)
- Tree: branch `main`, HEAD `dd9bcb6e6e75b9213fd205b69dc0695ca02c998b`, plus the uncommitted strict-tree edits to `scheduler_tick.cpp` / `scheduler.hpp` / `docs/specs/scheduler.md` that constitute the plan's STEP 1 state.
- D2 station evidence incorporated: issue #801 comment 8255005700; probe log `/tmp/jarvis-meson-nexios/qe801-probe-r2.log` (container `qe-station`): marker `[P801]FAIL` (`[P801]F a=0 b=0 c=0 d=0 t=0`), `testrunner` PASS (`RESULT: PASS (expected panic: PCP retry budget exhausted)`, 0 `[FIRST-CHANCE] vec=0x96000004 addr=0xdddd5dddddddd000`), `ipc` TIMEOUT, `ipc_timeout` 6/7 FAIL, `core_memory` TIMEOUT.

## VERIFIED — prior findings genuinely resolved

### F1 — RESOLVED (line arithmetic exact; manifest untouched)
Checked against current `src/kernel/task/scheduler_dispatch.cpp` (140 lines; manifest row `141 0 141`):
- `:40-44` rationale comment = 5 lines ✓; `:89-90` floor comment = 2 lines ✓; `:95` = `return nullptr;` ✓; `:103` = `return own_idle();` ✓; `:107-114` `next_task_below` header comment = 8 lines ✓; `:133-136` unreachable note = 4 lines ✓.
- Reductions `1 + 4 + 6 + 3 = 14` ✓. Replacement block = 13 lines replacing the single `:103` line = `+12` ✓ (verified line by line: comment + 2-line decl + 4 predicate lines + `Select`/`dequeue_ready`/`Dequeue`/`return t;` + `}` + `return own_idle();`). `140 − 14 + 12 = 138 ≤ 141` (3 headroom) ✓.
- `break;` at `:95` exits the `while (auto *candidate = rq_own().peek_highest())` loop without dequeue; tail block runs after the loop; no manifest edit; `tools/meson/check_footprint.py --root . --manifest tools/meson/footprint-manifest.txt` matches argparse (`--root`, `--manifest`, both present at `check_footprint.py:389-390`) ✓.

### F2 — RESOLVED (STEP 1 fail-closed gate exact)
- `grep -n yield_hint src/kernel/task/scheduler_tick.cpp` returns exactly **7** lines: `:97, :112, :1300, :1313, :1321, :1324, :1794` ✓.
- `:1410` = `if (harness_nonpreempt && !explicit_yield &&` ✓; `:1529` = `if (!explicit_yield && current->state == TaskState::RUNNING) {` ✓.
- `docs/specs/scheduler.md:107` contains the literal substring ``A bare `need_resched` / `yield_hint` latch never lifts the floor`` (backticks included) ✓.
- `wc -l`: dispatch 140, hpp 2304, tick 2008; manifest rows `141 0 141`, `2304 0 2304`, `2010 0 2010` ✓. Stale `audits/pending_patch.diff` does contain the reverted `yield_hint`-lift variant ✓ (step's "do not trust" warning correct).

### F3 — RESOLVED (D1 closed; no policy-based floor)
Plan line 18 + OPEN QUESTIONS D1: "NO policy-based floor", `request_yield_any()` waives the floor for all bitmap candidates for one tick, residual accepted and recorded with QE rule 9a preference + per-site justification + pins + station gate; `yield_any_zeroes_floor` pin wording (bitmap non-EDF candidates, EDF unaffected) is consistent with F4 ✓.

### F4 — RESOLVED (EDF scope + fallback predicate)
- EDF scope stated at plan line 23 (EDF selected at `next_task` `:65-77` before floor/peek; tokens never touch EDF ordering; no token to await an EDF task) ✓ — verified `edf_preempt_candidate()` / `edf_yield_release_take()` at dispatch `:65-77` precede the floor check at `:92-95` ✓.
- Fallback predicate includes `t->sched_policy != SchedPolicy::EDF` at plan line 24 and in the STEP 3 block ✓ (`SchedPolicy` exists in `task.hpp`; `sched_policy` field present) ✓.

### F5 — RESOLVED as written, but now SUPERSEDED by D2 evidence (see F11)
- Exact contract in STEP 6 matches `scripts/wait_station.sh`: marker regex `\[P${ISSUE}\](DONE|FAIL|END|COMPLETE)` matches `[P801]DONE|[P801]FAIL`; `MAX_WAIT=0` supported (deadline disabled when 0); prints `[P801]… a=.. b=.. c=.. d=.. t=..` counter lines; invocation `./scripts/wait_station.sh 801 qe-station` (container arg) ✓; STEP 7–9 marked contingent ✓.

### F6 — RESOLVED (no fictional `make` targets)
STEP 7 commands are real: `tools/meson/build.sh` (`build/meson-x86_64`), `python3 tools/validate_style.py --severity error --quiet`, `python3 tools/meson/check_footprint.py --root . --manifest tools/meson/footprint-manifest.txt`, `python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class <c>`, `bash scripts/run_all_classes.sh {x86_64,aarch64,riscv64} {debug,release}`, `python3 tools/meson/test_history.py`, `tools/qe/project-board.sh` — all files exist; flags exist ✓.

### F7 — RESOLVED (invariant w.r.t. split)
Plan line 17 matches STEP 2 split: floor for RUNNING current with no `yield_any` token (`yield_target` retains floor and exempts only the target id, line 21) ✓; §3.2 range corrected to heading `:366`, paragraph body `:372-397` ✓ (verified exact: heading 366, bold paragraph 372–397).

### F8 — RESOLVED (pin wording)
`yield_token_survives_unconsumed_tick` now claims token survives the early-return tick (scrub only touches `need_resched`, only when `consume_need_resched && !yield_hint`) and is consumed exactly once at the RMS tail of the next consuming tick, clearing all three ✓. Consistent with tick source: scrub gate `:1324`, tail token clear `:1561-1568`, snapshot loads without clearing `:97-103` ✓.

### F9 — RESOLVED (header honesty)
Plan line 4 states `obsidian_search_vault` is NOT exposed, substituted `obsidian_list_vaults` + `obsidian_read_note`, lists source-of-record reads, and no longer claims a contradictory result; graphify query disposition retained ✓ (non-blocking nit N5).

### F10 — RESOLVED (fallback predicate exact)
INV-801-FALLBACK-1 names the exact predicate order (`yield_target_id != 0` → `find_task` → `t != nullptr` → `is_valid(t)` → `t != current_task()` → `t->in_ready_queue_` → `sched_policy != EDF` → READY/RUNNING → `queue_target == sched_cpu()`), states `dequeue_ready(*t)` reuse (`ENSURE(validate_task_ptr)`, clears `in_ready_queue_`, `ready_deferred_`, invalidates pending arms — verified `scheduler_queue.cpp:586-604`), states `scheduler_lock_`-held precondition (`:1342`) and no-target short-circuit `O(1)` ("bounded id-table probe") ✓.

## VERIFIED — tree, scope, and SIL 3 constraints

- **Tree/line state**: `scheduler.hpp` 2304 (manifest `2304 0 2304`), `scheduler_tick.cpp` 2008 (manifest `2010 0 2010`), `scheduler_dispatch.cpp` 140 (manifest `141 0 141`); manifest unmodified ✓.
- **STEP 2 source anchors exact**: RMS `:1313-1317`; floor `:1524-1541` (`:1528 next_floor = 0`, `:1529` condition, `:1530` `effective_priority(current)`, `:1531-1537` carve-out, `:1539` `breaker_next`, `:1540-1541` pick call); tokens `:1575`/`:1585`; RMS lock `:1342`; tail clear `:1561-1568`; `ap_tick` plumbing `:112`/`scheduler_smp.cpp:343-344` ✓. `scheduler_switch.cpp:1214`/`:1500` non-RMS `next_task()` callers pass no target ✓.
- **Test sanctity**: dev diff is limited to `scheduler_tick.cpp`, `scheduler_dispatch.cpp`, `scheduler.hpp`, `docs/specs/scheduler.md`, `audits/pending_patch.diff`, `audits/qe-801-handoff.md`; QE-owned test files/`test_expected_counts.hpp` rows are explicitly excluded from the dev diff; plan defers all test changes to the QE lane on `testbed` ✓. Spot checks: `test_sched_helpers.hpp:428-437` bare-latch loop ✓, `test_sched_dispatch_path.cpp:77` clears latch (do-not-tokenise) ✓.
- **Cross-arch parity**: shared `next_task`/RMS code only (all arch paths reach `ap_tick(..., ya, yt)`); no arch-specific edit; STEP 7 requires 3-arch builds plus the full `run_all_classes.sh {x86_64,aarch64,riscv64} {debug,release}` 2×3 matrix; station arm aarch64 ✓.
- **SIL 3 risk register** covers S1 token-collapse (STEP 2+3, two `yield_to_*` pins, post-STEP-3 branch fence), S1 READY-removal liveness/hazard (contingent station gate + spec record — but see F11), S2 `yield_any` residual (accepted, mitigated, D1 closed), S2 fallback double-dequeue symmetry, S2 footprint ceilings, S2 stale diff, S3 lock precondition, S3 `yield_hint` scrub-only ✓.
- **Prior audit known-verified items reconfirmed**: lock ordering, snapshot/no-clear entry, token producer atomic order under `IrqGuard`, both tokens test-helper-only, no new ResourceTracker resource, tick path allocation-free ✓.

## BLOCKING FINDING

### F11 — BLOCKING [S1/S2 process & gate contradiction] D2 station evidence fires the plan's own STOP condition; plan must be amended (r3)
D2 is now resolved (not "OPEN", not "assumes NO result"), and the actual verdict is `[P801]FAIL` with a `FAIL` marker and `t=0` — not `[P801]DONE` with `t ≥ 6`:
- Plan STEP 6 (line 63) says: PASS requires `[P801]DONE`, `t= ≥ 6`, crash counter 0, zero crash lines; "On `[P801]FAIL` (or a crash line): STOP — the READY-removal is falsified, the liveness fix must move to the wake path ... and the work returns to planning"; and "Every later gate (STEP 7 ... STEP 8-9 publication) is CONTINGENT on the STEP 6 verdict".
- OPEN QUESTIONS D2 (line 98) repeats "a FAIL or any `[FIRST-CHANCE] 0xdddd5dddddddd000` line returns the work to planning (wake-path state hygiene instead of the READY removal)".
- Actual D2 evidence: marker `[P801]FAIL` (`[P801]F a=0 b=0 c=0 d=0 t=0`), `testrunner` PASS with expected PCP panic and **0** `[FIRST-CHANCE] vec=0x96000004 addr=0xdddd5dddddddd000` lines, `ipc` TIMEOUT, `ipc_timeout` 6/7 FAIL, `core_memory` TIMEOUT. The failures are bare-`need_resched` test-loop liveness failures awaiting QE token adoption (STEP 9), **not** READY-removal falsification.

Consequences: the plan's literal gate halts the work and returns to planning (wake-path state hygiene), while its own substantive evidence criterion (crash-elimination / testrunner PASS / zero crash lines) is met and supports proceeding. A developer executing the plan verbatim cannot lawfully run STEP 7–9. The plan also mis-states the probe log path: STEP 6 says the probe appends to `/tmp/jarvis-meson-nexios/serial.log` (the `wait_station.sh` default), while the actual D2 probe log is `/tmp/jarvis-meson-nexios/qe801-probe-r2.log` (`LOG_FILE` override required in the wait invocation), and the 6-iteration/`t ≥ 6` PASS criterion was not demonstrated (t=0).

Required r3 amendment (all plan-only, no source/test write):
1. Replace STEP 6's "probe still running / assumes NO result" and the blanket FAIL⇒falsification rule with the observed failure taxonomy: the falsification trigger is a `[FIRST-CHANCE] vec=0x96000004 addr=0xdddd5dddddddd000` / crash line or a `testrunner` failure; suite-level liveness timeouts in bare-`need_resched` polling tests are expected pre-tokenization and are the STEP 9 target list (`ipc`, `ipc_timeout`, `core_memory` empirically confirmed; keep the rest of the existing sites).
2. Record the D2 evidence verbatim in plan/issue (comment 8255005700, marker line with `a/b/c/d/t`, log path `/tmp/jarvis-meson-nexios/qe801-probe-r2.log`, `testrunner` result, failing classes), and correct the STEP 6 `LOG_FILE`/wait invocation to name that path (`LOG_FILE=/tmp/jarvis-meson-nexios/qe801-probe-r2.log MAX_WAIT=0 ./scripts/wait_station.sh 801 qe-station`).
3. Resolve D2 (remove "OPEN"; note `[P801]FAIL` marker was suite-level liveness, not READY-removal falsification) and unblock STEP 7–9 for the r3 plan.
4. Add a post-STEP 2/3/9 station re-validation gate before release: post-tokenization build, ≥6 `testrunner` iterations, require `[P801]DONE` with `t ≥ 6`, crash counter 0, zero crash lines, and `ipc`/`ipc_timeout`/`core_memory` no longer TIMEOUT; STOP/re-plan on any crash line.
5. Update the STEP 9/SIL-3 risk text where it references D2 as an open contingent gate so the risk mitigation cites the actual evidence and the post-tokenization re-run gate.

## NON-BLOCKING

- **N1** Plan line 9 wording "Line-neutral mechanism in STEP 3: net −2" is self-contradictory on its face ("line-neutral" vs net −2); arithmetic is exact (`140−14+12=138`) — change to "net −2 (138 ≤ 141)" in r3.
- **N2** `scheduler.hpp` rewrite span `:2140-2146` includes blank line 2146; actual doc block is `:2140-2145`. In-place rewrite within `:2140-2145` is line-neutral; correct the span or note 2145.
- **N3** STEP 2 keeps `explicit_yield` for "(ii) eligibility to pass `yield_target`" but then drops the `explicit_yield ? yield_target : 0` gate and passes `yield_target` directly; item (ii) is redundant. `explicit_yield` remains used at `:1410` (no unused-variable break). Clarify wording.
- **N4** F10 wording says "bounded id-table probe"/"O(1) in the no-target case" — accurate; consider adding "expected O(1)" for the target-present probe for completeness (not blocking).
- **N5** Plan line 4 retrieval dispositions are honest and no longer contradictory but lack an explicit "ignored: …" entry for the graphify query (prior F9 asked for each item); add one line in r3 for audit-trail completeness.
- **N6** F11 evidence also suggests the STEP 9 token-site priority list should name `ipc`/`ipc_timeout`/`core_memory` as empirically confirmed targets; fold into the r3 STEP 9 scope.

## LIMITATIONS

- The D2 probe log lives on the remote `nexios-qe` host/container `qe-station`; the auditor cannot read it locally. This report trusts the verbatim D2 evidence supplied for the audit (marker, log path, `testrunner` result, failing classes, issue comment 8255005700) for F11 and does not re-verify the station run.
- No source/test files were edited; only this report was written.
- Tool results were compressed by the context plugin in-transcript; all findings were verified against current source via direct reads (`awk`/`sed`/`grep`) and expanded plan text, not from summaries.

## DECISION: REJECTED

Sole blocking finding: **F11** — the D2 station verdict (`[P801]FAIL`, t=0) triggers the plan's own STEP 6/D2 STOP-and-return-to-planning rule while the substantive evidence (testrunner PASS, 0 crash lines; remaining failures are bare-latch liveness awaiting QE tokens) actually validates READY-removal. The plan must be amended (r3) to incorporate the D2 evidence, correct the decision rule and probe log path, resolve D2, unblock STEP 7–9, and add the post-tokenization station re-run gate. All prior findings F1–F10 are verified resolved and no other blocking issue was found.
