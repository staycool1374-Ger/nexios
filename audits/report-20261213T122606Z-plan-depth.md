# PLAN AUDIT — #678 depth-accounting fix (plan-depth)

- Plan: `audits/plan-678-depth.md`
- Date (UTC): 20261213T122606Z
- Auditor role: plan audit (Phase 1b). No code or plan files modified.
- Scope: production fix for two accounting defects — (A) deferred-switch apply
  force-writes `isr_nesting_depth = 1` (x86 `isr_stubs.asm:421`, rv64
  `syscall_entry.S:386-388`) before an unconditional tail dec, desynchronizing
  the counter after a nested apply; (B) the x86 tail dec (`isr_stubs.asm:530`)
  has no underflow guard (rv64 has one at `syscall_entry.S:486-496`), so an
  underflow wraps to UINT64_MAX and permanently inverts the nested-apply gate.
- Retrieval (audit check 7): plan §0 cites `graphify query
  "isr_nesting_depth deferred switch apply path context switch"` (USED),
  `get_node "isr_nesting_depth"` (USED, name-ambiguity trap noted),
  `obsidian_search_vault "isr_nesting_depth"` (USED), with dispositions for
  ignored hits — retrieval artifacts present, check 7 SATISFIED.

## Re-derivation performed (not taken on trust)

- INV-DEPTH-2 arithmetic re-derived against the actual asm sequences and HOLDS:
  save records all N live frames on the outgoing stack *including* the current
  frame whose tail dec is deferred until that stack resumes; `live := s`
  (`s >= 1`) or `1` (`s == 0`); the single post-seam tail dec (x86 `.restore`
  via `dec [gs:0x20]`; rv64 `8f` via the guarded dec; both paths verified to
  execute exactly one dec after a committed apply, with abort/defer/gen-skip/
  depth-guard paths never reaching the seam) lands on `s-1` live outer frames
  or `0` — matching the rv64 comment's observed deep-stack shape (depth 4) and
  the fresh-TCB `0 -> 1 -> dec 0` case. The outgoing==self guard preserves the
  same-stack frames correctly (old force-1 was wrong there too).
- Removal of the hardcoded reset is safe on every path that reaches the apply:
  the reset existed only on the committed path (x86 `:421`, rv64 `:386-388`),
  and the seam rebase covers exactly that point; abort/defer/gen-skip/
  depth-guard paths never had it and still don't.
- x86 guarded-dec form is safe as specified: memory-operands only (no GPR
  clobber at a point where every GPR has been popped), RFLAGS clobber is dead
  (`iretq` reloads RFLAGS from the frame), `lock inc` is cold-path-only and
  SMP-correct, and `[rel g_depth_sat]` does NOT trip `PerCpuAsmChecker`
  (verified: `tools/validate_style.py:465-503` only matches `[rel
  isr_nesting_depth]`, `[rel irq_entry_tsc]`, and bare `[rel scheduler_*]`
  atoms) — no checker exemption needed beyond the new gs-imm rule in step 17.
- Snapshot growth is safe: `TestFields` offsets in `test_isolate.cpp:171-204`
  are `sizeof`-derived via `snapshot_task_fields_size()`, so +8 B ×
  `MAX_TASKS` needs no literal-offset fixups.
- C++ direct callers (`test_atomic_context_switch.cpp:242`) are covered by the
  default arg (`= 0`, first decl only across the duplicate decls at
  `global_state.hpp:436,503`) — inert as claimed.

## FINDINGS

- [S1] aarch64 epilogue passes a live register as `apply_epilogue`, firing the
  travel block on an arch with no tail dec. Ref: `vectors.S:318-339`
  (`bl scheduler_validate_pending_switch` returns 1 in w0 on the apply path;
  x0 is not rewritten before `bl scheduler_on_context_switch` at `:339`;
  same on the `el0_sync` fault path via `b irq_context_switch_common`);
  `global_state.hpp:436,503` (new parameter); plan steps 3/10 ("comment-only,
  deliberately passes no argument"). Violated rule: the plan's own INV-DEPTH-6
  ("aarch64 must not pass 1") and its S1 mitigation ("aarch64 stays
  argument-free"). Justification: in asm there is no such thing as "passing no
  argument" — AAPCS delivers whatever is in x0, which is exactly 1 on every
  committed aarch64 apply, so with DAIF masked the seam gate
  (`apply_epilogue != 0 && !interrupts_enabled()`) passes and publishes
  `live := 1` into a counter nothing ever decrements, sticking
  `isr_nesting_own() != 0` permanently on aarch64 (park-deny, direct-switch
  refusal, gate skew) — the precise S1 the plan claims to mitigate.
- [S2] TCB growth (+8 B) against an exactly-full pool class with an
  underspecified fallback. Ref: plan steps 1-2; `task.hpp:1616-1620`
  (`static_assert(sizeof(TCB) <= kMemPoolMaxBlockSize)`, x86_64 class 8064 B
  documented exactly full in the F21 packing comments). Violated rule:
  cross-arch buildability of the plan as written. Justification: the
  `static_assert` is fail-closed (loud build break, no silent hazard), but the
  "packing fallback into the u32/u8 tail cluster" names no concrete fields, so
  the plan is not implementable as written if x86_64-debug overflows.
- [S2] Seam gate omits the `isr_nesting_own() != 0` conjunct its neighbor
  block requires. Ref: plan step 5 gate (`apply_epilogue != 0 &&
  !interrupts_enabled()`) vs the IrqGuard travel block at
  `global_state.cpp:722` (`isr_nesting_own() != 0 &&
  !arch::interrupts_enabled()`). Violated rule: INV-DEPTH-5/INV-DEPTH-6
  fail-closed posture (epilogue-only seam). Justification: without the
  nesting conjunct, any nonzero-arg call with IF=0 and a balanced-zero counter
  activates travel spuriously, and the conjunct alone would have rendered the
  S1 above inert on aarch64 (live is identically 0 there) — it is the cheap
  second barrier the plan should require.
- [S3] x86 `mov edi,1` insertion point is under-pinned. Ref: plan step 6 +
  `isr_stubs.asm:398-407` (push block, `call` at `:407`, pops restore).
  Justification: placed before the pushes (or at the old reset site `:421`) it
  corrupts the saved ISR-frame rdi; the parenthetical shows the author knows
  the envelope, but the plan should state "immediately before `call`, after
  the final `push r11`".
- [S3] Load-side poison accounting is unspecified. Ref: plan step 5 ("clamp
  poison to 0" on load; `g_depth_clamp++` only named for the save clamp).
  Justification: state explicitly whether an `s > kIsrDepthParkedMax` load also
  bumps `g_depth_clamp` or is a silent normalize, so the QE arithmetic pin has
  one expected value.
- [S3] Birth-site coverage is hand-waved. Ref: plan step 1 ("zero at every
  memset birth site"); `task.cpp` birth sites (`create` `:1422`,
  `create_user` `:1690`, `clone` `:2197` area, `spawn_thread` `:2599` area,
  `create_carved` memset-then-fields) do not all route through
  `init_task_common`. Justification: block `memset(0)` covers the new field at
  every site today, but the plan should enumerate the sites so the implementer
  verifies each rather than assuming ctor-init suffices for pool-recycled
  blocks.

## Required corrections (for the next plan revision)

1. aarch64: emit `mov x0, xzr` (or `mov x0, #0`) immediately before
   `bl scheduler_on_context_switch` in `vectors.S` (single instruction, no
   GPR pressure — x0 is dead at that point), downgrading step 10 from
   comment-only to one-line functional; keep the comment + contract line.
2. Seam gate: add `&& kernel::isr_nesting_own() != 0` to the travel-block gate
   in `global_state.cpp` (mirrors the IrqGuard block; renders any future
   stray nonzero arg inert when the counter is balanced).
3. QE stub spec: add an aa64-inert assertion (aa64 `isr_nesting_own() == 0`
   across a forced deferred switch) and a default-arg-inert case — the tests
   that would have caught finding S1 pre-merge.
4. Resolve the S2/S3 items: name the concrete tail-cluster packing fallback
   (or report measured headroom per arch), pin the `mov edi,1` insertion
   point, specify load-poison counting, enumerate the memset birth sites.

## DECISION: REJECTED

One S1 (aarch64 live-x0 as `apply_epilogue`) plus two S2s (TCB headroom
fallback, missing nesting conjunct). The rebase derivation, reset removal,
guarded-dec form, snapshot handling, and halt-path documentation posture all
verify — the plan is one revision away, with correction (1) above being the
blocking fix.

Note: no `audits/rejected_patch.diff` is emitted — this is a plan-stage
rejection with no implementation diff in the tree, so there is nothing to
`git apply`; the corrections above are the complete delta for the next
revision (`audits/plan-678-depth-rN.md`).
