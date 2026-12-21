# PLAN RE-AUDIT #718 (r2) — save-side owner validation at apply
Artifact: `audits/plan-718-save-owner.md` (r2) | Branch: `fix/722-scheduler-discipline` | UTC: 20261219T140435Z

## FINDINGS
- [S1] plan:83-86 (x86 seam snippet) / isr_stubs.asm:316,373-398 — `call scheduler_save_target_for` clobbers caller-saved r11, the live per-CPU index used by every post-save recheck (:373 gen, :383-388 RSP pair, :397-398 arm clear). The plan keeps "every recheck after the save unchanged", so r11 must survive the call; an `extern "C"` C seam does not preserve it. As written, the seam reads/clears the WRONG CPU slot — a new correctness defect. Must push/pop r11 around the call or carry the slot in a callee-saved register.
- [S2] plan:72-78 — "No arm (base==0||top==0||save_rsp_to==nullptr) -> return save_rsp_to unchanged" is unsound on weak arches. Publisher does base/top relaxed -> release fence -> save_rsp_to release (plan:59-61); an ACQUIRE load of base/top has no release store to pair with. If base/top read 0 while save_rsp_to is non-null, the seam does NO owner check — the exact I3 save it claims to close. Must ACQUIRE-load save_rsp_to FIRST, then read base/top, and fail closed (discard) when an arm is published but bounds are 0; never passthrough on zero bounds.
- [S2] plan:110-111,122 (and x86-only snippet :83-86) — no arch-specific seam-call sequence is given for aarch64 vectors.S:304-310 or riscv64 syscall_entry.S:314-318. `bl`/`call` clobber caller-saved regs live across the save: aarch64 x1 (SP) must be reloaded after the call; riscv64 t1/t2/t3 (index, per-CPU offset, captured generation) must be preserved. The "arch-neutral C seam" claim does not address register preservation; same failure class as the r11 S1.
- [S2] plan:144-147 — "the exiting/non-resuming context is the only loser" is false. scheduler_switch.cpp:602-615 deliberately saves the live RSP of the harness even when orphan-displaced onto a non-boot/non-TCB page (:622), and :539-544 drift-corrects `current` to the physical stack owner. With base/top = save_target TCB kernel_stack, those legitimate saves fall outside [base,top) and are redirected to the discard word. The plan must enumerate each owner-resolution case (boot stack, drift peer TCB, orphan page) and the exact bound published for it, or justify the redirect.
- [S3] plan:109,117-123 — `SchedPerCpuPod` is defined in scheduler.hpp:61, not scheduler_snapshot.cpp; the two atoms must be added to the struct in scheduler.hpp (file listed, site unstated). Also update the clear-helper store-order doc (scheduler_switch_internal.hpp:45-60) and declare the seam symbol in each arch asm.

## CHECKS SUMMARY
1. Seam placement: exactly one live-SP save per arch — x86 isr_stubs.asm:316, aarch64 vectors.S:310 (irq_context_switch_common, reached from EL0-fault :236 / syscall :82 / IRQ), riscv64 syscall_entry.S:318; other refs are loads/tests/clears. All three targeted; placement before the save. SATISFIED structurally (call itself broken: S1/S2).
2. Publish/clear/pod: base/top + release fence before save_rsp_to and clear before gen bump specified correctly (scheduler_switch.cpp:121-143, :1029-1032, :1213-1228). Pod capture/restore claimed but struct site unstated (S3). PARTIAL.
3. live_rsp bound soundness: kernel/user/harness-boot-stack covered in principle; weak-arch passthrough hole (S2) and orphan/owner-resolution redirect (S2). NOT SATISFIED.
4. Discard word: s_discard_rsp[CONFIG_MAX_CPUS] exists (scheduler_switch.cpp:71), per-hart reuse sound, no nested use added. SATISFIED.
5. H2 tag home: H2_EV_SKIP=3, tags 0x101-104, H2_REC macro in global_state.hpp:67-83; 0x105 free; reuse H2_EV_SKIP correct. SATISFIED.
6. Cross-arch parity/tests: all three arch files listed; QE stubs on 3 arches with byte-unchanged context assertions adequate. Call-sequence and pod details incomplete (S1/S2/S3).

## REQUIRED PLAN CHANGES
- Specify an x86 seam call that preserves r11 (push/pop or callee-saved) and equivalent aarch64/riscv64 sequences preserving x1 / t1-t3 and reloading the target pointer before the store.
- Reorder the seam: ACQUIRE save_rsp_to first, read bounds after, fail closed (discard) when an arm is published with zero bounds; remove the zero-bounds passthrough.
- Enumerate owner-resolution cases (boot stack, drift-corrected peer TCB, orphan-displaced harness) with the published bound for each; prove no legitimate save is redirected.
- Add both atoms to SchedPerCpuPod in scheduler.hpp; update scheduler_switch_internal.hpp clear-order doc and the arch asm seam declarations.

DECISION: REJECTED
