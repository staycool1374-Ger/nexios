# PLAN: #664 — realign `tools/test-policy-test.sh` §9 skip-set oracle with the script's real exclusion vocabulary

## AFFECTED FILES
- `tools/test-policy-test.sh` — three expectation lines in §9 (ll.91-93) only. Host oracle, harness-only; no production path, no kernel test TU.
- `scripts/run_all_classes.sh` — read-only reference (HOLE/USUPPORTED/SKIP wording + dump mode; not edited).
- `tools/test-policy.tsv` — read-only reference (scope_cause / arch_scope / build_scope rows).
- `docs/specs/test-harness.md` §8 — read-only reference (HOLE vs UNSUPPORTED taxonomy documented; no doc change).

## INVARIANTS & CONCURRENCY BOUNDARIES
- Zero edits to awk/tsv/sweep/meson tests: resolver + script output byte-identical pre/post; only oracle expectation text changes.
- Exclusion-cause precedence pinned: arch_scope checked before build_scope, so aarch64/release reports arch causes (HOLE/UNSUPPORTED), never SKIP; SKIP only for the x86_64/release build-scope leg (already correct).
- Oracle independence: §9 expectations stay hardcoded literals, never derived.
- Same-line substitutions only (line count/numbering unchanged); `set -u`, no `set -e`; fail/exit contract intact.
- No concurrency/IRQ/RT/ResourceTracker surface; no QEMU runs, no history rows; dump universe fixed by NEXIOS_TEST_CLASSES (no smp_multicpu leakage).

## STEP-BY-STEP CHANGES
1. Evidence-first (no edits): capture pre-edit control — the three §9 dump commands verbatim (aa64 release, x86 debug, x86 release) + expected outputs (HOLE smp / UNSUPPORTED ahci_live+iommu_live / core_basic row; x86 debug four name rows; x86 release SKIP×2 + smp + core_basic).
2. l.91 → `grep -q "HOLE smp on ARCH=aarch64"` (fail message updated).
3. l.92 → `grep -q "UNSUPPORTED ahci_live on ARCH=aarch64"`.
4. l.93 → `grep -q "UNSUPPORTED iommu_live on ARCH=aarch64"`.
5. ll.94-102 unchanged — verify + record (core_basic 600, x86 debug 4 rows, SKIP×2 release wording, smp row; §6 scope oracles consistent).
6. Header ll.1-5 unchanged; no new assertions, no -E, no alternation (kind token stays exact).

## NON-GOALS
- No awk/tsv/sweep edits (script wording is the documented contract).
- No SKIP-for-arch-scope change (would erase hole-vs-unsupported taxonomy).
- No oracle loosening (alternation/permissive patterns forbidden).
- No other files (run_checks, log-verdict, qemu_test, list_tests, policy_timeouts, docs, prompts, src/**). No new files, no policy rows.

## TEST STRATEGY
- New tests: none (the oracle IS the test under repair; tools/ is dev-lane).
- Post-edit: `bash tools/test-policy-test.sh` → ALL OK, exit 0, zero FAIL; pre-edit control quoted (exactly the 3 known failures). `bash -n` clean.
- §9 dumps quoted pre/post (all three legs) proving script output unchanged + one-line matches.
- Negative control (scratch shell, no files): old `SKIP smp` pattern rc=1 (unsatisfiable) + new `HOLE smp on ARCH=aarch64` rc=0.
- `python3 tools/meson/run_checks.py test-policy-check` → exit 0 (awk validate + log-verdict chain, no collateral).
- Explicit exemption: no qemu class, no sweep, no history rows, no 2×3 matrix (host-only, zero kernel diff). No kernel class relevant.

## SIL 3 / SAFETY RISKS
- [S3] Recursive staleness (loose substrings). Mitigation: anchor `"<KIND> <class> on ARCH=<arch>"`; rationale on issue.
- [S2] Oracle weakening as easy fix. Mitigation: NON-GOALS forbids alternation; audit checks literal kind tokens.
- [S1→avoided] Wrong-side fix (script prints SKIP). Non-goal; diff confined to the oracle.
- [S3] Harness/line integrity (set -u, no -e). Mitigation: same-line subs + bash -n + negative control proving mismatch still fails.
- [S3] Process scope: harness-only; plan audit mandatory, code audit skipped (`git diff --name-only main` shows only the oracle).
- [S3] No runtime/safety impact path (no kernel/build/QEMU/IRQ surface).

## RETRIEVAL
- graphify `run_all_classes.sh policy dump arch_scope exclusion` → USED (3 consumers; test-policy-test.sh absent as consumer → text-only expectations).
- graphify shortest_path oracle→script → NO PATH: subprocess-only interface; assertion strings are the interface.
- vault `test-policy` → 15 hits, none on §9 wording (in-repo doctrine authoritative).
- vault `run_all_classes` → matrix/history only (no wording constraint).
- LEARNINGS grep → USED (#224 fixtures-as-spec; must-fail-when-violated → negative control; measured-provenance tsv → no policy edits); kernel entries IGNORED.
- tree grep HOLE/SKIP/scope_cause → USED (only 4 files mention vocabulary; no second oracle to fix).
- test-harness.md §8 → USED (hole vs unsupported vs special-arch contract; script behavior is doctrine, oracle stale).

## OPEN QUESTIONS
- none
