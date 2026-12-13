# PLAN AUDIT — #678 AP `.restore` frame-integrity snapshot (TEMP-DIAG)

- Plan: `audits/plan-678-restore-snap.md`
- Scope: Phase 1b PLAN audit only. No code read beyond what the plan cites, except static verification of cited asm line regions, `scheduler_tick.cpp` tail lock discipline, and the referenced design docs / deep-analysis / STATE entry. No code edited, plan not edited.
- Docs taken into account: `docs/specs/threads.md`, `docs/specs/scheduler.md`, `docs/specs/sched-policy-srv.md`, `docs/specs/rms-rework.md`, `audits/deep-analysis-h2-ssdeadline-v0.3.9.md` (§§4–7), `prompts/STATE.md` #678 entry (through AM/AK/AL/R15 rounds).
- Retrieval (audit check 7): plan §header narrates graphify queries (isr_common / .restore / per-CPU indexing; H2 ring idiom) + `shortest_path isr_stubs.asm → scheduler_debug.cpp` (= none, extern-only edge) + vault search (0 matches, vault indexes audits/ only) with in-tree deep-analysis read as substitute. Artifacts are present in narrated form; literal query strings are not pasted (see S3-4).

## Verdict context

#678 mechanism per STATE: KVM-only, TSC-deadline-triggered; AP ends with timer vector latched in service (ISR=0xE0), `isr_nesting_depth=2`, first-chance NX #PF at pc=addr=0xE0, several GPRs=0xE0 — a `.restore` pop on a misaligned RSP with iretq consuming the vector slot as RIP. Open question is WHO shifts the stack by one slot inside the ISR. The plan answers it with a never-committed, CPU1-only, ring-buffered frame snapshot at the top of `.restore` plus exact invariants. That is the right probe at the right point, and the plan's fault-safety and revert discipline are adequate for TEMP-DIAG.

## FINDINGS

### [S3-1] `NoerrErr` predicate covers only `vec < 32`; `vec >= 32` shifted-err relies on sibling flags

- References: plan INV-SNAP-6 (`vec<32 && !ISR_ERR(vec) => err==0`); `isr_stubs.asm` `ISR_NOERR i` rep 32–255 (all vectors ≥ 32 are synthetic-zero err).
- Violated rule: invariant exactness / false-negative coverage (diagnostic completeness).
- Justification: a one-slot shift on the 0xE0 timer frame puts nonzero stack residue in the err slot, but the implication is vacuous for `vec >= 32`, so that residue alone never fires; detection then depends on `CsBad`/`RflagsBad`/drift firing on the same record, which the STATE evidence shape (CS=8, clean flags) suggests they will — but the gap should be documented, not silently relied upon.

### [S3-2] `CpuMismatch` is a tautology against `[gs:0x10]` and cannot detect GS corruption

- References: plan INV-SNAP-6 (`cpu==cpu_index()`); plan step 2 (`cpu` passed from `[gs:0x10]`); STATE AM round (`[gs:0x10]` never bogus, identity inference RETRACTED) and AL round (GS-identity lead).
- Violated rule: diagnostic precision (overclaimed coverage).
- Justification: both sides of the comparison derive from the same per-CPU source, so a corrupt GS reads corrupt on both sides and the flag never fires; the plan's decisive GS question was already closed by the AM raw-index round, and this flag adds no independent signal either way.

### [S3-3] A clean tail does not by itself move the fault to the C++ chain

- References: plan Phase 1 acceptance ("a clean tail at the wedge … moves the fault to the C++ chain / pre-.restore window"); plan step 6 (snapshot before `pop rax`); STATE AK round (fault = pop on misaligned RSP, iretq to 0xE0).
- Violated rule: evidentiary precision (overclaimed negative).
- Justification: the snapshot sits before the 15 pops + `add rsp,16` + `iretq`, so an intact snapshot with a subsequent wedge still leaves the pop/iretq window (and the depth-2 fault handler's own snapshot record) in the suspect set alongside the pre-`.restore` C++ path; a clean tail narrows but does not single out the C++ chain.

### [S3-4] Retrieval queries narrated, not pasted verbatim

- References: plan header line 4; operating rule on retrieval artifacts (queries plus one-line disposition each).
- Violated rule: process (audit check 7, weakest form).
- Justification: the plan states which graphify/vault queries ran and their dispositions (used / none / 0-matches with in-tree substitute), which satisfies the substance, but future plans should paste the literal query strings so the auditor need not take narration on trust.

### [S3-5] Recorder stack use below a wild FB faults no worse than the pops it precedes (accepted TEMP-DIAG residual)

- References: plan INV-SNAP-1/INV-SNAP-2 (pushes below FB, double clamp); `isr_stubs.asm` `.restore` (`pop rax` … `add rsp,16` … `iretq`, IF=0 via `cli` at epilogue entry).
- Violated rule: none (defense noted for the record).
- Justification: if FB itself is wild-unmapped, the 9-register preserve pushes fault one step before `pop rax` would have; both fault pre-state-change at the same depth, so the probe never converts a survivable state into a fatal one — it only moves an inevitable nested fault trivially earlier, which is acceptable for a never-committed diagnostic.

### [S3-6] `Truncated` records are excluded from the violation mask (near-page-end wedge could hide)

- References: plan step 1 (`kSnapViolationMask` excludes `Truncated`/`UserFrame`/`Armed`/`RbpUsable`); plan step 2 (slot bound + `Truncated`).
- Violated rule: none (coverage note).
- Justification: excluding `Truncated` is correct against false positives, but a wedge whose FB lands within ~176 B of a page end would record `Truncated` instead of a violation; the flag is retained in the record so the evidence is degraded rather than lost, and AP kernel-stack geometry makes this the unlikely tail, not the expected case.

## Explicit non-findings (checked, no violation)

- Frame-layout table (FB+0..14 GPR pop order, FB+15 vec, FB+16 err, FB+17 RIP, FB+18 CS, FB+19 RFLAGS, FB+20/21 user-only under CS.RPL==3) matches `isr_stubs.asm` push/pop order, the `%assign` uniform-frame audit, and the `add rsp,16` + single `iretq` exit.
- `r11=[gs:0x10]` liveness at every `.restore` inbound edge (set once after `cli`, preserved across all diagnostic call blocks, abort path restores before fall-through) and the CPU1 filter before any call, so BSP pays only the compare/branch.
- Entry-store register safety (`rax`/`r11` dead at the post-push insertion point, flags dead) and apply-path invalidation correctness (clear after the `mov rsp` switch; `.abort_switch` correctly needs none since `rsp=rbx` restores FB).
- 9-register preserve-block sufficiency (caller-saved set; `rbx`/`rbp`/`r12–r15` covered by C callee-saved ABI under `-mgeneral-regs-only`, the same discipline as the four existing `scheduler_diag_*` sites).
- `INV-SNAP-7` alignment reasoning (misalignment-tolerant plain loads; no SSE in the recorder path).
- Tick-tail dump lock context (`scheduler_tick.cpp` tail runs after the adopted `scheduler_lock_` scope closes; insertion after `note_tick()` is in the documented lock-free tail, BSP-only, every-128th-tick, one-shot, bounded `<=8` entries — no #582 fail-closed trip).
- Revert completeness (three checkouts + header removal + `grep -rn "678_\|isr_snap\|TEMP678" src/` proof + clean TCG run; no build-system edit since `src/meson.build` discovers the TU and `nasm_gen` covers the asm).
- Cross-arch scope (x86_64-only TEMP-DIAG with documented build+link-green equivalence and zero code touched on aa64/rv64) is proportionate for a never-committed, trigger-specific (TSC-deadline) probe.
- Phase 0 control (undiagnosed KVM baseline) plus the stated de-escalation order (drop entry store → reduce depth → gate to `vec==0xE0`, never add instrumentation to "fix" masking) adequately contains perturbation/masking risk.

## DECISION: APPROVED

No S1/S2 findings. Six S3 notes only (predicate coverage gap, tautological CPU check, clean-tail overclaim, verbatim-query hygiene, accepted fault-equivalence residual, truncation masking note) — none blocks execution of this TEMP-DIAG plan.
