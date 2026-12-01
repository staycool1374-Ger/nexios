# PLAN AUDIT — #573 close-out (F21 landed + harness serial-summary recovery)

Scope: `audits/plan-573-closeout.md` vs tree `main` = `a96869929` (matches plan).
Method: read plan + spot-verified tree evidence (read-only, no edits).

## Evidence verified
- Dead `CONFIG_MEMPOOL_*`: `src/kernel/nexios_config.h:298` deletion note,
  `:2153` excluded-guard list; guard `tools/check-config.py:314-320` loops all
  three names; doc `docs/specs/configuration.md:73`. Repo grep = notes/guard/
  docs/audit records only, zero `#define`, zero live use.
- TCB pin: `src/kernel/task/task.hpp:1598` unconditional namespace-scope
  `static_assert(sizeof(TaskControlBlock) <= kernel::kMemPoolMaxBlockSize)`;
  duplicate-literal pin removed (`src/kernel/task/task.cpp:1024` comment only).
- `STATIC_POOLS_ONLY`: 14 `#if` deny legs in `src/kernel/memory/pmm.cpp`
  (`:505,:740,:784,:824,:866,:895,:933,:969,:1010,:1295,:1336,:1372,:1413,:1450`),
  each `g_pmm_frozen` check + `note_frozen_deny` (`:49-60`) before mutation;
  spot-checked `alloc_page_table :1010-1019` denies before fast path + fallback.
  Freeze `PMM::freeze_pools :558-563`, alias `:547-549`, caller
  `src/kernel/task/taskdefs.cpp:1016`. Flag `g_pmm_frozen :93`.
- Harness fault model: summary is ~10 separate `Logger::raw_write` calls
  (`src/lib/test.cpp:997-1030`) vs contiguous-only expect regex
  (`tools/run-test.exp:50`) — interleave breakage plausible; `src/lib/test.cpp`
  is QE-owned test scope (test-only per pipeline rules), so harness hardening is
  the correct dev-lane cut (no kernel-binary touch).
- Harness anchors: verdict read `tools/meson/qemu_test.py:484-488`,
  stall-retry `:493-504`, serial path `:718-729`, per-attempt unlink `:446-450`,
  per-class unlink on attempt 1 `:463-467`, `pump_output :378-400`,
  `classify_verdict :641-682` (multiline per-key search — interleave-tolerant),
  `main()` rc/history `:735-746`. Recovery-before-retry + rc-untouched design
  is coherent: recovery fixes the retry burn / printed verdict, gate still reads
  `classify_verdict` rc + history rows.

## FINDINGS
- [S3] `audits/plan-573-closeout.md:9` cites guard `tools/check-config.py:311-322`;
  tree guard lives at `:314-320` — rule: evidence precision; justification: the
  cited range still contains the guard and the claim stays true, tighten on code audit.
- [S3] `audits/plan-573-closeout.md:29-30,40` keeps `main()` rc from
  `classify_verdict` while `run_attempt` prints a recovered verdict —
  rule: gate-facing contract clarity; justification: divergence is safe (gate reads
  rc/history, original expect verdict stays printed), confirm both lines visible on code audit.
- [S3] `audits/plan-573-closeout.md:22` dispositions graphify/vault as not needed
  beyond the in-plan table + prior F21 chain (`report-20261127-573-plan.md`,
  `-A-code.md`, `-B-code.md` in-repo) — rule: check-7 retrieval; justification:
  acceptable for a harness-scoped close-out with full file:line table and issue
  body + 10 comments read, no block.

No S1 findings. No S2 findings — the three plan-listed S2s (stale-summary→PASS
via unlink + `PLANNED==EXECUTED` + skip on PASS/FAIL; branch-B truncation via
diagnose-first + QE stub fallback; gate-facing tooling via plan+code audit,
pure function, untouched `classify_verdict`/`main()`, default-leg runs) are
owned with mitigations; the three S3s (frozen-profile workaround, lock-free
`g_pmm_frozen` note, count-validation ordering) are noted with follow-ups.
Open questions carry safe defaults (step 3 ships in both branches; no
`src/lib/test.cpp` edit from dev; QE owns matrix + branch-B stub).

DECISION: APPROVED
