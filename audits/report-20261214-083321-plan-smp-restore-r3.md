# AUDIT REPORT 20261214-083321-plan-smp-restore-r3
PATCH: (plan audit — no code diff; artifact reviewed: audits/plan-678-smp-restore.md REVISION r3)
FILES: src/kernel/test/test_isolate.cpp, docs/specs/test-harness.md

## FINDINGS
- [S3] audits/plan-678-smp-restore.md step 8 — wrong panic qualifier: `kernel::panic(...)` does not exist
  WHY: `panic` is declared `extern "C"` at global scope (src/lib/assert.hpp:29), so the specified `kernel::panic(...)` fails to compile; the plan's own line 316 already prescribes the correct bare `panic(...)` form (as used by scheduler_smp.cpp inside namespace kernel and by ENSURE).
- [S3] audits/plan-678-smp-restore.md TEST STRATEGY release-build evidence — `src/kernel-release.elf` is not an emitted path
  WHY: Both build types emit `src/kernel-debug.elf` under different builddirs (`build/meson-<arch>` vs `build/meson-<arch>-release`; src/meson.build:371, tools/meson/qemu_test.py:902-923, no `kernel-release` string anywhere under tools/), so the two loops match nothing on the release leg and the release half of the check is vacuous as written — loop over the two builddirs' `src/kernel-debug.elf` instead.
- [S3] audits/plan-678-smp-restore.md TEST STRATEGY check 2 — expected 1/1 rests on a word-level accident
  WHY: The count is 1 per image only because the Logger literal reads "absent from the restored snapshot set" (with "the") while the grep pattern `absent from restored snapshot set` matches solely the panic literal; any rewording silently breaks the check — anchor on one stable shared substring or quote both literals verbatim in the command.
- [S3] audits/plan-678-smp-restore.md step 1 freeze check — pointer-equality membership has a same-address aliasing blind spot
  WHY: A test task recycled onto a dead-baseline block (baseline dead tasks are deliberately unpinned, test_isolate.cpp:478-483) and left running on the AP matches the snapshot array by address with a different occupant id, passing the freeze while INV-7 later skips it; the convicted stack rewind stays prevented (pointer skip still applies) but consider a freeze-time id cross-check via the captured task-fields before closing.
- [S3] audits/plan-678-smp-restore.md AFFECTED FILES — stale revision label
  WHY: Line 87 still reads "this artifact (r2)" in the r3 document.

## PATCH
No machine patch applies: this is a plan-artifact audit (no code diff under review). The S3 items above are mechanical corrections for the developer pass; no src/ or plan file was modified by this audit.

## VERIFICATION (r2 findings disposition)
- R8 [S2] pin-after-rewind — RESOLVED by scheme replacement. The r2 `contain_unregistered_frozen_after_pool_restore()` helper is deleted (step 1 + R10 check 3), all "leak/WARN/for-the-cycle/DEBUG-pin" claims are explicitly disclaimed (step 8, "Claims this replaces"), and the cited mechanism facts check out: `restore_pool_data` rewrites every pool block (mempool.cpp:330-340), `restore_pool_meta` re-frees capture-free blocks into the rebuilt free list (mempool.cpp:283, 297-311), and `pin_block` on such a block trips `ENSURE(!freed)` which always panics (mempool.cpp:367-368, assert.hpp:48-54).
- R8 panic reachability — VERIFIED fail-closed-only. The freeze runs before any restore step (step 2 adjacency, unchanged and still sound); the only tasks any CPU can legitimately run at a boundary are the BSP harness (explicitly skipped), per-CPU idles (appended to `all_tasks_` + id table by `create_ap_idle`, scheduler_registry.cpp:671-674, hence pointer-present in the captured array), and joined/drained witnesses (no longer any CPU's current). AP idle blocks are capture-pinned (test_isolate.cpp:484-490) and idle tasks are never freed, so a legitimate run cannot trip the terminator; a DEBUG-only or release-only split is gone by construction (no `#if` in step 8).
- R8 panic-in-harness acceptability — ACCEPTED with disclosure. The panic site holds no locks (`quiesce_enter` is lock-free; canary checks are lock-free), runs under the pre-existing BSP IF=0 guard, and the availability cost is now an explicit [S2] risk entry (SIL3 section) with the silent-UAF alternative correctly ranked worse.
- R9 [S3] pin permanence — RESOLVED. No pin is taken anywhere; pre-existing baseline-pin recapture behaviour is documented as unchanged in the follow-up note, and single-file rollback leaves no new pinned residue.
- R10 [S3] executable release checks — RESOLVED in form, with corrections noted above. Check 1 (probe DEBUG-only) counts are plausible (one literal in, compiled out in release); check 2 counts hold only via the "the"-asymmetry (see S3); check 3 (deleted helper name absent) is a valid guard.
- R11 [S3] Assumption A1 — RESOLVED. A1 is stated with justification (AP idle via `create_ap_idle`, `ap_tick` early-return under the create-time quiesce before `capture_percpu`, aborted-arm atom hygiene), and the step-7 log-only probe is named as its detector with a two-branch triage (frozen-set target = live arm; otherwise A1 violation routed to the follow-up issue).
- R12 [S3] dead counter — RESOLVED. `g_frozen_remote_unregistered` and the `registered` field are gone with no dangling consumers (remaining "registered/unregistered shape" prose refers to freeze-pass vs freeze-miss, consistent with INV-7).
- Revision-log honesty — confirmed: R8-R12 entries match the normative sections; the r1->r2 log correctly marks R4 as superseded; rollback and risk sections reflect the panic scheme.
- Retrieval artifacts — present and carried forward (r1/r2 reports consumed as inputs); PROMPT-audit check 7 satisfied. Scope remains test-harness-only; no production API is added (`panic` is pre-existing `extern "C"`, assert.hpp already included at test_isolate.cpp:25).

DECISION: APPROVED
