.section .vectors, "ax"
.globl vectors
.globl exception_entry
.align 12

// AArch64 exception vector table (16 entries, each 0x80 apart)
// Entries 0-3:  Current EL with SP0
// Entries 4-7:  Current EL with SPx
// Entries 8-11: Lower EL using AArch64
// Entries 12-15: Lower EL using AArch32

vectors:
exception_entry:
    // Current EL with SP0
    .align 7
    b       el1_sync_unexpected  // Sync (EL1t — unused, any arrival is wrong)
    .align 7
    b       default_exception  // IRQ
    .align 7
    b       default_exception  // FIQ
    .align 7
    b       default_exception  // SError

    // Current EL with SPx (kernel runs in EL1h, so this is the active set)
    .align 7
    b       el1_sync_unexpected  // Sync (EL1 kernel fault — issue #214)
    .align 7
    b       el1_irq            // IRQ
    .align 7
    b       default_exception  // FIQ
    .align 7
    b       default_exception  // SError

    // Lower EL using AArch64
    .align 7
    b       el0_sync           // Sync (SVC from EL0 → syscall)
    .align 7
    b       el0_irq            // IRQ while at EL0
    .align 7
    b       default_exception  // FIQ
    .align 7
    b       default_exception  // SError

    // Lower EL using AArch32
    .align 7
    b       default_exception  // Sync
    .align 7
    b       default_exception  // IRQ
    .align 7
    b       default_exception  // FIQ
    .align 7
    b       default_exception  // SError

.data
.align 3
.globl g_debug_esr
g_debug_esr: .quad 0
.globl g_debug_far
g_debug_far: .quad 0
.globl g_debug_elr
g_debug_elr: .quad 0

.section .text
.type default_exception, @function
default_exception:
    stp     x0, x1, [sp, #-16]!
    mrs     x0, esr_el1
    adrp    x1, g_debug_esr
    str     x0, [x1, #:lo12:g_debug_esr]
    mrs     x0, far_el1
    adrp    x1, g_debug_far
    str     x0, [x1, #:lo12:g_debug_far]
    mrs     x0, elr_el1
    add     x0, x0, #4
    msr     elr_el1, x0
    ldp     x0, x1, [sp], #16
    eret

// EL1 sync unexpected-fault handler (issue #214, first-chance path issue
// #308).  Records ESR/FAR/ELR, then calls the C handler with (esr, far,
// elr, sp).  On non-recovery the handler halts; a nonzero return used to
// take the legacy ELR+=4 skip (now removed: silent continuation after a
// kernel fault is a correctness violation).  Any return here parks.
.type el1_sync_unexpected, @function
el1_sync_unexpected:
    stp     x0, x1, [sp, #-16]!
    stp     x2, x3, [sp, #-16]!
    str     x30, [sp, #-16]!
    mrs     x0, esr_el1
    adrp    x1, g_debug_esr
    str     x0, [x1, #:lo12:g_debug_esr]
    mrs     x1, far_el1
    adrp    x2, g_debug_far
    str     x1, [x2, #:lo12:g_debug_far]
    mrs     x2, elr_el1
    adrp    x3, g_debug_elr
    str     x2, [x3, #:lo12:g_debug_elr]
    // Marshal (esr, far, elr, sp) into x0-x3 for the C handler. The three
    // pushes above consumed 40 bytes, so the faulting SP is sp+40 (issue
    // #308: clobbers x3 only after x2/x3 were saved).
    mrs     x0, esr_el1
    mrs     x1, far_el1
    mrs     x2, elr_el1
    mov     x3, sp
    add     x3, x3, #40
    bl      aarch64_el1_unexpected_fault
    // x0 == 0: fault recovery applied (ELR_EL1 already redirected by the
    // C handler, issue #235) — restore and eret WITHOUT the legacy skip.
    cbz     x0, .Lel1_recovered
    // Non-recovery return (the C handler halts in production; this parks
    // the test seam): DAIF-set + wfi loop, never the ELR+=4 skip.
    msr     daifset, #2
1:
    wfi
    b       1b
.Lel1_recovered:
    ldr     x30, [sp], #16
    ldp     x2, x3, [sp], #16
    ldp     x0, x1, [sp], #16
    eret

// Save area layout (36 qwords = 288 bytes):
//   sp+0:    x0
//   sp+8:    x1
//   ...
//   sp+240:  x30
//   sp+248:  SP_EL0
//   sp+256:  ELR_EL1
//   sp+264:  SPSR_EL1
// (Macros precede all users: el0_sync, el0_irq, el1_irq — issue #236.)

.macro save_all
    sub     sp, sp, #288
    stp     x0, x1, [sp, #0]
    stp     x2, x3, [sp, #16]
    stp     x4, x5, [sp, #32]
    stp     x6, x7, [sp, #48]
    stp     x8, x9, [sp, #64]
    stp     x10, x11, [sp, #80]
    stp     x12, x13, [sp, #96]
    stp     x14, x15, [sp, #112]
    stp     x16, x17, [sp, #128]
    stp     x18, x19, [sp, #144]
    stp     x20, x21, [sp, #160]
    stp     x22, x23, [sp, #176]
    stp     x24, x25, [sp, #192]
    stp     x26, x27, [sp, #208]
    stp     x28, x29, [sp, #224]
    str     x30, [sp, #240]
    mrs     x5, sp_el0
    mrs     x6, elr_el1
    mrs     x7, spsr_el1
    stp     x5, x6, [sp, #248]
    str     x7, [sp, #264]
.endm

.macro restore_all
    ldp     x5, x6, [sp, #248]
    msr     sp_el0, x5
    msr     elr_el1, x6
    ldr     x7, [sp, #264]
    msr     spsr_el1, x7
    ldp     x1, x2, [sp, #8]
    ldp     x3, x4, [sp, #24]
    ldp     x5, x6, [sp, #40]
    ldp     x7, x8, [sp, #56]
    ldp     x9, x10, [sp, #72]
    ldp     x11, x12, [sp, #88]
    ldp     x13, x14, [sp, #104]
    ldp     x15, x16, [sp, #120]
    ldp     x17, x18, [sp, #136]
    ldp     x19, x20, [sp, #152]
    ldp     x21, x22, [sp, #168]
    ldp     x23, x24, [sp, #184]
    ldp     x25, x26, [sp, #200]
    ldp     x27, x28, [sp, #216]
    ldr     x29, [sp, #232]
    ldr     x30, [sp, #240]
    ldr     x0, [sp, #0]
    add     sp, sp, #288
.endm

// EL0 sync handler — SVC from userspace → syscall_entry
// NOTE: any lower-EL sync exception lands here, not just SVC.  Check ESR_EL1
// EC: 0x15 = SVC from AArch64 → syscall path; anything else is a user-task
// fault (data/page abort etc.) and must NOT be dispatched as a syscall
// (ereting to the faulting PC would loop forever).
//
// EL0 entry also MUST switch SP_EL1 to the current task's own kernel stack
// (the aarch64 analogue of x86 TSS.RSP0): otherwise every user task's
// exception frames land on the dispatcher's leftover stack and corrupt it
// across tasks.  scheduler_load_kstack_top is published by switch_to_task
// on every dispatch.
.type el0_sync, @function
el0_sync:
    // Stash user x0/x1 BEFORE any register is clobbered: the kstack load
    // below needs a scratch register and every GPR is user state at EL0.
    stp     x0, x1, [sp, #-16]!
    mov     x1, sp             // carry &stash (original x1 is in the stash)
    adrp    x0, scheduler_load_kstack_top
    ldr     x0, [x0, #:lo12:scheduler_load_kstack_top]
    // Issue #513: an invalid (zeroed) slot means no task published a
    // stack for this hart — save_all would push 288 B of kernel frame
    // onto the USER stack. Park instead; mirrors the rv64 .Ltrap_park
    // gate (an invalid slot is never a legitimate dispatch).
    cbz     x0, .Lel0_nostack
    mov     sp, x0             // switch to the task's own kernel stack
    ldp     x0, x1, [x1]       // fetch user x0/x1 from the old-stack stash
    stp     x0, x1, [sp, #-16]! // re-stash on the working stack
2:
    mrs     x0, esr_el1
    lsr     x0, x0, #26        // EC = ESR bits [31:26]
    cmp     x0, #0x15          // SVC from AArch64
    b.eq    1f
    ldp     x0, x1, [sp], #16
    // Issue #236: establish the full trap frame in the debug slot
    // (kstack_top - 288) before the C handler. The slot is both the
    // debugger-visible frame (debug_frame_slot) and the dispatch
    // restore source; without save_all it keeps stale content and the
    // C handler's own frames descend into it. Mirrors el0_irq/el1_irq
    // (same x0/x1-live contract); the SVC branch above stays ahead.
    save_all
    mov     x0, sp             // save_all frame base for the C handler
    bl      aarch64_el0_fault_handler
    // x0 == 0: recovered/resumed — the C handler redirected ELR in-frame
    // (recover_ip or guard-arm hook-true); restore the trap frame and eret
    // (mirrors el1_sync_unexpected .Lel1_recovered).  Nonzero: the handler
    // terminated the faulting task and armed a deferred switch (issue
    // #28) — apply it.  If no switch is armed (no current task, or a
    // debugger park which arms none) fall into a park loop: the fault
    // frame stays on the stack for the debugger (issue #236).
    cbz     x0, .Lel0_resume
    adrp    x0, scheduler_save_rsp_to
    ldr     x0, [x0, #:lo12:scheduler_save_rsp_to]
    cbz     x0, .Lel0_fault_park
    b       irq_context_switch_common
.Lel0_fault_park:
    b       .Lel0_fault_park
.Lel0_nostack:
    // No valid kstack slot: park IRQ-masked (DAIF) until reset.
    msr     daifset, #0xf
.Lel0_nostack_loop:
    wfi
    b       .Lel0_nostack_loop
.Lel0_resume:
    restore_all
    eret
1:
    ldp     x0, x1, [sp], #16  // restore syscall nr + arg0
    b       syscall_entry

// ---------------------------------------------------------------------------
// IRQ handlers — full register save/restore with preemptive context switch
// ---------------------------------------------------------------------------
// (save_all/restore_all macros live above el0_sync; all entries share them.)

.extern scheduler_save_rsp_to
.extern scheduler_load_rsp_from
.extern scheduler_validate_pending_switch_gen
.extern scheduler_switch_generation
.extern scheduler_abort_switch_fixup
.extern scheduler_load_cr3_from
.extern scheduler_load_tls_from // Issue #74: TLS base publish slot
.extern scheduler_on_context_switch
.extern aarch64_el0_fault_handler

.type el1_irq, @function
el1_irq:
    save_all
    bl      handle_gic_irq
    b       irq_context_switch_common

.type el0_irq, @function
el0_irq:
    // Land on the current task's own kernel stack (see el0_sync note).
    // Stash user x0/x1 first: the kstack load clobbers a GPR and every
    // GPR is user state at EL0 entry.
    stp     x0, x1, [sp, #-16]!
    mov     x1, sp             // carry &stash (original x1 is in the stash)
    adrp    x0, scheduler_load_kstack_top
    ldr     x0, [x0, #:lo12:scheduler_load_kstack_top]
    cbz     x0, 3f
    mov     sp, x0
    ldp     x0, x1, [x1]       // fetch user x0/x1 from the old-stack stash
    b       4f
3:  ldp     x0, x1, [sp], #16  // no switch: pop the stash in place
4:
    save_all
    bl      handle_gic_irq
    // fall through to irq_context_switch_common

// After handle_gic_irq, check for scheduler context switch
// Issue #522: this path performs the deferred-switch liveness + ownership
// re-check, mirroring the x86_64 isr_stubs and riscv64 syscall_entry
// epilogues — the arm can outlive its tick and the target can be
// removed/never-registered in between (resuming an unregistered task with
// DAIF masked stalled scheduler_idle silently).
// Issue #718: the generation re-check is now present here too (parity with
// x86_64/riscv64): capture the generation, pass it to the revalidating
// validator, and recheck gen + save_rsp_to + candidate RSP before loading.
.globl irq_context_switch_common
.type irq_context_switch_common, @function
irq_context_switch_common:
    adrp    x0, scheduler_save_rsp_to
    ldr     x0, [x0, #:lo12:scheduler_save_rsp_to]
    cbz     x0, .restore

    // Save current SP to *scheduler_save_rsp_to
    mov     x1, sp
    str     x1, [x0]

    // H2 apply-side liveness + ownership re-check.  C call with the trap
    // frame intact: every user GPR is in the save area (save_all ran
    // above); x0/x1 are scratch here (reloaded via adrp after the call)
    // and LR is dead (clobbered by the handle_gic_irq bl above; the
    // epilogue ends in eret, never ret).  SP stays 16-byte aligned.
    // Issue #718: capture the generation BEFORE the call (x19 is saved by
    // save_all and restored by restore_all; unused elsewhere here) and
    // pass it; the return is 0/1/2/3.
    dmb     ishld
    adrp    x19, scheduler_switch_generation
    ldr     x19, [x19, #:lo12:scheduler_switch_generation]
    mov     x0, x19
    bl      scheduler_validate_pending_switch_gen
    // Issue #582 INV-APPLY-1: the gate returns 2 (defer) when the
    // interrupted context holds scheduler_lock_.  Widen the branch so a
    // deferral takes .restore with the arm (and the force bit) pending.
    // Issue #718: return 3 (save/gen mismatch) is the same non-destructive
    // skip.  w0 holds the return; arm/slot registers are reloaded after.
    cmp     w0, #2
    b.eq    .restore
    cmp     w0, #3
    b.eq    .restore
    cbz     w0, .Lswitch_abort

    // Issue #718 INV-APPLY-4: post-validator rechecks - generation must
    // still be the captured one and the arm still published.
    dmb     ishld
    adrp    x1, scheduler_switch_generation
    ldr     x1, [x1, #:lo12:scheduler_switch_generation]
    cmp     x19, x1
    b.ne    .restore
    adrp    x1, scheduler_save_rsp_to
    ldr     x1, [x1, #:lo12:scheduler_save_rsp_to]
    cbz     x1, .restore

    // Load new SP from scheduler_load_rsp_from (zero candidate = fail-defer:
    // the RMS tick clear owns the arm within one tick).
    adrp    x1, scheduler_load_rsp_from
    ldr     x1, [x1, #:lo12:scheduler_load_rsp_from]
    cbz     x1, .restore
    mov     sp, x1

    // Reset scheduler_save_rsp_to to 0
    adrp    x2, scheduler_save_rsp_to
    str     xzr, [x2, #:lo12:scheduler_save_rsp_to]

    // Update current task (no caller-saved regs to protect — 
    // all user registers are in the save area on the stack)
    // INV-DEPTH-6 (#678): apply_epilogue MUST be 0 on this arch - there is
    // no entry inc and no .restore dec, so isr_nesting_depth is identically
    // 0 here (isr_nesting_own() reads the plain global).  x0 still holds
    // scheduler_validate_pending_switch_gen's return (1 on this committed
    // path), and asm has no concept of an absent argument - AAPCS
    // delivers whatever x0 holds.  Publishing a depth here would stick
    // isr_nesting_own() != 0 forever (park deny, direct-switch refusal).
    // x0 is dead: the interrupted value lives in the save area and
    // restore_all reloads it.
    mov     x0, xzr
    bl      scheduler_on_context_switch

    // Handle CR3 (page table) switch
    adrp    x3, scheduler_load_cr3_from
    ldr     x3, [x3, #:lo12:scheduler_load_cr3_from]
    cbz     x3, .tls_apply
    msr     ttbr0_el1, x3
    // Issue #524: TTBR1 follows the same root (ASID-stripped; TCR_EL1.A1==0
    // selects TTBR0's ASID, and read_ttbr1_el1() consumers expect a clean
    // physical root). Kernel-half VAs always translate via TTBR1, so a
    // per-task private kernel-half window (e.g. L0[320] PRIV_BASE) is
    // unreachable without this. x5 is scratch here (post-save_all; every
    // user GPR is in the frame and restore_all reloads them). Both writes
    // stay inside the dsb/tlbi/dsb window below; the shared isb at
    // .tls_apply pairs them.
    ubfx    x5, x3, #0, #48
    msr     ttbr1_el1, x5
    // A TTBR0 change with ASID=0 requires an invalidation of the stale
    // boot-context translations, otherwise stale identity-map entries are
    // reused for user VAs.
    dsb     sy
    tlbi    vmalle1
    dsb     sy
    adrp    x4, scheduler_load_cr3_from
    str     xzr, [x4, #:lo12:scheduler_load_cr3_from]
.tls_apply:
    // Issue #74: apply the published TLS base (TPIDR_EL0 only — TTBR1
    // follows the task root since issue #524). x3/x4 reuse is safe (all
    // user regs in the save area); the isb below is the SHARED join point
    // pairing the TTBR0+TTBR1 switch above and the TPIDR_EL0 write here.
    adrp    x3, scheduler_load_tls_from
    ldr     x3, [x3, #:lo12:scheduler_load_tls_from]
    cbz     x3, 8f
    msr     tpidr_el0, x3
    adrp    x4, scheduler_load_tls_from
    str     xzr, [x4, #:lo12:scheduler_load_tls_from]
8:  isb
    b       .restore

.Lswitch_abort:
    // The validator refused the arm (removed/unregistered target, foreign
    // RSP or bad target state) and on the BSP already invalidated the atoms
    // + undid the publish side effects.  Rebind arm-side redirects, then
    // resume the interrupted task (SP untouched - the new SP was never
    // loaded).  Issue #718: fixup-only, never clear here - on an AP the
    // validator's drop_arm early-returns by contract and the next AP RMS
    // tick owns the clear (same caveat as the C drop path).
    bl      scheduler_abort_switch_fixup
    b       .restore

.restore:
    restore_all
    eret
