# PLAN: #678 - make isr_nesting_depth travel with the task; guard the x86 ISR-exit decrement

> Retrieval (audit check 7): graphify query "isr_nesting_depth deferred switch apply path context switch" -> USED (anchored switch_to_task scheduler_switch.cpp:375, scheduler_on_context_switch in global_state.cpp, validate_switch/validate_iret_frame); get_node "isr_nesting_depth" -> USED (graph resolves to the aarch64 PerCpu field, degree 1 - name-ambiguity trap, every step names the owning symbol explicitly); obsidian_search_vault "isr_nesting_depth" -> USED (design-review-589-r1 per-CPU authority x86-only; gs-base-swapgs-audit writer table + snapshot_restore clearing rule). Ignored: plan-583/644 (park-gate scope, carried as INV-NEST-3 constraints only).

## AFFECTED FILES
- `src/kernel/task/task.hpp` - new TCB field `isr_depth_save` (sibling of `irq_depth_save`), ctor init, doc block, `kIsrDepthParkedMax = 8`; size static_assert unchanged (verify 3 arches; packing fallback into the u32/u8 tail cluster if x86_64 hits the boundary).
- `src/kernel/core/global_state.cpp` - seam gains per-task depth save/load; new counter `g_depth_clamp`.
- `src/kernel/core/global_state.hpp` - both `scheduler_on_context_switch` decls gain `uint64_t apply_epilogue` (default `= 0` on the FIRST decl only).
- `src/kernel/arch/x86_64/isr_stubs.asm` - delete hardcoded `mov qword [gs:0x20],1`; pass `mov edi,1` before the seam call; guarded saturating `dec`; `extern g_depth_sat`; comment fixes.
- `src/kernel/arch/riscv64/syscall_entry.S` - delete `sd 1` rebase block; `li a0,1` before the call; keep the existing zero-guard; comment updates.
- `src/kernel/arch/aarch64/vectors.S` - comment-only (arch-equivalence; deliberately passes no argument).
- `src/kernel/task/scheduler.hpp` - `TaskFields` gains `isr_depth_save`; declare `g_depth_sat`/`g_depth_clamp` in the evidence-counter block.
- `src/kernel/task/scheduler_snapshot_fields.cpp` - capture/restore `isr_depth_save` with `context`.
- `src/kernel/arch/cpu_context.hpp` - rewrite INV-NEST-2 contract + handover note.
- `src/kernel/debug/dump.cpp` - surface `isr_depth_saved`, `depth_sat`, `depth_clamp`.
- Docs: `irq-preemption-contract.md` (INV-NEST-2 rewrite), `drivers.md`, `test-harness.md`, `scheduler.md` (one line each).
- `tools/validate_style.py` - PerCpuAsmChecker rule forbidding `mov qword [gs:0x20], <imm>`.
- QE-owned (stub spec only): `test_isr_depth.cpp` (new), `test_registry.cpp`, `test_isolate.cpp`, `test_per_cpu.cpp`.

## INVARIANTS
- **INV-DEPTH-1 (definition):** the counter counts ISR frames (entry inc without exit dec) on the stack the CPU is currently running - a property of the running task's stack, hence must travel.
- **INV-DEPTH-2 (rebase identity):** at a committed apply with N outgoing frames: rebase `live := saved_incoming` when `saved_incoming >= 1`, else `live := 1`; the shared tail dec then lands on `saved_incoming - 1` frames (or 0). NOT `saved+1`, NOT the historical constant 1.
- **INV-DEPTH-3 (save symmetry):** `outgoing->isr_depth_save := live` at the same instant; `incoming->isr_depth_save := 0` after publish. Slot = frames parked on my stack the live counter does not track; 0 in steady state and on fresh TCBs.
- **INV-DEPTH-4 (no wrap):** x86 exit saturates at 0 and counts (`g_depth_sat`); gates `cmp 3/jae` and `cmp 1/jbe` must never see a wrapped value. rv64 keeps its guard.
- **INV-DEPTH-5 (single seam):** travel only in `scheduler_on_context_switch`; no new asm writer, no other C++ writer. Writer census post-change: asm entry inc (x86/rv64), guarded tail dec (x86/rv64), seam rebase, percpu init 0, rv64 handover normalizer. Halt path out of scope by design.
- **INV-DEPTH-6 (seam precondition):** `apply_epilogue == 1` legal ONLY from an asm epilogue that will run exactly one depth dec after the call. aarch64 (no entry inc) must not pass 1.
- **Concurrency:** all three call sites in the ISR epilogue with IF=0 / SIE=0 / DAIF masked; fail-closed `!arch::interrupts_enabled()` conjunct kept. TCB slots written only by the CPU switching the task; no lock needed.
- **INV-PC2/INV-PC4:** x86 accesses stay `[gs:0x20]`; the only new `[rel]` is `g_depth_sat` (global evidence counter, not a per-CPU switch atom), justified in-line.
- **Uniform-frame discipline:** no ISR macro edited; `%assign` audits stay green; no new call/preserve block; x86 additions are memory-operand only (clobber no GPR).

## STEP-BY-STEP
1. task.hpp: `uint64_t isr_depth_save;` after `irq_owner_save` with full doc (travels with the stack; 0 = none; bounded by `kIsrDepthParkedMax` at load; transient; zero at every memset birth site; captured in TaskFields because it must rewind with `context`); `kIsrDepthParkedMax = 8`; ctor `isr_depth_save(0)`. No non-zero sentinel.
2. task.hpp size pin: keep the existing static_assert; verify per arch; packing fallback documented.
3. global_state.hpp: both decls -> `scheduler_on_context_switch(uint64_t apply_epilogue)`, default `= 0` on the first only; doc: 1 only from an epilogue that commits a switch and runs exactly one dec after; 0 = task/test context inert; aarch64 passes none.
4. global_state.cpp: signature change; add `uint64_t g_depth_clamp = 0;` beside `g_depth_sat`.
5. global_state.cpp travel block after the IrqGuard block: gate `apply_epilogue != 0 && !interrupts_enabled()`; same magic/`outgoing != t` checks; save `live` (clamped to `kIsrDepthParkedMax`, `g_depth_clamp++` on clamp); load `s = t->isr_depth_save` (clamp poison to 0), `live = (s != 0) ? s : 1`, `t->isr_depth_save = 0`; comment with the INV-DEPTH-2 derivation and the #514/INV-NEST-1 legality.
6. isr_stubs.asm call site: delete the reset, `mov edi,1` before `call scheduler_on_context_switch` (rdi is pushed at :401 and restored after).
7. isr_stubs.asm guarded dec: `dec qword [gs:0x20]` / `jns .depth_done` / `inc qword [gs:0x20]` / `lock inc qword [rel g_depth_sat]` / `.depth_done: iretq`. Zero added memory traffic on the happy path; RFLAGS clobber free (iretq reloads).
8. isr_stubs.asm declarations/comments: `extern g_depth_sat`; header + nested-apply guard comments updated (counter now travels; halt path intentionally leaves depth raised).
9. syscall_entry.S: `li a0,1` before the call; delete the rebase block; keep the guarded dec; comment that saturations should now be rare/zero (acceptance signal).
10. aarch64 vectors.S: comment-only arch-equivalence (identically 0; passing 1 would publish a depth never decremented).
11. scheduler.hpp: TaskFields `isr_depth_save` with "rewinds with context" rationale; declare `g_depth_sat`/`g_depth_clamp` in the evidence-counter cluster.
12. scheduler_snapshot_fields.cpp: capture next to `out[idx].context = ...`; restore next to `t->context = ...` before the harness live-RSP re-apply.
13. cpu_context.hpp: rewrite the INV-NEST-2 contract and handover note.
14. dump.cpp: extend the isr_nesting block with saved/sat/clamp.
15. irq-preemption-contract.md: INV-NEST-2 substantive rewrite (rebase rule, legality site, per-arch table, counters, halt-path exception).
16. drivers.md / test-harness.md / scheduler.md: one-line updates each.
17. validate_style.py: forbid `mov qword [gs:0x20], <imm>`.
18. Build: check-style Errors 0; all three arches build+link; CONFIG_DEBUG_IPC_SCHED still undefined.
19. QE hand-off for the test deliverables in the same cycle.

## TEST STRATEGY
- QE stub tests (`test_isr_depth.cpp`, group `per_cpu`): travel save/load arithmetic; fresh task starts 0 -> live 1 -> dec 0; default arg inert; clamp rejects poison -> live 1 + `g_depth_clamp`; snapshot rewind; saturation counter (x86/rv64 legs).
- test_isolate: reset `g_depth_sat`/`g_depth_clamp` beside `fpu_nm_depth_max`; do NOT zero the live counter (#514 rule restated).
- Existing classes x86_64 debug: per_cpu, core_sched, scheduler_core, scheduler_preemption, ipc_core, selftest, smp_multicpu (-smp 2), core_sync, fpu group, exc_table.
- Cross-arch: aarch64/riscv64 per_cpu, core_sched, ipc_core, selftest (+ arch classes for rv64 asm edit). rv64 acceptance: `g_depth_sat` stops advancing (record before/after).
- #678 evidence run (KVM station): `-cpu host` smp_multicpu x6 + `-cpu host,-tsc-deadline` x2 control; record pass counts, and on any wedge per_cpu[1].isr_nesting_depth (<= 2, non-wrapped) + depth_sat/clamp (must be 0/0). Re-apply the archived ring from `~/nexios-diag-archive/`, assert depth monotonicity, revert after. This change does NOT claim to fix the AP timer wedge - it makes depth conclusions trustworthy and removes one gate-inversion mechanism.
- History rows per class run.

## SIL 3 / SAFETY RISKS
- **[S1] Publishing a depth the arch never decrements** (aarch64 passing 1). - Mitigation: aarch64 stays argument-free; INV-DEPTH-6 in contract + vectors.S comment; audit checklist.
- **[S1] Seam with apply_epilogue=1 on a path without the tail dec.** - Mitigation: only the committed-apply path passes 1; `!interrupts_enabled()` fail-closed.
- **[S1] Off-by-one in the rebase value.** - Mitigation: INV-DEPTH-2 derivation in code + spec; QE arithmetic pin; rv64 saturation series as a live detector.
- **[S1] TCB size overflow.** - Mitigation: static_assert on 3 arches; packing fallback defined.
- **[S2] Task-context depth no longer unconditionally 0** - affects isr_nesting_own()!=0 readers (park deny, try_direct_switch, TLS publish, keyboard, dump); analysis: a task resumed inside a trap now reads 1 exactly as a never-preempted one does (restores consistency); foreign-task equality already rejected by the INV-NEST-3 owner/generation tag; verified by core_sync + scheduler_core/preemption.
- **[S2] Removing the asm reset while the seam silently no-ops** (future refactor drops `mov edi,1`). - Mitigation: default-arg-inert test; build-time grep in the audit checklist.
- **[S2] Hot-path cost.** - jns never taken; no extra load.
- **[S2] lock inc on a shared counter in the cold path.** - Accepted (cold-only, SMP-safe); rv64 non-atomic RMW left as a known S3.
- **[S2] Snapshot grows 8 B x CONFIG_MAX_TASKS.** - sizeof-derived everywhere, no literal offsets.
- **[S3] Doc drift** - steps 15/16 in the same diff.
- **[S3] Halt path stays unbalanced by design** - documented, not fixed.
- **[S3] Counter reset at isolation can mask slow drift** - per-test deltas + absolute station values reported.

## OPEN QUESTIONS
None blocking. Coordination: QE owns the test-tree files (stub spec handed over same cycle); station meson PATH must be `~/.venv-meson/bin` for the evidence run.
