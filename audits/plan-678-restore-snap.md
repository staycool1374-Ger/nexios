# PLAN: #678 - AP (CPU1) `.restore` frame-integrity snapshot (TEMP-DIAG, `isr_common.restore`, x86_64)

> Docs taken into account: `docs/specs/threads.md`, `scheduler.md`, `sched-policy-srv.md`, `rms-rework.md`; `audits/deep-analysis-h2-ssdeadline-v0.3.9.md`; `prompts/STATE.md` #678.
> Retrieval: graphify queries on isr_common/.restore/per-CPU indexing and on the H2 ring idiom (used); shortest_path isr_stubs.asm->scheduler_debug.cpp = none (asm<->C++ is extern-only, the edge must be created); vault search 0 matches (vault indexes audits/ only), in-tree deep-analysis read instead.

## AFFECTED FILES
- `src/kernel/arch/x86_64/isr_stubs.asm` - TEMP-DIAG only, all blocks under one `%if NEX_TEMP678_ISR_SNAP` switch (0 = inert, still links):
  (a) depth-1/CPU1 entry frame-base store after the 15 GPR pushes (~l.154);
  (b) apply-path invalidation of that store (~l.354);
  (c) one `call scheduler_isr_restore_snap` + preserve block at the top of `.restore` (~l.508, before `pop rax`).
  No frame-layout, pop-order or `%assign` audit change.
- `src/kernel/debug/isr_snap_678.hpp` - **NEW** (delete on revert): switch comment, `RestoreSnap` struct, `IsrSnapFlag` bits, ring depth, `extern "C"` recorder decl, ring/dump decls.
- `src/kernel/task/scheduler_debug.cpp` - NEW section appended at end of TU (delete on revert): `namespace kernel::isr_snap` - `g_isr678_entry_rsp[]`, ring storage, `extern "C" scheduler_isr_restore_snap(...)`, invariant evaluator, `isr_snap_dump()`. All inside `#if defined(CONFIG_ARCH_X86_64)`; ring+dump inside `#if defined(CONFIG_DEBUG)`; recorder symbol always defined on x86 (asm refs it in release too), `[[maybe_unused]]` params + early `if (!g_snap_on) return;`.
- `src/kernel/task/scheduler_tick.cpp` - one bounded block at the lock-free `on_tick()` tail (after `tick_watchdog::note_tick()`, ~l.1304): BSP-only, CONFIG_DEBUG+x86, every 128th tick, one-shot AP-ISR-stall detector -> `isr_snap_dump(1, 8)`.
- No build-system edit (`src/meson.build` discovers `*.cpp`; asm via existing `nasm_gen`).

## INVARIANTS
Frame layout at `.restore` (FB = live RSP, pre-pop):
- FB+0..14 = saved GPRs in pop order (rax,rbx,rcx,rdx,rsi,rdi,rbp,r8..r15);
- FB+15 = vec, FB+16 = err, FB+17 = RIP, FB+18 = CS, FB+19 = RFLAGS, FB+20/(21) = user RSP/SS **only when CS.RPL==3** (CS-gate it).
Uniform-frame discipline keeps every vector identical (asm `%assign` audits l.50-124); `iretq` at l.531 is the single exit.

- **INV-SNAP-1 (read-only):** recorder never writes at/above FB; asm block only pushes below FB and `lea`s. Frame bit-identical before/after.
- **INV-SNAP-2 (no fault in the recorder):** reads clamped to (a) below FB's own 4 KiB page end and (b) below `kernel_stack_top` when the TCB is known; `rbp`-chain deref only when saved `rbp` in `[kernel_stack, kernel_stack_top-8)`; explicit slot bound + `Truncated` flag; no ENSURE/panic/assert.
- **INV-SNAP-3 (hot-path ban):** no serial, no lock, no allocation, no reschedule, no dmesg, no Timer re-arm; one bounded `.bss` write.
- **INV-SNAP-4 (single writer, IF=0):** per-CPU atomic index (H2-ring idiom), so no BSP/AP interference and no snapshot rewind (plain .bss, not MemPool/TCB/runq).
- **INV-SNAP-5 (CPU1 filter in asm before any call):** `cmp r11,1 / jne` with `r11=[gs:0x10]` (established l.168, preserved on all 11 inbound jumps) - BSP executes only the compare.
- **INV-PC2/INV-PC4:** no bare `[rel scheduler_*]`; new symbols indexed `[rax + r11*8]`; `[gs:0x10]/[gs:0x20]` sanctioned.
- **INV-SNAP-6 (exact invariants only; flag must read 0 healthy):** vec<=0xFF; err wide-clean; `vec<32 && !ISR_ERR(vec) => err==0` (vs `__isr_vectors_err_mask`); rip canonical; cs==0x08 => rip in [_text_start,_text_end), cs==0x1B => rip < HHDM; cs in {0x08,0x1B}; rflags bit1; user frame => ss==0x23 && frsp!=0; FB%8==0; depth>=1; FB in [kernel_stack,kernel_stack_top) or boot-stack; cpu==cpu_index(); **depth==1 && entry_rsp!=0 => FB==entry_rsp** (the direct one-slot-shift answer). IF=1 is NOT an invariant (recorded only).
- **INV-SNAP-7 (arbitrary RSP alignment at the call):** safe because kernel is `-mgeneral-regs-only` (same reason the four existing `call scheduler_diag_*` sites are legal).
- **INV-SNAP-8 (cold dump, never under the lock):** dump only from the on_tick lock-free tail or GDB; a dump under scheduler_lock_ would trip the #582 fail-closed panic.
- **Cross-arch:** x86_64-only; aarch64 vectors.S / riscv64 syscall_entry.S untouched -> documented arch-equivalence (build+link green, zero code touched).

## STEP-BY-STEP CHANGES
1. New `src/kernel/debug/isr_snap_678.hpp`: banner (TEMP-DIAG, revert checklist), `#define NEX_TEMP678_ISR_SNAP 1`, `kSnapDepth = 24` (per CPU), `kSnapViolationMask` (all flags except Truncated/UserFrame/Armed/RbpUsable), `enum class IsrSnapFlag : uint64_t { VecWide, ErrWide, NoerrErr, CsBad, RipNotCanonical, RipNotText, RipNotUser, RflagsBad, SsBad, RspNotInStack, RspMisaligned, DepthZero, RspDrift, CpuMismatch, CurBad, Truncated, UserFrame, Armed, RbpUsable }`, `extern "C" uint64_t g_isr678_entry_rsp[CONFIG_MAX_CPUS];`, `struct RestoreSnap { seq, tick, cpu, cpu_derived, depth, fb, entry_rsp, ks_base, ks_top, cur_id, vec, err, rip, cs, rflags, frsp, ss, gpr[15], rbp_next, arm_save_rsp_to, arm_next_id, arm_gen, flags }` (37 x 8 = 296 B), extern ring/idx/arm_count/first arrays, and decls of `scheduler_isr_restore_snap` + `isr_snap_dump`.
2. `scheduler_debug.cpp` recorder `scheduler_isr_restore_snap(fb, depth, cpu)`: early return when `!g_snap_on` (release = one call + one test per AP ISR exit); clamp `cpu %= CONFIG_MAX_CPUS`; resolve current TCB, ks_base/ks_top (else CurBad); double-clamped slot copy (aligned plain reads, no memcpy); vec/err/rip/cs/rflags/frsp/ss with CS gate; gpr[]; rbp_next only under the range gate; entry_rsp consume-once; arm_* from own-CPU SwSlots atomics; tick from Timer::ticks(); every INV-SNAP-6 predicate into flags; arm latch (first healthy 0xE0 snapshot), on violation `arm_count++` + retain first violator in `g_first[cpu]`; write ring slot field-by-field with `seq` stored LAST (RELEASE).
3. `scheduler_debug.cpp` dump `isr_snap_dump(cpu, max_entries)`: bounded `[678SNAP]` header + `[678SNAP-FIRST]` (full record incl. GPR line) + newest `max_entries` records; only Logger raw_write/print_hex/print_dec.
4. `isr_stubs.asm` entry-side store (after l.154): under `%if`, `cmp qword [gs:0x20],1 / jne done` (depth-1 only), `mov r11,[gs:0x10] / cmp r11,1 / jne done`, `lea rax,[rel g_isr678_entry_rsp] / mov [rax+r11*8], rsp`. rax/r11 dead there; no `%assign` edit.
5. `isr_stubs.asm` apply-path invalidation: right after the save_rsp_to clear (l.354), clear `g_isr678_entry_rsp[cpu]` (the epilogue will iretq onto the next task; entry base no longer describes FB). `.abort_switch` needs nothing.
6. `isr_stubs.asm` `.restore` snapshot: after the l.512 note, before `pop rax`: `cmp r11,1 / jne done`, then the byte-identical 9-register preserve block (l.216-234 pattern) with `lea rdi,[rsp+9*8]` (FB before the call pushes), `mov rsi,[gs:0x20]` (depth), `mov rdx,[gs:0x10]` (cpu), `call scheduler_isr_restore_snap`, pops.
7. `scheduler_tick.cpp` BSP trigger at the lock-free tail: every 128th BSP tick, sample `arch::per_cpu[1].irq_entry_tsc` (gs:0x28 heartbeat written on every AP ISR entry - the only per-CPU liveness signal; CpuContext::ticks is never incremented) + `per_cpu[1].isr_nesting_depth`; unchanged+nonzero heartbeat twice => one-shot `isr_snap_dump(1, 8)`.
8. Revert procedure: save the patch to /tmp before measuring (never committed); `git checkout -- <3 files> && rm isr_snap_678.hpp`; verify empty `git status`, `grep -rn "678_\|isr_snap\|TEMP678" src/` empty, one clean TCG run. Or flip `NEX_TEMP678_ISR_SNAP` to 0.

## TEST STRATEGY
- No new tests (diagnostic; dev lane doesn't own test files). Existing AP legs fail loudly via poll_until.
- Phase 0 KVM baseline (no diagnostic): 3 x smp_multicpu, assert ~2/3 fail with the 4-leg signature.
- Phase 1 KVM with diagnostic: 6 runs; expect failures still (>=4/6); read `[678SNAP*]`; acceptance = either `viol>=1` with an explanatory frame (e.g. RspDrift|VecWide|RipNotText|NoerrErr) or a **clean tail at the wedge** (equally decisive - moves the fault to the C++ chain / pre-.restore window).
- Phase 2 inertness on healthy boots: 2 TCG runs 22/22 with `viol==0` on both CPU slices, `armed==1` for CPU1, healthy entries (vec=0xE0, rip in .text, delta==0 at depth 1).
- Phase 3 regressions with diagnostic in tree: selftest, scheduler_core, ipc_core, core_sched; compare TIME to testhistory.
- Phase 4 other arches: build+link aarch64/riscv64 only.
- Phase 5 revert proof: empty git status + one TCG run.
- History rows per invocation via `test_history.py "auto:smp_multicpu" "<row>"`.

## SIL 3 / SAFETY RISKS
- **[S1] Frame read crossing an unmapped page** (a fault in the ISR exit would be worse than the bug). - Mitigation: INV-SNAP-2 double clamp, slot bound + Truncated, no read above slot 21.
- **[S1] rbp-chain deref faulting** (user/garbage rbp). - Mitigation: deref gated on rbp in [kernel_stack, ks_top-8); value otherwise recorded only.
- **[S1] Serial dump under scheduler_lock_ trips the #582 panic.** - Mitigation: INV-SNAP-8 (lock-free tail or GDB only, one-shot, <=8 entries).
- **[S2] Instrument masks the race** (documented H2 behaviour). - Mitigation: Phase 0 control; BSP = 2 extra instructions per ISR exit, 0 per tick; contingency: drop the entry-side store first, then reduce depth, then gate to vec==0xE0; never add more instrumentation to "fix" masking.
- **[S2] Release breakage** (asm call is unconditional, -Werror). - Mitigation: recorder always defined on x86, early `g_snap_on` return, ring/dump inside CONFIG_DEBUG; release gate only after revert.
- **[S2] Asm/ABI discipline regression.** - Mitigation: byte-identical preserve-block pattern, `lea`-only args, no mov chain over the frame, objdump check of .restore push/pop balance + unchanged add rsp,16/iretq.
- **[S3] [gs:0x10]-indexed store out of bounds if CPU id corrupt.** - Mitigation: `cmp r11,1` proves range.
- **[S3] TSC-deadline-specific vs real SMP defect.** - Mitigation: binary question; a clean tail is posted as decisive negative.
- **[S3] TEMP-DIAG leaking into a commit.** - Mitigation: never committed; revert checklist + grep proof + empty status.

## OPEN QUESTIONS
None blocking. Reuse the KVM invocation flags recorded on #678 (`-cpu host`, meson PATH `~/.venv-meson/bin`).
