# SIL 3 PLAN AUDIT — `audits/plan-801-strict-floor-qe-handoff.md` (REVISED r3), #801

- Date: 2026-12-31T13:19:02Z (audit run)
- Auditor: nexios-audit (read-only)
- Subject: `audits/plan-801-strict-floor-qe-handoff.md` (107 lines, untracked plan file)
- Prior audit: `audits/report-20261231T131630Z-plan-801-strict-floor-qe-handoff-r2.md` (REJECTED solely on F11)
- Tree state audited: branch `main`, HEAD `dd9bcb6e6e75b9213fd205b69dc0695ca02c998b`, working-tree delta (M `docs/specs/scheduler.md`, `src/kernel/task/scheduler.hpp`, `src/kernel/task/scheduler_tick.cpp`); facts re-verified against the current working tree, not the diff SHA.

## DECISION: APPROVED

---

## F11 — previously the sole blocking finding — RESOLVED

F11 had four required corrections. All four are present and now verified against the tree and the issue record.

1. **STEP 6 failure taxonomy (plan :63-68).** The falsification trigger for the READY-current removal is now stated as ONLY (a) a `[FIRST-CHANCE] vec=0x96000004 addr=0xdddd5dddddddd000` line (or an equivalent #801 crash signature) and (b) a `testrunner` FAIL/stall. Suite-level liveness timeouts in bare-`need_resched` polling tests (`ipc`, `ipc_timeout`, `core_memory`) are explicitly declared **expected pre-tokenization** (the STEP 9 target list), NOT falsification, with the rationale that the bare latch never lifts the floor by design. STOP/return-to-planning is scoped to criterion (a)/(b) only (:67).

2. **D2 evidence verbatim, corrected paths (:64-65).** Verified against the issue record and `scripts/wait_station.sh`:
   - `[P801]FAIL` / `[FIRST-CHANCE] vec=0x96000004 addr=0xdddd5dddddddd000` / `RESULT: PASS (expected panic: PCP retry budget exhausted)` / `ipc` TIMEOUT / `ipc_timeout` 6/7 FAIL / `core_memory` TIMEOUT / marker `[P801]F a=0 b=0 c=0 d=0 t=0` all appear **verbatim** in GitHub issue #801 comment `8255005700` (fetched via github MCP `issue_read` `get_comments`).
   - Probe log path `/tmp/jarvis-meson-nexios/qe801-probe-r2.log` vs. `wait_station.sh` default `LOG_FILE=/tmp/jarvis-meson-nexios/serial.log`: the plan now states the probe log is NOT the script default and gives the exact collection command `LOG_FILE=/tmp/jarvis-meson-nexios/qe801-probe-r2.log MAX_WAIT=0 ./scripts/wait_station.sh 801 qe-station` (:64). Script verified: `LOG_FILE="${LOG_FILE:-/tmp/jarvis-meson-nexios/serial.log}"` (line 11), marker grep `\[P${ISSUE}\](DONE|FAIL|END|COMPLETE)` (line 24, so `[P801]FAIL` matches; the `[P801]F ...` line is the printed counter line from line 43's `[P801][A-Z]+ a=.. b=.. c=.. d=.. t=..` grep, not the completion marker). Container `qe-station` matches the script's positional arg.

3. **D2 RESOLVED / STEP 7–9 UNBLOCKED; no "assumes no result" text; OPEN QUESTIONS updated.** :63/:67 state D2 is RESOLVED and non-falsifying, STEP 7 and STEP 8-9 are UNBLOCKED on this evidence. :105 D2 is `RESOLVED (F11)` with the verbatim evidence and points to STEP 11 as the only open station item. :104 D1 closed. No remaining "assumes" / "no result" / "still running" text exists in the plan (full-text scan of all 107 lines).

4. **STEP 11 post-tokenization station gate (:79, also :68/:77/:91/:95/:96/:105).** Mandatory before closing #801; same probe vehicle; `LOG_FILE=` path supplied; `MAX_WAIT=0`. PASS requires ALL of: marker `[P801]DONE` with `t ≥ 6` `testrunner` iterations; crash counter 0 and zero `[FIRST-CHANCE] vec=0x96000004 addr=0xdddd5dddddddd000` lines; `testrunner` PASS; and `ipc`, `ipc_timeout`, `core_memory` with 0 TIMEOUT / 0 FAIL. On crash line or `testrunner` FAIL → STOP/return to planning; on liveness TIMEOUT/FAIL only → fix the unconverted polling site under STEP 9 and re-run.

---

## N1–N6 (non-blocking, from r2) — applied

- **N1:** STEP 3 arithmetic basis updated — `140 − 14 + 12 = 138 ≤ 141` (:60), replacing the stale "line-neutral" phrasing; also propagated to :62/:69/:98 (138/141, 2304/2304, ≤2010). `wc -l` today: `scheduler_tick.cpp` 2008, `scheduler_dispatch.cpp` 140, `scheduler.hpp` 2304; manifest rows 2010/141/2304. Consistent.
- **N2:** `scheduler.hpp` rewrite span now `:2140-2145` (:10, :61, :101); no longer the over-inclusive `:2140-2146`. Tree: :2140-2141 doc comment, :2142-2145 signature, :2146 blank — span no longer includes the blank line. (See non-blocking note below.)
- **N3:** STEP 2 (ii) redundant "eligibility" wording removed; :37 now explains the unconditional `yield_target` pass and the dropped `explicit_yield ? yield_target : 0` gate directly, matching the tree's `next_task()` comment rewrite at :89-90.
- **N4:** `find_task()` latency stated as "expected O(1)" (:24), with "O(1) in the no-target case" for the short-circuit path only.
- **N5:** graphify disposition now states "ignored: the returned community/god-node listing" (:4), plus the obsidian_search_vault unavailability note with the issue comment reference.
- **N6:** STEP 9 priority list names the three D2 classes explicitly: `ipc` (`ipc_send_sync_reply_buffer`), `ipc_timeout`, `core_memory` (:73), and STEP 9e/manifest lists them as first-priority.

## F1–F10 — still hold against the current tree (spot re-verification)

- **STEP 1 gates:** `yield_hint` occurrences in `scheduler_tick.cpp` = exactly 7 lines: 97, 112, 1300, 1313, 1321, 1324, 1794 (matches :20-27). `:1410` begins `if (harness_nonpreempt && !explicit_yield &&` (:28). `:1529` begins `if (!explicit_yield && current->state == TaskState::RUNNING) {` with the test-active READY-harness carve-out in :1532-1535 (:31). Spec `docs/specs/scheduler.md:107` contains the quoted substring "A bare `need_resched` / `yield_hint` latch never lifts the floor" (grep -c = 1); INV-YIELD-LATCH-1 at :108 is present. `wc -l` and manifest rows match STEP 1(e).
- **STEP 4 hpp comment anchors:** `:1054-1055` `next_task()` floor contract present; `:1784-1797` explicit token accessors `request_yield_any`/`request_yield_to` present; `:2140-2145` `rate_monotonic_schedule(yield_hint, consume_need_resched, yield_any=false, yield_target=0)` present.
- **STEP 3 dispatch anchor:** `scheduler_dispatch.cpp` still has the floor-rejection `return nullptr` on a lower head (`:91-95`) and the 14-line :89-103 region the plan proposes to fold; the plan's fallback-tail arithmetic (138 ≤ 141) stays consistent with the manifest row (141).
- **STEP 9 test anchors spot-checked:** `test_sched_helpers.hpp` `wait_for_termination_safe` :428 with latch store :433; `:477` bounded wait; `:234`, `:154`, `:517` still `need_resched` stores. Unchanged from r2.
- **Plan scope:** no source/test edits in the plan itself; STEP 8-10 contains no code beyond the described STEP 2/3/4/5 rewrites; STEP 11 is a gate, not scope creep. Cross-arch parity: STEP 7 requires the 3-arch builds and the 2×3 matrix; STEP 11's station gate is aarch64 KVM — covered.

## Non-blocking observations (do not affect APPROVED)

- **O1 (informational):** :61 describes `scheduler.hpp :2140-2145` as a "doc-only, LINE-NEUTRAL" rewrite; in the tree the doc comment is :2140-2141 and :2142-2145 is the signature (unchanged). The line-neutral rewrite applies to the two comment lines; the span is inclusive and no signature edit is implied. No action needed.
- **O2 (informational):** The `wait_station.sh` completion-marker grep does not capture the counter line; the plan's `[P801]F …` counter is printed by the script's line-43 grep of `LOG_FILE`. The plan's :64 wording ("greps `\[P801\](DONE|FAIL|END|COMPLETE)` in `LOG_FILE` and prints the `[P801]… a=.. b=.. c=.. d=.. t=..` counter lines") is accurate.
- **O3 (audit limitation, not a finding):** a shell `gh api` call for comment `8255005700` was denied by the permission fence; the comment was retrieved instead via the github MCP `issue_read` tool and matched the plan verbatim. No retry of the denied command was attempted.

## Summary

| Item | State |
|------|-------|
| F1–F10 | hold (re-verified against tree `dd9bcb6e6` + working-tree delta) |
| F11 (4 parts) | RESOLVED — STEP 6 taxonomy, D2 verbatim + corrected paths, D2 RESOLVED/STEP 7–9 UNBLOCKED, STEP 11 gate present |
| N1–N6 | applied |
| Blocking findings | none |

**DECISION: APPROVED** — plan r3 is cleared to proceed (STEP 7 code audit follows the STEP 2–5 edits; STEP 11 mandatory before closing #801).
