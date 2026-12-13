# PLAN AUDIT r2 — #678 depth-accounting fix (plan-depth-r2)

- Plan: `audits/plan-678-depth-r2.md` (supersedes `audits/plan-678-depth.md`)
- Prior report: `audits/report-20261213T122606Z-plan-depth.md` (REJECTED, 1×S1 + 2×S2 + 3×S3)
- Date (UTC): 20261213T123505Z
- Auditor role: plan re-audit (Phase 1b). No code or plan files modified.
- Retrieval (audit check 7): r2 §REVISION carries the r1 retrieval forward
  (unchanged plan body for the carried parts); the r1 artifacts were recorded
  and disposed per finding — check 7 SATISFIED.
- Method: every R-row re-verified against the cited file:line in the current
  tree (not taken on trust), plus a hunt for new issues introduced by the
  revision deltas.

## Resolution verification (r1 finding → r2 fix → tree evidence)

- R1 [S1] aarch64 live-x0 — RESOLVED. `vectors.S:303-339` re-read: `x0` holds
  `scheduler_validate_pending_switch`'s return (1 on the committed path,
  `:318`), is consumed only by `cmp w0,#2` / `cbz w0` (`:324-326`), and is
  dead across `:329-335` (only `x1`/`x2` used); `restore_all` reloads `x0`
  from the frame, so `mov x0, xzr` between `:335` (`str xzr,…save_rsp_to`)
  and `:339` (`bl`) is hazard-free (`mov` sets no flags; no live value
  clobbered). The single insertion point covers all three entries (`el1_irq`,
  `el0_irq`, and the `el0_sync` fault path via `b irq_context_switch_common`).
  INV-DEPTH-6 now states the corrected machine model (no "absent argument").
- R2 [S2] nesting conjunct — RESOLVED, and INV-DEPTH-7's proof re-checked:
  x86 reaches the seam only behind the depth-1/2-timer gates with the single
  `dec` in `.restore` (`:530`) strictly after the call (`:407`); rv64 entry
  `inc` (`syscall_entry.S:160-163`) is unconditional and the seam (`:374`) is
  reachable only on the committed path (defer jumps to `8f`, gen-skip/abort
  never call), so `live ≥ 1` holds even on the `force_apply` bypass — the
  conjunct is a pure fail-closed barrier, and on aarch64 it is the second of
  two independent barriers.
- R3 [S2] TCB size — RESOLVED. Class tops confirmed: 8192 x86_64/rv64, 16384
  aarch64 (`mempool.hpp:32-39`, top pinned by `mempool.cpp:47-51`); documented
  sizes 8064 x86_64 / 8256 aarch64 (`task.hpp:1616-1620`), cross-checked by
  the 8256 worst case in `cap/object_sizing.hpp:33-36` (⇒ 8264 ≤ 16384 after
  +8). `+8 B ⇒ 8072 ≤ 8192` leaves 120 B on x86_64; the compile
  `static_assert` stays the fail-closed gate and the `tsz=` anchor line exists
  (`task.cpp:1324-1328`). Fallback is now concrete and sound: `bool
  blocked_in_recv` (`task.hpp:1160`) → 7 pad bytes before the 8-aligned
  `irq_depth_save` (`:1169`), so a `uint16_t` there is zero-growth and
  `kIsrDepthParkedMax = 8` fits; the forbidden cluster accounting
  (4+1+1pad+2 = exactly 8) matches the field layout (`:1180-1197`).
- R4 [S3] insertion points — RESOLVED. x86 between `push r11` (`:406`) and
  `call` (`:407`), rv64 between `sd ra,0(sp)` (`:373`) and `call` (`:374`)
  (`a0` reloaded by `restore_all`), aa64 as R1 — all match the tree.
- R5 [S3] poison accounting — RESOLVED. One counter (`g_depth_clamp`), one
  expected value per direction (save-clamp stores max / load-poison publishes
  1 + clears slot, `g_depth_sat` delta 0); QE leg 6 scopes "never both in one
  leg", consistent with the per-event wording.
- R6 [S3] birth sites — RESOLVED. All seven confirmed as whole-block zeroes
  before any field write: `task.cpp:1107` (`create_carved`), `:1346`
  (`create`), `:1637` (`create_user`), `:2079` (`clone`), `:2512`
  (`spawn_thread`), `elf.cpp:556` (`finalize_loaded_task`), `elf_loader.cpp:777`
  (`__builtin_memset`, `try_rerun` path).
- R7 QE stubs — RESOLVED. Legs 3/4 pin both gate conjuncts (default-arg and
  balanced-zero inertness), leg 5 is the S1 regression that would have caught
  r1 pre-merge; dev lane stays out of test trees per the hand-off rule.
- Linkage check on the new declarations (step 11): the evidence-counter
  cluster at `scheduler.hpp:1961-2049` sits inside `extern "C"`, matching the
  `extern "C"` definitions in `global_state.cpp` — no linkage break; `pkd2`
  exists (`dump.cpp:91`) with the cited signature.

## New-issue hunt (revision deltas only)

- `mov x0, xzr`: no flag/GPR/stack-alignment hazard (verified above).
- Nesting conjunct: cannot suppress genuine travel (INV-DEPTH-7 re-proved
  against both asm paths, including the rv64 force bypass).
- `TaskFields` append at struct end (`:1229`): +8 B into tail padding, offsets
  stay `sizeof`-derived; capture/restore flank `context` before the harness
  live-RSP re-apply as required.
- No macro/frame/`%assign` edits; `[rel g_depth_sat]` still outside
  `PerCpuAsmChecker` patterns; halt-path and doc-drift postures unchanged and
  accepted as before. No new S1/S2/S3 introduced.

## FINDINGS

No open findings. All r1 findings (1×S1, 2×S2, 3×S3) are resolved and verified
against the tree; the revision introduces no new safety, buildability, or
test-strategy defect. (Informational only, not a finding: the plan's
`vectors.S:297` comment citation is advisory; the functional claim — no
`isr_nesting_depth` writer in that file — was confirmed by full-file read.)

## DECISION: APPROVED
