# PLAN: #663 — make the test-harness verdict path binary-safe and treat a policy-marked zero-test registry as a pass-with-note (r2: audit remedies folded)

## AFFECTED FILES

- `scripts/run_all_classes.sh` — (a) every per-class log probe becomes `grep -a` through one `lgraep()` wrapper (lines 178-180, 188, 196-197, 215-224, 238, 243, 245, 260); (b) the empty-registry gate (194-199) drops the hard-coded `[ "$c" = "task_fpu" ]` name defense, driven by the policy marker AND the registry-empty string AND absence of any panic signature; (c) row/verdict derivation (175-279) lifted verbatim into `derive_row()` + `NEXIOS_VERDICT_PARSE` fixture mode.
- `tools/meson/qemu_test.py` — `pump_output()` (402-424) emits errors-replaced text to stdout (incremental UTF-8 decode + mandatory `.encode("utf-8")` re-encode: `out` is `sys.stdout.buffer`, writing `str` raises TypeError and kills the pump thread); `classify_verdict()` (749-790) triple-conjunction gate; `run_attempt()` (448-452, 482-485) forwards the policy flag.
- `tools/run-test.exp` — new argv[3] `empty_ok` + early terminal `-re {No tests registered}` arm → `RESULT: NONE (NO_TESTS_REGISTERED)`, exit 0 on sight.
- `tools/test-policy.tsv` — arch-qualified `expected_empty` rows from step-0 `--dump-counts` measurement; NO bare `class|<EMPTY_CLASS>|expected_empty` row while arch-qualified rows exist (resolver is last-write-wins: bare class applied after `arch:class`, so bare would override — step 6 forbids the conflict; stale awk comment at `:104-106` logged as doc-only follow-up, untouched).
- `tools/test-policy-test.sh` — oracles shaped to real resolver order (no `arch:class`-beats-bare assertion).
- `tools/meson/tests/test_verdict_parser.py` — new cases incl. `marked class with panic fails closed`; 29 existing cases byte-identical.
- `tools/log-verdict-test.sh` *(new)* + `run_checks.py` registration — fixtures (a) text summary, (b) binary-polluted identical output, (c) marked empty, (d) unmarked empty, (e) panic precedence, (f) STALL precedence.
- `docs/specs/test-harness.md` (282-286) — empty-class fast path (policy AND text AND no-panic), argv contract, binary-safe probe rule.
- `prompts/LEARNINGS.md` — one additive cautions line (no cap reference).
- **No kernel, test-TU, registry, expected-count, config, or meson-`test()` changes** ⇒ harness-only: SIL 3 code audit skipped, plan audit mandatory.

## INVARIANTS & CONCURRENCY BOUNDARIES

- INV-663-1 — Verdict-block contract unchanged; `test_history.py` untouched.
- INV-663-2 — Precedence: `expected_panic` → `expected_empty` → `STALL-UNRECOVERED` → `PANIC` → `TIMEOUT` → `NO_SUMMARY`. Verbatim move, no reorder.
- INV-663-3 — Fail-closed: unmarked empty → `NO_SUMMARY`/`TIMEOUT` → FAIL; marked empty WITH panic signature → falls through to PANIC arms, rc 1. Relaxation only via policy row + empty string + no panic.
- INV-663-4 — Single source of truth via `tools/test-policy.awk`; legacy `task_fpu` 2-arg default annotated.
- INV-663-5 — Raw serial stays raw; `recover_summary_from_serial` reads the raw file.
- INV-663-6 — `RESULT: NONE` matches neither PASS/FAIL nor `TIMEOUT,QEMU_EXIT` → single attempt, no `STALL-RECOVERED`.
- INV-663-7 — `run-test.exp` summary/panic arms byte-identical; single caller (`qemu_test.py:482-485`).
- INV-663-8 — Host-side only; pump/watchdog lifetimes unchanged.
- INV-663-9 — Scoped host cleanup preserved.

## STEP-BY-STEP CHANGES

0. **Discovery (no code, one boot per arch)** — `--dump-counts` `[TCOUNT] added=0` ∩ arch run list = exact step-6 input. No invented rows.
1. `run_all_classes.sh`: `lgraep() { grep -a "$@"; }` after `policy()` + 4-line comment.
2. Replace every `grep "$log"` (178-180, 188, 196-197, 215-224, 238, 243, 245, 260) with `lgraep`; verify none remain.
3. Gate 194-199: delete `task_fpu` name clause; gate = policy marker AND `No tests registered` text AND NOT panic/`#PF`; comment states the triple conjunction.
4. Extract 175-279 into `derive_row()` (verbatim, `local`s, `printf '%s|%s'` only output). Loop body: probe → derive → fail-loud-on-empty → split → history → print. Summary line unchanged.
5. `NEXIOS_VERDICT_PARSE` fixture mode (mirrors `NEXIOS_POLICY_DUMP` style); no QEMU, no history write.
6. `test-policy.tsv`: arch-qualified rows + #663 comment (mechanism, measurement source, REAL order: bare class would override arch-qualified — therefore no bare row). No awk change.
7. `pump_output()`: incremental decoder + `.encode("utf-8")` re-encode (TypeError hazard); raw file kept; docstring states both halves.
8. `classify_verdict(text, cls, expected_empty=None)`: `empty_ok` legacy-or-policy; `panic_seen` regex reused by panic arm; `elif "No tests registered" in text and empty_ok and not panic_seen:`. Panic present → falls to STALL-UNRECOVERED/PANIC arms, rc 1. `NO_TESTS_REGISTERED` still rc 0.
9. `run_attempt()` + `main()`: forward `expected_empty`; argv `<timeout> <verdict> <serial> <empty_ok> sh …`. Stall-retry block untouched.
10. `run-test.exp`: argv + `empty_ok`; `-re {No tests registered}` arm after expected-panic arms; `exit 0` iff `empty_ok==1` else `exp_continue`. Comment cites #663 + emission point + retry rationale.
11. `test-policy-test.sh` §5: tier-3 arch:class vs tier-0 default oracles; other-arch = 0; task_fpu = 1 on all three; NO arch-beats-bare assertion.
12. `test_verdict_parser.py`: 4 new cases (marked passes / unmarked fails / marked+panic fails / legacy 2-arg green); existing 29 byte-identical.
13. `log-verdict-test.sh` (new) fixtures (a)-(f) + `run_checks.py` registration.
14. `test-harness.md` (282-286): fast path (triple condition), argv, binary-safe rule.
15. `LEARNINGS.md`: one additive line, no cap reference.
16. Gates: `bash -n`, `test-policy-test.sh`, `log-verdict-test.sh`, `test_verdict_parser.py`, `meson test --suite host`/`run_checks.py`, then QEMU spot-runs (task_fpu x86; EMPTY_CLASS aa64 sweep; core_basic rv64; mixed ui+task_fpu x86; aa64 ui regression if resolution changed). Then plan audit; code audit skipped (auditor verifies via `git diff --name-only main`).

## TEST STRATEGY

- New host-only deterministic tests: log-verdict (a)-(f); parser 4 cases; policy oracles.
- Existing host suites: `meson test --suite host` + `run_checks.py`.
- QEMU spot-runs (one class each, one history row each): x86 `task_fpu` (one boot, NO_TESTS_REGISTERED, rc 0); aa64 sweep of EMPTY_CLASS (`[OK]`, ok=1, <~120 s); rv64 `core_basic` (real counts, zero `binary file matches`); mixed `ui task_fpu` x86 (ok=2); aa64 `ui` regression if needed.
- Contract non-regression via `test_history_lock` + spot-run rows.

## SIL 3 / SAFETY RISKS

- [S1] Relaxed empty-class masking genuine regression — mitigated: triple conjunction in BOTH paths (INV-663-3), policy-row-only relaxation, fixtures (d) + marked-with-panic case.
- [S1] Early-kill truncating a real run — mitigated: `empty_ok==1` + emission-point string + fresh serial log per attempt; unmarked `exp_continue`.
- [S2] `derive_row` drift — mitigated: byte-for-byte, bash -n, fixtures (e)/(f), live mixed run, line-by-line reviewer diff.
- [S2] `run-test.exp` argv drift — mitigated: single caller, usage comment, untouched arms.
- [S2] Decoder split/TypeError — mitigated: incremental decoder + mandatory re-encode; ASCII-only probes; raw file authoritative.
- [S2] Precedence inversion re-baked — mitigated: step-6 row ban, oracle shaped to real order, stale awk comment logged as follow-up.
- [S2] Stale `RESULT: NONE` retry/misclassification — mitigated: INV-663-6 + rc 0.
- [S3] Marked-empty TIME shrinks to boot time — expected evidence, called out on issue.
- [S3] Bash/Python duplication by design — unification deferred on #663.

## OPEN QUESTIONS
- None blocking. Step-0 measurement resolves class token(s); empty set on both off-x86 arches → code steps ship, step 6 dropped with evidence.

## RETRIEVAL
- (r1 artifacts retained; see plan r1 for full dispositions.) Deltas in r2: `test-policy.awk:107-112` re-read to confirm last-write-wins (bare applied after arch:class); `run_all_classes.sh:196-197` shell guard re-read as the triple-conjunction template; `qemu_test.py:770` + panic arm re-read for the `not panic_seen` placement; `sys.stdout.buffer` sink verified for the re-encode requirement. Audit report `audits/report-20261204-663-plan.md` findings F1/F2 + S3 notes folded into steps 6-8, 11, 15.
