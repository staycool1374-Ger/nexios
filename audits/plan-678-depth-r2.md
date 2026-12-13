# PLAN r2: #678 — make `isr_nesting_depth` travel with the task; guard the x86 ISR-exit decrement

## REVISION r2

Supersedes `audits/plan-678-depth.md`; resolves every finding in
`audits/report-20261213T122606Z-plan-depth.md` (verdict REJECTED, 1×S1 + 2×S2 +
3×S3). Everything the audit verified is carried unchanged: INV-DEPTH-2 rebase
arithmetic, safety of removing the hardcoded reset, the x86 `dec`/`jns`/`undo`
form, the `[rel g_depth_sat]` checker status, snapshot growth being
`sizeof`-derived, and default-arg inertness for C++ callers.

| # | Finding | Resolution in r2 |
|---|---|---|
| R1 | **[S1]** aarch64 epilogue delivers live `x0` (=1 from `scheduler_validate_pending_switch`) as `apply_epilogue`, firing travel on an arch with no tail dec | Step 10 is now **functional**: `mov x0, xzr` immediately before `bl scheduler_on_context_switch` (`vectors.S:335`→`:339`). The r1 premise ("asm passes no argument") is withdrawn and named as a trap in the step, in INV-DEPTH-6 and in the SIL 3 table. INV-DEPTH-6 kept. |
| R2 | **[S2]** seam gate omits `isr_nesting_own() != 0` | Step 5 gate is now `apply_epilogue != 0 && kernel::isr_nesting_own() != 0 && !arch::interrupts_enabled()` (mirrors `global_state.cpp:722`). Two independent barriers now protect aarch64. Added **INV-DEPTH-7** proving the conjunct cannot suppress a genuine travel (live ≥ 1 at every real call site). |
| R3 | **[S2]** TCB +8 B vs a full pool class; fallback named no fields | Step 2 now reports the per-arch arithmetic with citations (8072 ≤ 8192 ⇒ 120 B margin on x86_64/riscv64; 8264 ≤ 16384 on aarch64), adds a DEBUG `tsz=` measurement to the existing `[TCB] create` line so the number is recorded on all three arches, and names the exact zero-growth fallback (`uint16_t isr_depth_save` after `bool blocked_in_recv`, inside 7 existing pad bytes) — plus explicitly forbids the `last_caller_gen` cluster, which is exactly full. |
| R4 | **[S3]** `mov edi,1` insertion point unpinned | Step 6 pins it between `push r11` (`:406`) and `call` (`:407`), with the reason (rdi pushed at `:401`). rv64 and aarch64 insertion anchors pinned identically (steps 9, 10). |
| R5 | **[S3]** load-side poison accounting unspecified | Step 5 fixes **one** counter and **one** expected value: any clamp event (`> kIsrDepthParkedMax` at save **or** at load) bumps `g_depth_clamp` exactly once; a poisoned load publishes `live = 1`, clears the slot, delta == 1, `g_depth_sat` delta == 0. |
| R6 | **[S3]** birth sites hand-waved | Step 1 enumerates all **7** `memset` birth sites (task.cpp ×5, elf.cpp, elf_loader.cpp) plus the ctor path, each with its line, and states why ctor-init alone is insufficient for pool-recycled blocks. |
| R7 | QE stub spec gaps | TEST STRATEGY adds `isr_depth_aa64_inert` (the test that would have caught S1 pre-merge), `isr_depth_default_arg_inert` and `isr_depth_balanced_zero_inert` (the S2 regression leg). |

Retrieval evidence is unchanged from r1 and still applies.

---

## AFFECTED FILES
- `src/kernel/task/task.hpp` — new TCB field `isr_depth_save` beside `irq_depth_save`; ctor initializer; `kIsrDepthParkedMax`; doc block (semantics, 0 default, clamp rule).
- `src/kernel/task/task.cpp` — DEBUG-only size measurement: `tsz=` + `sizeof(TaskControlBlock)` appended to the existing `[TCB] create` raw-serial line (`:1324-1328`); no non-DEBUG change.
- `src/kernel/core/global_state.cpp` — `scheduler_on_context_switch` gains the per-task depth save/load (single C seam, all three arches) behind the three-conjunct gate; new evidence counter `g_depth_clamp` beside `g_depth_sat`.
- `src/kernel/core/global_state.hpp` — both declarations gain `uint64_t apply_epilogue`; default `= 0` on the **first** declaration only (same `kernel::gs` scope ⇒ a repeated default is ill-formed); contract doc incl. INV-DEPTH-6/7.
- `src/kernel/arch/x86_64/isr_stubs.asm` — delete `mov qword [gs:0x20], 1`; pass `apply_epilogue = 1` (`mov edi, 1` at the pinned point); replace the bare `dec` with the saturating guarded form; `extern g_depth_sat`; header/guard comments.
- `src/kernel/arch/riscv64/syscall_entry.S` — delete the `sd 1` rebase block (`:378-388`); pass `apply_epilogue = 1` (`li a0, 1` at the pinned point); comments. Tail `beqz → g_depth_sat` guard kept verbatim.
- `src/kernel/arch/aarch64/vectors.S` — **one functional instruction** (`mov x0, xzr` before the `bl`) + the arch-equivalence comment.
- `src/kernel/task/scheduler.hpp` — `TaskFields` gains `uint64_t isr_depth_save` (rewinds with `context`); `g_depth_sat`/`g_depth_clamp` declarations in the evidence-counter cluster (`fpu_nm_depth_max` precedent, `:2033-2038`).
- `src/kernel/task/scheduler_snapshot_fields.cpp` — capture + restore of `isr_depth_save` (one line each) with the "travels with `context`, unlike `irq_depth_save`" rationale.
- `src/kernel/arch/cpu_context.hpp` — INV-NEST-2 contract comment rewrite (`:99-113`) + handover-normalizer note (`:144-151`).
- `src/kernel/debug/dump.cpp` — `dump_scheduler_info()`: `isr_depth_saved`, `depth_sat`, `depth_clamp`.
- `docs/specs/irq-preemption-contract.md` — INV-NEST-2 substantive rewrite (rebase value, per-arch table, halt-path exception, counters).
- `docs/specs/drivers.md` — ISR flow sketch (`:308`, `:325`): guarded `dec` + rebase = incoming parked depth.
- `docs/specs/test-harness.md` — `:261` seam-state line.
- `docs/specs/scheduler.md` — `:152` park-gate wording (depth 0 **or** owner-verified trap level).
- `tools/validate_style.py` — `PerCpuAsmChecker` regression rule: no `mov qword [gs:0x20], <imm>`.
- QE-owned (stub spec only; dev lane never edits test trees): `src/kernel/test/test_isr_depth.cpp` (new), `test_registry.cpp` (registration), `test_isolate.cpp` (counter resets), `test_per_cpu.cpp` (optional extension).

## INVARIANTS & CONCURRENCY BOUNDARIES
- **INV-DEPTH-1 (definition).** `per_cpu[c].isr_nesting_depth` counts ISR frames whose entry `inc` has executed and whose exit `dec` has not, **on the stack the CPU is currently running**. It is a property of the task's stack, not of the CPU — hence it must travel.
- **INV-DEPTH-2 (rebase identity — verified by the r1 audit, unchanged).** At a committed apply, `live_outgoing = N` (frames on the outgoing stack, including the frame whose tail `dec` is deferred to its own resume). The apply abandons the innermost frame; the resume's single tail `dec` performs that frame's exit on the incoming stack. Correct rebase: `live := saved_incoming` when `≥ 1`, else `1` — the tail `dec` then lands on `saved-1` (frames still live on the incoming stack) or `0`. Not `saved+1`; not the historical constant `1`.
- **INV-DEPTH-3 (save symmetry).** `outgoing->isr_depth_save := live` at the same instant; `incoming->isr_depth_save := 0` after publishing. Slot meaning: "frames parked on my stack that the live counter does not track"; 0 in steady state and in every freshly born TCB.
- **INV-DEPTH-4 (no wrap).** x86 ISR exit saturates at 0 and counts the event; rv64 keeps its existing `beqz → g_depth_sat`. The apply gates (`cmp depth,3 / jae`, `cmp depth,1 / jbe`) must never see a wrapped value.
- **INV-DEPTH-5 (single seam).** Depth travel happens only in `scheduler_on_context_switch`. Post-change writer census: asm entry `inc` (x86/rv64), asm guarded tail `dec` (x86/rv64), the seam rebase, `percpu_init_*` = 0, handover normalize (rv64 only). `first_chance_halt → crash_halt` never returns, so its raised depth is terminal and by design.
- **INV-DEPTH-6 (precondition on the seam).** `apply_epilogue == 1` is legal **only** from an asm epilogue that runs exactly one depth `dec` after the call. **In asm there is no "absent argument": AAPCS/SysV deliver whatever the register holds** — the caller must therefore *write* the value (this was the r1 S1: aarch64 had `w0 == 1` from `scheduler_validate_pending_switch`). An arch with no entry `inc` (aarch64) must pass 0 explicitly.
- **INV-DEPTH-7 (the nesting conjunct cannot hide a real travel).** Every genuine call site is reached only after `scheduler_validate_pending_switch` returns 1 inside an ISR epilogue whose entry `inc` has executed and whose `dec` has not; no `dec` precedes the seam on any of those paths (the single `dec` lives in `.restore`/`8f`). Therefore `isr_nesting_own() ≥ 1` at every real call, and the r2 gate conjunct is a pure fail-closed extra barrier, not a filter on legitimate traffic.
- **Concurrency.** All three call sites are inside the ISR epilogue with `IF=0` (x86 `cli` `:164`), `SIE=0` (rv64 entry), `DAIF` masked (aarch64) — the same window the `#545 Phase-1b` IrqGuard travel relies on. No lock, no allocation, no new critical section. TCB slots are touched only by the CPU performing that switch (dispatch exclusivity).
- **INV-PC2 / INV-PC4.** New x86 accesses stay `[gs:0x20]`; the only new `[rel …]` is `g_depth_sat`, a single global evidence counter (not in `PerCpuAsmChecker._pc4_atoms`, re-verified by the audit).
- **Uniform-frame discipline untouched.** No `ISR_NOERR`/`ISR_ERR` macro is edited, so `isr_frame_bytes_noerr/err`, `isr_noerr_count`, `isr_err_count`, `isr_err_mask_0_31` and the two assemble-time `%error` audits keep their values. No new `call` ⇒ no new preserve block; the added x86 instructions are memory-operand only and clobber no GPR (RFLAGS is reloaded by `iretq`).

## STEP-BY-STEP CHANGES

1. **`src/kernel/task/task.hpp` (field).** Declare `uint64_t isr_depth_save;` immediately after `irq_owner_save` (`:1170`) with the INV-DEPTH-3 doc block and: "0 = no parked frames; bounded by `kIsrDepthParkedMax` at both ends of the travel; zero at every memset birth site; captured in `TaskFields` because it must rewind with `context`." Add `static constexpr uint64_t kIsrDepthParkedMax = 8;` next to it. Add `isr_depth_save(0),` to the ctor initializer list (`:435`).
   **Birth-site census (verify each; all seven `memset` the whole block before any field write — ctor-init alone is NOT sufficient because the memset-then-fields paths never run the ctor):**
   - `TaskControlBlock::create` — `task.cpp:1346`
   - `TaskControlBlock::create_user` — `task.cpp:1637`
   - `TaskControlBlock::clone` — `task.cpp:2079`
   - `TaskControlBlock::spawn_thread` — `task.cpp:2512`
   - `TaskControlBlock::create_carved` — `task.cpp:1107` (explicitly "never ctor-built")
   - `elf::finalize_loaded_task` — `elf.cpp:556`
   - `ElfLoader::try_rerun` — `elf_loader.cpp:777`
   Confirm by inspection that none of the seven is preceded by a partial-field write that the new field could inherit; no edit is expected at any of them (block `memset(0)` covers the field).

2. **`src/kernel/task/task.hpp` (size pin) + `task.cpp` (measurement).** Keep `static_assert(sizeof(TaskControlBlock) <= kernel::kMemPoolMaxBlockSize)` (`:1619`) as the compile gate. Recorded per-arch arithmetic (authoritative sources, no build available at plan time): class top = `kMemPoolMaxBlockSize` 8192 (x86_64, riscv64) / 16384 (aarch64) — `mempool.hpp:32-39`, pinned to the table top by `mempool.cpp:47-51`; documented `sizeof(TaskControlBlock)` 8064 (x86_64) / 8256 (aarch64) — `task.hpp:1616-1620`, cross-checked by `object_sizing.hpp:33-36`. With +8 B: **8072 ≤ 8192 (120 B margin) on x86_64/riscv64**, 8264 ≤ 16384 (8120 B margin) on aarch64 ⇒ **no fallback needed**; the assert still has room for ~15 more 8-byte fields on x86_64. To make this *measured* rather than documented, append ` tsz=` + `Logger::print_dec(sizeof(TaskControlBlock))` to the existing DEBUG line at `task.cpp:1324-1328` and record the three arch values in the issue's work-begun comment before the code audit.
   **Named zero-growth fallback (only if the assert ever trips):** declare `uint16_t isr_depth_save` immediately after `bool blocked_in_recv` (`task.hpp:1160`) — that position is followed by 7 bytes of existing alignment padding before the 8-aligned `uint64_t irq_depth_save` (`:1169`), so a 2-byte field consumes pad and grows the TCB by 0. `kIsrDepthParkedMax = 8` fits; the seam widens with `static_cast<uint64_t>`. **Do not** use the `last_caller_gen` (u32) / `ipc_direct_attempts` (u8) / `ipc_wake_obs_tick16` (u16) cluster: that 8-byte group is exactly full (4 + 1 + 1 pad + 2), so any insertion there grows the struct by 8.

3. **`src/kernel/core/global_state.hpp`.** Both declarations (`:436`, `:503`) become `extern "C" void scheduler_on_context_switch(uint64_t apply_epilogue) noexcept;` with `= 0` on the **first** only. Extend the doc: "1 = committed ISR-epilogue apply that will execute exactly one depth `dec` after return (x86_64 `isr_stubs.asm`, riscv64 `syscall_entry.S`); 0 = task-context/test call or an arch with no entry `inc` (aarch64 *writes* 0 explicitly — INV-DEPTH-6: asm always delivers a register value, so 'no argument' does not exist)."

4. **`src/kernel/core/global_state.cpp` (definition + counter).** Signature at `:641` gains the parameter. Beside `uint64_t g_depth_sat = 0;` (`:138`) add `uint64_t g_depth_clamp = 0;` — evidence only, never read by a gate, approximate under SMP by design, reset in test isolation.

5. **`src/kernel/core/global_state.cpp` (travel block).** Immediately after the IrqGuard travel block (`:758`), add a sibling block:
   - **Gate (r2):** `if (apply_epilogue != 0 && kernel::isr_nesting_own() != 0 && !arch::interrupts_enabled())` — the nesting conjunct mirrors `:722` and is the arch-neutral second barrier; INV-DEPTH-7 in the comment states why it cannot suppress a genuine travel.
   - Inside: the same `incoming_valid`/`outgoing_valid` magic checks and `outgoing_task != t` (mirror `:724-731`).
   - **Save:** `live = isr_nesting_own();` if `live > TaskControlBlock::kIsrDepthParkedMax` then `++g_depth_clamp; live = kIsrDepthParkedMax;` `outgoing_task->isr_depth_save = live;`
   - **Load (r2 poison rule — one counter, one expected value):** `s = t->isr_depth_save;` if `s > TaskControlBlock::kIsrDepthParkedMax` then `++g_depth_clamp; s = 0;` `t->isr_depth_save = 0;` `isr_nesting_own() = (s != 0) ? s : 1;` ⇒ an implausible loaded slot publishes `live == 1`, clears the slot, and bumps `g_depth_clamp` **exactly once** (never silent). No `g_depth_sat` movement on this path.
   - Comment: the INV-DEPTH-2 derivation (why `s`, why the `1` floor) and the `#514`/INV-NEST-1 citation — this write is legal **only** here (committed apply, IRQs masked, exactly one tail `dec` follows), never in task context or `snapshot_restore`.

6. **`src/kernel/arch/x86_64/isr_stubs.asm` (call site).** Delete the hardcoded reset and its comment (`:418-421`). Insert `mov edi, 1` **between `push r11` (`:406`) and `call scheduler_on_context_switch` (`:407`)** — i.e. immediately before the call, after the final push of the preserve block (`:398-406`). Rationale in the comment: `rdi` is saved at `:401`, so writing it after the pushes leaves the interrupted rdi in the frame; writing it *before* the push block would corrupt the saved slot, and placing it at the old reset site (`:419-421`) would run it after the call (too late to reach the seam) and re-introduce defect A.

7. **`src/kernel/arch/x86_64/isr_stubs.asm` (guarded dec).** Replace `dec qword [gs:0x20]` (`:530`) with (memory-operand only, no GPR clobber, `dec` sets SF / `jns` tests it):
```
    dec qword [gs:0x20]
    jns .depth_done
    inc qword [gs:0x20]            ; underflow: saturate at 0 instead of wrapping
    lock inc qword [rel g_depth_sat]
.depth_done:
    iretq
```
   Comment: INV-DEPTH-4; the wrapped-value consequence (`cmp 3/jae` always taken, `cmp 1/jbe` never ⇒ the nested-apply gate inverts permanently); cold path (drift only); `[rel g_depth_sat]` is a single global evidence counter, not a per-CPU atom (INV-PC4 inapplicable); RFLAGS clobber is free (`iretq` reloads it from the frame); zero added memory traffic on the happy path versus a `cmp`+`dec` form.

8. **`src/kernel/arch/x86_64/isr_stubs.asm` (declarations/comments).** Add `extern g_depth_sat`; update the header note (`:26-28`) and the nested-apply guard comment (`:169-200`) to state that the counter now travels per task (no more net "depth := 0" per apply) and that the halt path intentionally leaves depth raised.

9. **`src/kernel/arch/riscv64/syscall_entry.S`.** Insert `li a0, 1` **between `sd ra, 0(sp)` (`:373`) and `call scheduler_on_context_switch` (`:374`)** (`a0` is reloaded from the frame by `restore_all`); delete the `Issue #641` rebase block (`:378-388`) and replace its comment with a pointer to the seam rebase + value rule. Keep the `8:` guarded dec (`:486-496`) unchanged; update its comment: saturations are now expected to be zero/rare (they were the artefact of the hardcoded 1 — the acceptance signal).

10. **`src/kernel/arch/aarch64/vectors.S` (r2: functional).** Insert `mov x0, xzr` **between `str xzr, [x2, #:lo12:scheduler_save_rsp_to]` (`:335`) and `bl scheduler_on_context_switch` (`:339`)**. Comment (verbatim intent): "INV-DEPTH-6: `apply_epilogue` must be 0 on this arch — there is no entry `inc` and no `.restore` `dec`, so the counter is identically 0 here (the effective counter is the plain global via `isr_nesting_own()`). `x0` still holds `scheduler_validate_pending_switch`'s return (1 on the committed path at `:318`), and asm has no concept of an absent argument — AAPCS delivers whatever x0 holds. Publishing `live := 1` here would stick `isr_nesting_own() != 0` forever (park deny, `try_direct_switch` refusal). `x0` is dead: the interrupted value lives in the `save_all` area and `restore_all` reloads it." The same instruction covers the `el0_sync` fault path, which reaches this code by `b irq_context_switch_common`.

11. **`src/kernel/task/scheduler.hpp`.** Add `uint64_t isr_depth_save;` at the end of `TaskFields` (`:1229`) with: "Rewinds with `context`: the slot names how many trap frames the parked `context.rsp` still holds; rewinding it independently of `context` would make the pair inconsistent (unlike the `irq_*_save` ownership latches, which are deliberately not rewound)." Add `extern uint64_t g_depth_sat;` / `extern uint64_t g_depth_clamp;` to the evidence-counter cluster (`:2033-2038`) with the same `// NOLINTNEXTLINE(bugprone-dynamic-static-initializers)` style and "reset in test_isolate restore".

12. **`src/kernel/task/scheduler_snapshot_fields.cpp`.** One capture line beside `out[idx].context = t->context;` (`:235`) and one restore line beside `t->context = saved[j].context;` (`:101`), both before the harness live-RSP re-apply (`:110-112`), with the step-11 rationale.

13. **`src/kernel/arch/cpu_context.hpp`.** Rewrite `:99-113` (INV-NEST-2): per-execution-context depth, rebased at every committed trap-tail switch to the incoming task's parked depth (min 1); a task never suspended in a trap reads 0, a task resumed inside a trap reads the number of frames still parked on its own stack; the shared tail `dec` is the only decrement and saturates at 0. Update `:144-151`: the normalizer's verify-only posture on x86_64/aarch64 is unchanged and still correct.

14. **`src/kernel/debug/dump.cpp`.** In `dump_scheduler_info()` extend the `isr_nesting` block (`:177-180`) to `pkd2("isr_nesting", live, "isr_depth_saved", cur_saved)` (magic-guarded) plus `pkd("depth_sat", g_depth_sat)` and `pkd("depth_clamp", g_depth_clamp)`. Read-only, no new locks.

15. **`docs/specs/irq-preemption-contract.md`.** Rewrite INV-NEST-2 (`:81-86`): the rebase value rule, where the write is legal (committed trap tail, IRQs masked), the per-arch table (x86_64 asm + seam; riscv64 seam with the guard retained; aarch64 **no counter, seam arg written as 0**), the two counters, and the halt-path exception ("an unrecoverable fault leaves the depth raised and the EOI unwritten by design; a halted CPU is not an accounting violation"). No renumbering.

16. **`docs/specs/drivers.md` / `test-harness.md` / `scheduler.md`.** The three single-line updates listed in AFFECTED FILES.

17. **`tools/validate_style.py`.** In `PerCpuAsmChecker` (`:465`) add `_no_imm_depth_write = re.compile(r"mov\s+qword\s+\[\s*gs:0x20\s*\]\s*,")` → error "the ISR depth slot must never be force-written; it travels per task via scheduler_on_context_switch (issue #678)". Comment names defect A.

18. **Build/style gate.** `make check-style` (Errors 0) and `tools/meson/build.sh` for all three arches (the `static_assert` and the new `tsz=` line are the size evidence); confirm `grep -n CONFIG_DEBUG_IPC_SCHED src/kernel/debug/ipc_sched_trace.hpp` still shows it undefined before any test run.

19. **QE hand-off.** Deliver TEST STRATEGY to the QE lane in the same cycle (the dev lane must not edit `src/kernel/test/`).

## CROSS-ARCH STATEMENT
- **x86_64:** real implementation — seam rebase (value-correct, replacing the force-1), `mov edi,1` at the pinned point, saturating guarded tail `dec`, `%assign` audits untouched.
- **riscv64:** real implementation — seam rebase replaces the `sd 1` rebase; `li a0,1` at the pinned point; existing saturating `dec` retained verbatim (cross-arch parity of the guarantee, not of the instruction).
- **aarch64:** **functional one-instruction change** (`mov x0, xzr`) plus documentation. Evidence for the arch-equivalence of the *accounting*: `vectors.S` contains no writer of `isr_nesting_depth` (only the comment at `:297`), never runs an entry `inc` or a tail `dec`, and `isr_nesting_own()` therefore reads the plain global, identically 0 (`cpu_context.hpp:99-112`, `aarch64/hal/percpu.cpp:31-38`). A depth that is always 0 has nothing to travel; the required work is to keep the *argument* out of the seam (done) and to state the posture (done). The TCB field, snapshot, dump and seam plumbing are arch-neutral and compile on all three.
- Shared surfaces shipped on all three arches in this cycle: TCB field, `TaskFields`, seam signature/gate, dump, docs.

## TEST STRATEGY
- **New stub tests for QE — `src/kernel/test/test_isr_depth.cpp`, registered via `register_isr_depth_tests()` into the `per_cpu` group (`test_registry.cpp:980`; also inside `selftest`, `:1240`).** Seam-level bodies (no asm dependence); arch-specific legs gated with `#if` exactly like `test_per_cpu.cpp`.
  1. `isr_depth_travel_save_load` — under `IrqGuard` (IF=0), `++isr_nesting_own()` twice (depth 2), current = A, `next_task_id = B`, call `scheduler_on_context_switch(1)`; assert `A->isr_depth_save == 2` and `isr_nesting_own() ==` (`B->isr_depth_save` host-set to 3 ⇒ 3; 0 ⇒ 1). Restore all mutations in-body (precedent `atomics_assembly_bridge`).
  2. `isr_depth_fresh_task_starts_zero` — `B->isr_depth_save == 0` ⇒ live becomes 1, and after a simulated tail `dec` the counter is 0 (not UINT64_MAX).
  3. `isr_depth_default_arg_inert` — `scheduler_on_context_switch()` with depth raised ⇒ live unchanged (the C++/test path cannot rebase).
  4. `isr_depth_balanced_zero_inert` **(r2, S2 regression)** — `scheduler_on_context_switch(1)` with `isr_nesting_own() == 0` ⇒ no travel (`B->isr_depth_save` untouched, live stays 0): pins the nesting conjunct.
  5. `isr_depth_aa64_inert` **(r2, S1 regression)** — aarch64 leg: force a committed deferred switch (seq at `:318-339`) or call the seam with `apply_epilogue = 1` under `IrqGuard`, and assert `isr_nesting_own() == 0` before **and after** on every CPU. Other arches assert pass-through.
  6. `isr_depth_clamp_rejects_poison` — `B->isr_depth_save = 0xDDDDDDDDDDDDDDDD` (MemPool poison shape) ⇒ live == 1, `B->isr_depth_save == 0`, `g_depth_clamp` delta == 1, `g_depth_sat` delta == 0; and with a poison *live* value, `A->isr_depth_save == kIsrDepthParkedMax` with `g_depth_clamp` delta == 1 (one expected value per direction, never both in one leg).
  7. `isr_depth_snapshot_rewind` — mutate `t->isr_depth_save`, `snapshot_create/restore`, assert it rewinds with `context` while `irq_depth_save` still does not (documented asymmetry).
  8. `isr_depth_saturation_monotone` — x86_64/riscv64: force the underflow shape, assert `g_depth_sat` advances and the live counter never exceeds `kIsrDepthParkedMax` after a switch cycle; aarch64 pass-through.
- **`test_isolate.cpp` (QE):** reset `g_depth_sat` and `g_depth_clamp` beside `fpu_nm_depth_max` (`:995`); **do not** zero the live counter (restate `#514`/INV-NEST-1).
- **`test_per_cpu.cpp` (QE, optional):** extend `per_cpu_nesting_depth_live` with a post-switch-cycle bound assertion.
- **Existing classes (x86_64 debug):** `per_cpu`, `core_sched`, `scheduler_core`, `scheduler_preemption`, `ipc_core`, `selftest`, `smp_multicpu` (`-smp 2`), `core_sync` (park gate), `task_fpu`/`fpu` group (`test_fpu_inv.cpp:119` depth-relative bound), `exc_table` (err-mask/`%assign` audits, ISR epilogue). Rationale: the seam is on every switch, so scheduler/IPC aggregates are the regression surface; `smp_multicpu` covers the SMP wedge; `exc_table` covers the asm frame contract.
- **Cross-arch legs:** aarch64 and riscv64 `per_cpu`, `core_sched`, `ipc_core`, `selftest` (+ `arch_aarch64`/`arch_riscv64`/`arch_cross` — the riscv asm edit is arch-visible). rv64 acceptance signal: `g_depth_sat` stops advancing across the suite (it advanced on absorbed nested frames by construction); record before/after in the issue.
- **#678 evidence run (station, `ssh nexos-qe`, KVM):** `-cpu host` `smp_multicpu` ×6 (historical ~2/3 wedge) + `-cpu host,-tsc-deadline` ×2 control; on any wedge record `per_cpu[1].isr_nesting_depth` (≤ 2, non-wrapped) and `depth_sat`/`depth_clamp` (0/0). Re-apply the ring archived at `~/nexios-diag-archive/` and assert per-CPU depth monotonicity and `rebased == incoming->isr_depth_save` at every apply; revert the instrumentation after. This change does not claim to fix the AP timer wedge — it makes depth-based conclusions trustworthy and removes one gate-inversion mechanism; the run is evidence, not the gate.
- **History rows:** one `python3 tools/meson/test_history.py "auto:<class>" "<row>"` per class run (including abnormal terminations with `STATUS:`).

## SIL 3 / SAFETY RISKS
- **[S1] Publishing a depth the arch never decrements (r1 finding).** aarch64 delivers live `x0` = 1 at every committed apply; with `vectors.S` having no tail `dec`, `live := 1` would stick `isr_nesting_own() != 0` permanently (park deny, direct-switch refusal, gate skew). — Mitigation: **two independent barriers** — (a) step 10 `mov x0, xzr` (asm has no absent argument; stated in INV-DEPTH-6), (b) step 5 nesting conjunct (arch-neutral, and provably non-filtering per INV-DEPTH-7) — plus the `isr_depth_aa64_inert` test (the leg that would have caught this pre-merge).
- **[S1] Seam invoked with `apply_epilogue = 1` on a path that does not run the tail `dec`.** — Mitigation: three asm call sites, all on the post-`scheduler_validate_pending_switch` committed-apply path; one in-tree C++ caller (default 0); gate conjuncts `isr_nesting != 0` and `!interrupts_enabled()`.
- **[S1] Off-by-one in the rebase value.** — Mitigation: INV-DEPTH-2 derivation in the seam comment and the spec; `isr_depth_travel_save_load` pins the arithmetic; rv64 `g_depth_sat` is a live detector (a wrong value immediately reintroduces saturation noise).
- **[S1] TCB size overflow breaking boot allocation.** — Mitigation: compile `static_assert` on all three arches; reported margins (120 B x86_64/riscv64 — R3); `tsz=` measurement in the DEBUG boot line; zero-growth fallback named with its padding-hole proof; the forbidden cluster named.
- **[S2] A stray nonzero `apply_epilogue` from any future caller.** — Mitigation: the nesting conjunct makes a balanced-zero counter inert (`isr_depth_balanced_zero_inert`); INV-DEPTH-7 shows the conjunct cannot suppress legitimate travel.
- **[S2] Task-context depth no longer unconditionally 0, changing `isr_nesting_own()!=0` readers** (`irq_context_park_denied`, `in_syscall_trap_level`, `try_direct_switch`, rv64 TLS publish, `keyboard.cpp`, dump). — Analysis: a task resumed inside a trap now reads 1 where it previously read 0 — exactly what the same code reads when the task was never preempted, so the change restores consistency rather than inventing a state; the only new equality risk (`live == syscall_trap_nesting[cpu]` for a foreign task on the same CPU) is already rejected by the INV-NEST-3 owner+generation tag. Covered by `core_sync`, `scheduler_core`, `scheduler_preemption`; documented in steps 15-16.
- **[S2] Removing the asm reset while the seam rebase silently no-ops** (e.g. a later refactor drops `mov edi,1`). — Mitigation: `isr_depth_default_arg_inert` + `isr_depth_balanced_zero_inert` pin both gates; audit checklist requires both call sites to write the argument.
- **[S2] Hot-path cost of the guarded `dec`.** — Mitigation: `jns` (never taken) added to the existing `dec`; no extra load, no lock, no GPR save; comment forbids replacing it with a `cmp`+`dec` form.
- **[S2] `lock inc` on a shared evidence counter.** — Accepted: cold-only, SMP-safe; rv64's pre-existing non-atomic RMW is left untouched and recorded as a known S3 in the spec.
- **[S2] Snapshot growth (+8 B × 64 = 512 B).** — Mitigation: all snapshot offsets are `sizeof`-derived (`snapshot_task_fields_size()`, `test_isolate.cpp:179/244`); no literals.
- **[S3] Documentation drift** (INV-NEST-2, `drivers.md`, harness seam line, scheduler park line, aarch64 posture in the spec). — Mitigation: steps 15-16 in the same diff.
- **[S3] The halt path remains "unbalanced" by design** (a fault with no recovery leaves depth raised and the EOI unwritten). — Documented, not "fixed" (steps 8, 15).
- **[S3] Counter resets at test isolation could mask slow drift.** — Mitigation: each test asserts deltas within its own body; the station run reports absolute values.

## OPEN QUESTIONS
- None blocking. Two coordination notes: the QE lane owns every test-tree file (TEST STRATEGY is a stub spec handed over in the same cycle), and the station needs `~/.venv-meson/bin` first on PATH for the evidence run (recorded gotcha on #678).
