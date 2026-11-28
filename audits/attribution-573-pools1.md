# ATTRIBUTION-573-POOLS1: evidence log (plan audits/plan-573-pools1-attribution.md, APPROVED audits/report-20261128-573-plan.md)

## Pre-flight (plan Step 1)
- healthcheck: SUCCESS (2026-11-28 session start).
- branch: main. HEAD: b8a3f2344 (post-testbed-merge; includes 573-A/B + QE F21/R-MEM deltas).
- `git status --porcelain` NOT empty (recorded deviation from INV-R8 — none of these affect the kernel binary):
  - M audits/pending_patch.diff, M audits/rejected_patch.diff (audit scratch, pre-existing)
  - M graphify-out/* (graph refresh debris, pre-existing)
  - M test-history.txt (KVM-CONTROL rows, this lane)
  - M prompts/PROMPT-testdev.md (station transport note, this lane)
  - ?? audits/plan-546-park-attribution.md, plan-573-pools1-attribution.md, report-2026*-546-plan.md, report-20261128-573-plan.md, this file (audit trail)
- Retrieval ledger: see plan (graphify 351 nodes USED; vault 573-term 0-hit gap; plan-562/563 USED; mempool-audit hits IGNORED stale).

## Runs
| # | date | tree | leg | config_defs verified | class | result | panic/notes | history row |
|---|------|------|-----|----------------------|-------|--------|-------------|-------------|
| 1 | 2026-11-28 17:00:49 | main b8a3f2344 | pools1 | verified post-run | memory_static_pools | PANIC P179 `mempool.cpp:179 pool.is_block_freed(block) && "free-list corruption: alloc of already-allocated block"` in reserve_then_alloc (tests 1-5 pass) | H-B signature; H-C (P193) absent |
| 2 | 2026-11-28 17:03:44 | A-reverted b8a3f2344+revert-a004f9753 (/tmp/nexios-573-ctl, B stays) | pools1 | pre-run setup | memory_static_pools | SAME PANIC P179 at mempool.cpp:172 (line shift from revert) in reserve_then_alloc | H-A FALSIFIED (no A statement in path); H-B CONFIRMED behaviorally |

## Static A-diff scoping (plan Step 4)
- `git show --stat a004f9753`: mempool.cpp single hoist hunk + task.cpp/task.hpp TCB-pin deletion + nexios_config/check-config/audits. No other mempool hunks.
- Executable delta: `constexpr` table move (values byte-identical: sizes 16..2048+MAX, counts 256,128,320,32,16,8,16,64,64) + `static_assert` + comment. Zero open-code change in `reserve`/`pop`/`push`/`free`/`init`. Answer: NO statement differs semantically.
- `git log -L 439,456`: `reserve()` dates to c1223bb45 (Phase 1, CONFIG_STATIC_POOLS_ONLY introduction) — long predates 573-A. |
