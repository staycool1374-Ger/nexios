# PLAN: #573 close-out — verify F21 (dead `CONFIG_MEMPOOL_*`, TCB size pin, `STATIC_POOLS_ONLY` page-entry coverage), fix the residual harness verdict blocker, close

Verification basis (tree at `main` = `a96869929`, pushed): issue #573 body + 10 comments read; tree greps/reads below. **All three F21 items are LANDED.** The only residual code is the pools1-leg verdict blocker recorded by QE on 2026-11-30 (harness, not kernel).

## AFFECTED FILES

| # | Item | Evidence (file:line, verified on tree) | Verdict |
|---|---|---|---|
| 1 | Dead `CONFIG_MEMPOOL_*` deleted | `nexios_config.h:293-301` (comment-only deletion note); `nexios_config.h:2147-2158` (excluded-guard list); resurrection guard `tools/check-config.py:311-322`; doc `docs/specs/configuration.md:73`; spec rows `microkernel-transition.md:480,1140,1168`. Repo grep `CONFIG_MEMPOOL_[A-Z_]*` = 27 hits, **all** comments/docs/guard/audit records — zero `#define`, zero live use. `grep MEMPOOL *.build` = 0 hits. | **LANDED** (`a004f9753`, #573-A) |
| 2 | TCB size `static_assert` present + effective | `task/task.hpp:1595-1599` unconditional namespace-scope `static_assert(sizeof(TaskControlBlock) <= kernel::kMemPoolMaxBlockSize)`; constant `mempool.hpp:34-39` (`inline constexpr kMemPoolMaxBlockSize`, 16384 aarch64 / 8192 else); table-equality assert `mempool.cpp:47-51`; duplicate literal pin removed → `task.cpp:1024` comment only. Runtime pin (QE-owned): `test/test_mempool.cpp:172-179`. Exactly one live `sizeof(TaskControlBlock) <=` assert repo-wide. | **LANDED** (`a004f9753`) |
| 3 | `STATIC_POOLS_ONLY` denies on the 3 named alloc paths (+ twins) | 14/14 gates in `memory/pmm.cpp`, each before lock/budget/bitmap/tracker write: primaries `alloc_page :505`, `alloc_contiguous :740`, `alloc_user_page :784`, `alloc_page_colored :824`, `alloc_user_page_colored :895`, `alloc_user_contiguous :969`, `alloc_page_table :1010`; twins `alloc_page_colored_err :866`, `alloc_user_page_colored_err :933`, `alloc_page_err :1295`, `alloc_contiguous_err :1336`, `alloc_user_page_err :1372`, `alloc_user_contiguous_err :1413`, `alloc_page_table_err :1450`. Named paths `:784-790` / `:969-975` / `:1010-1019` deny before fast path and fallback; twins deny (`:1372`/`:1413` `PMM_ERR_USER_OOM`, `:1450` typed `PMM_ERR_FROZEN_DENY`). Freeze `PMM::freeze_pools :558-563`, alias `mark_init_done :547-549`, caller `task/taskdefs.cpp:1016`. Latch/diagnostic `note_frozen_deny :49-60`, flag `g_pmm_frozen :93`. Specs `memory.md:193`, `microkernel-transition.md:74/1140/1168`. Tests `test_mem_handover.cpp:556-641` (8 probes), `test_static_pools.cpp:52-61` (page-table pair), counts `test_expected_counts.hpp:189-192` (pools1 9 / default 7). | **LANDED** (M4 + `e51347e0d`, #573-B) |

Residual code (single item, closes QE blocker (a) of the 2026-11-30 comment):

- `tools/meson/qemu_test.py` — add a serial-log summary recovery so a summary the expect driver could not match contiguously does not produce a red `RESULT: QEMU_EXIT` + a wasted identical-binary retry (`max_attempts=2`, `test-policy.tsv:17,18`; `QEMU_EXIT` is a stall signature).
- `tools/meson/tests/test_verdict_parser.py` — extend the existing host verdict-contract test (wired in `tests/meson.build:37-53`) with the recovery cases.
- Evidence artefacts only, no production code: `audits/plan-573-closeout.md` (this plan), close-out comment on #573, `src/kernel/test/memory-*testhistory.txt` rows via `tools/meson/test_history.py`.

Why the harness and not the kernel: the summary is emitted as ~10 separate `Logger::raw_write` calls (`src/lib/test.cpp:997-1030`), so a timer-tick daemon-restart line can land between the fields. Fixing that root cause means editing `src/lib/test.cpp` — **test-only scope, QE-owned, read-only to the dev lane**. Hardening the harness is dev-lane work, does not touch the kernel binary, and is robust in both failure modes.

Facts for the fix (verified): expect regex is contiguous-only (`tools/run-test.exp:50`); verdict file read at `qemu_test.py:484-489`; stall-retry branch `:493-504`; per-attempt serial log `paths["serial"]` = `<logdir>/serial.log` (`:718-729`), unlinked at every attempt start (`:446-450`); per-class log only unlinked on `attempt == 1` (`:463-467`); `pump_output` (`:378-400`); `classify_verdict` (`:641-682`) stays the single source of truth for history rows (`:735-746`); `run_all_classes.sh:176-178,231-246` derives OK/FAIL from rc + grepped counts. **Recovery must read `paths["serial"]`, never `<cls>.log`.**
- Retrieval disposition: issue #573 body + 10 comments read; tree greps/reads above; graphify/vault not needed beyond the in-plan evidence table (prior F21 audits `report-20261127-573-plan.md`, `report-20261127-573-A-code.md`, `report-20261127-573-B-code.md`, attribution `attribution-573-pools1.md` all in-repo).

## INVARIANTS & CONCURRENCY BOUNDARIES
- **No fabrication:** recovered verdict requires all four of `PLANNED`, `EXECUTED`, `PASSED`, `FAILED` as integers, `EXECUTED > 0`, `PLANNED == EXECUTED`; else "no recovery", original verdict stands. Missing/partial/truncated summary never becomes PASS.
- **No masking:** recovery runs only when expect verdict is neither `RESULT: PASS…` nor `RESULT: FAIL…` (only `TIMEOUT` / `QEMU_EXIT` / `UNKNOWN`). A genuine FAIL is never re-examined.
- **Only the last summary region:** anchor at last `" TEST SUMMARY"` (`rfind`), scan forward only; last-wins per key.
- **Read scope:** exactly one read of `paths["serial"]` per attempt, after `proc.wait()`/`monitor.join()`, before retry decision; `OSError`/missing file → silent no-op.
- **Ordering:** recovery after verdict-file read, **before** the stall-retry check — a recoverable run does not burn the second boot; `STALL-RECOVERED`/`STALL-UNRECOVERED` bookkeeping intact for genuine stalls.
- **Verdict/exit-code contract preserved:** `main()` still computes `rc` from `classify_verdict(text, cls)`; row format, history append, trimming, and `run_all_classes.sh` `rc==0 && nfail==0` rule untouched.
- **No kernel concurrency change:** zero production TU touched — no new critical section, IRQ-off window, lock-order, `ResourceTracker`, or alloc-path change; deny legs byte-identical.
- **Diagnostic integrity:** interleaved spam stays verbatim in both logs; recovery only re-derives counts the kernel printed.
- **Toolchain:** python3 stdlib only; macOS + Linux station compatible.
- **Diagnosis branch (must not skip):** if the pools1 artifact shows field lines split mid-line, no parser recovers counts → branch B, fix becomes QE-owned atomic single-write summary in `src/lib/test.cpp` (stub request), harness recovery kept as defence in depth.

## STEP-BY-STEP CHANGES
1. **Plan gate.** File as `audits/plan-573-closeout.md`; PLAN AUDIT; no code until APPROVED.
2. **Diagnosis (evidence first, no edits).** Locally build pools1 builddir (`meson setup build/meson-x86_64-pools1 … -Dconfig_defs=-DCONFIG_STATIC_POOLS_ONLY=1`), run `memory_static_pools`, read serial.log: (a) ` TEST SUMMARY` present? (b) fields individually intact? (c) interleave positions. If not reproducible locally, request QE station excerpt on #573. Record branch (A = lines intact; B = fields split). **Both branches ship step 3.**
3. **`tools/meson/qemu_test.py`: add `recover_summary_from_serial(serial_path)`.** Module-level, returns `None` or `RESULT: …` string. Read with `errors="replace"`; `OSError` → `None`. `idx = text.rfind(" TEST SUMMARY")`; `None` if < 0. Scan tail line-by-line, anchored `^\s*(PLANNED|EXECUTED|TIME_ELAPSED_MS|PASSED|FAILED):\s*(\d+)\s*$`, last-wins per key; ignore all other lines. Require `PLANNED`, `EXECUTED`, `PASSED`, `FAILED` present, `EXECUTED > 0`; `TIME_ELAPSED_MS` defaults 0. Format exactly like the expect driver + ` [serial-recovered]` suffix: PASS iff `planned == executed and failed == 0`, else FAIL.
4. **Wire into `run_attempt`** after verdict-file read (`:484-488`): if verdict starts with neither `RESULT: PASS` nor `RESULT: FAIL`, call recovery on `paths["serial"]`; on string, assign + print `[HOST] verdict recovered from serial summary (expect: <original>)`. Leave `:489-517` and `main()` untouched.
5. **`tools/meson/tests/test_verdict_parser.py`: recovery cases** on tempfile fixtures + `classify_verdict`-unchanged assertion (10 existing cases intact).
6. **No production/doc edits expected.** Re-verify `memory.md:193`, `microkernel-transition.md:74/1140/1168`, `configuration.md:73/194` state 14/14 + deleted-macro rule. If branch B confirmed, do **not** edit `src/lib/test.cpp`; post QE stub request (single pre-rendered buffer + single `raw_write`, `CAP:` block, byte-identical text).
7. **Optional close item (b):** scratch-config negative check — copy `nexios_config.h` to scratch, append `#define CONFIG_MEMPOOL_BLOCK_SIZES 16`, run `check-config.py --nexios-config <scratch>`, record error verbatim + rc.
8. **Gates before QE hand-off:** style Errors 0; host suite (`meson test --suite host` or direct parser test); `memory_static_pools` default + pools1 legs + `memory_pmm` default + `memory_mempool`, history rows via default append, verdict lines captured.
9. **Code audit:** `git diff main -- tools/meson/qemu_test.py tools/meson/tests/test_verdict_parser.py > audits/pending_patch.diff`; auditor; verbatim re-audit loop.
10. **Hand-off to QE:** full 2×3 matrix + off-x86 pools1 legs on the tree containing step 4. QE posts counts.
11. **Close #573** only after QE evidence: closure dossier (step 12 content), no open blocker, `state_reason: completed`.

## TEST STRATEGY
- **New host tests** (`test_verdict_parser.py`, `tests/meson.build:45`): stub-first fixtures: clean summary → PASS `[serial-recovered]`; interleaved (5 foreign lines between fields) → same PASS; `FAILED: 8/PASSED: 19` → FAIL (never PASS); `PLANNED: 27 EXECUTED: 19` → FAIL; truncated after `PASSED` → `None`; no banner / empty / missing file → `None`; spam `FAILED: 0` after closing `====` cannot flip `FAILED: 8` (last-wins within anchor region); `classify_verdict` 10 existing cases unchanged.
- **Existing classes (dev, pre-hand-off):** `memory_static_pools` (default + pools1) — deny pair + new verdict path; `memory_pmm` (default) — default-leg counts untouched; `memory_mempool` — TCB/pool pins. Host suite (`--suite host`) for parser + neighbours (`test_policy_timeouts`, `test_history_lock`).
- **QE re-gate:** 2×3 matrix + off-x86 pools1 (`memory_static_pools` 9/9, `memory_pmm` expected-shape).

## SIL 3 / SAFETY RISKS
- [S2] **Recovery converts a genuine hang into PASS** — stale summary re-parsed. Mitigation: serial unlinked every attempt start; read `paths["serial"]` only; anchor last banner; require `planned == executed && failed == 0`; skipped for PASS/FAIL verdicts.
- [S2] **Truncated/mid-line-split summary keeps leg red** (branch B unrepairable host-side). Mitigation: step 2 diagnoses; branch B → QE atomic-summary stub request; harness change is defence in depth; close comment states the branch.
- [S2] **Gate-facing tooling change** — PASS/FAIL + history rows every gate reads. Mitigation: full plan + code audit (no test-only exemption), pure function + unit fixtures, `classify_verdict`/`main()` rc untouched, default-leg class runs pre-hand-off.
- [S3] **Frozen-profile defect worked around, not fixed** (post-freeze daemon restart spam). Mitigation: spam preserved verbatim; respawn/limit behaviour under `STATIC_POOLS_ONLY` gets a follow-up issue.
- [S3] **`g_pmm_frozen` lock-free reads** (one-way boot flag, byte-atomic) — note as hardening candidate in close comment, no change.
- [S3] **`alloc_user_contiguous` count-validation before freeze head** (returns `PMM_ERR_INVALID`, no latch, for bad counts under freeze) — deliberate (validation ≠ allocation), state in close comment.

## OPEN QUESTIONS
- Diagnosis branch A vs B (blocks fix location, not step-3/4 change). Local repro attempted in step 2; QE station excerpt required if unreproducible.
- Branch-B kernel-side owner: confirm QE takes the atomic-summary stub if confirmed.
- Is the pools1 leg part of the close gate, or is verdict-path-fixed + counts-green sufficient?
- `memory_pmm` pools1 19/27 (8 by-design post-freeze fails): accepted shape or record expected-fail set (`configuration.md:194` note)?
- check-config negative evidence: one-shot scratch run vs permanent host fixture (`test_check_config_dead.py` + build row)?
- Gate width for harness diff: targeted re-run sufficient pre-hand-off, full 2×3 + off-x86 to QE, or full matrix before code-audit APPROVED?
