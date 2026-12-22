; NexIOS RTOS — Development Roadmap / Kernel Core
; Copyright (C) 2026 Arnold Hasshold
;
; This program is free software: you can redistribute it and/or modify
; it under the terms of the GNU General Public License as published by
; the Free Software Foundation, either version 3 of the License, or
; (at your option) any later version.
;
; This program is distributed in the hope that it will be useful,
; but WITHOUT ANY WARRANTY; without even the implied warranty of
; MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
; GNU General Public License for more details.
;
; You should have received a copy of the GNU General Public License
; along with this program.  If not, see <https://www.gnu.org/licenses/>.

; Issue #735: depth-2 apply vector allowlist from the single source
; src/kernel/arch/apply_gate_vectors.def (generated include).
%include "apply_gate_vectors_x86.inc"
%ifndef APPLY_GATE_X86_APIC_TIMER
%error "apply_gate_vectors_x86.inc missing or empty (#735)"
%endif

extern handle_interrupt_c
; Issue #25 C1: switch atoms are per-CPU arrays.  This file indexes them
; by the owning CPU (r11 = [gs:0x10], set once at epilogue entry) because
; RIP-relative addressing cannot take an index register:
;   lea rax, [rel scheduler_save_rsp_to] + mov rax, [rax + r11*8].
; BARE [rel scheduler_*] (except read-only kernel_cr3) is forbidden
; (INV-PC4, enforced by tools/validate_style.py).
extern scheduler_save_rsp_to
extern scheduler_load_rsp_from
; Issue #25 (Phase A): isr_nesting_depth / irq_entry_tsc live in per_cpu[0]
; (linker aliases in linker_x86_64.ld); isr_common below uses gs:0x20 /
; gs:0x28 for them, never [rel] (INV-PC2).
; #678: gs:0x20 is no longer force-written to a constant.  It travels per
; task through scheduler_on_context_switch (INV-DEPTH-2/3/5) and its only
; asm mutations are the entry inc and the saturating exit dec below.
; A fault with no recovery (first_chance_halt) never returns and leaves
; the depth raised on purpose - a halted CPU is not an accounting
; violation.
extern scheduler_load_cr3_from
extern scheduler_load_tls_from ; Issue #74: TLS base publish slot
extern scheduler_load_kstack_base
extern scheduler_load_kstack_top
extern scheduler_switch_generation
extern scheduler_kernel_cr3
extern scheduler_next_task_id
extern scheduler_on_context_switch
extern scheduler_validate_pending_switch_gen
extern scheduler_record_skip
extern scheduler_abort_switch_clear_arm
extern scheduler_abort_switch_fixup
extern scheduler_diag_pre_save
extern scheduler_diag_depth_skip
extern scheduler_diag_rsp_abort
extern g_depth_sat

; Uniform-frame discipline (exception-table-audit.md §3.2): every vector
; reaches isr_common with an 8-byte vector + 8-byte error slot at [rsp]/[rsp+8].
; NOERR vectors push a synthetic 0 so the frame is byte-identical to ERR
; vectors (which get the CPU-pushed error code).  The %assign audits below
; pin each macro's push depth: if the two classes ever diverge, the build
; fails instead of silently producing a misaligned iretq frame.
%assign isr_frame_bytes_noerr 0
%assign isr_frame_bytes_err 0
%assign isr_noerr_count 0
%assign isr_err_count 0
%assign isr_err_mask_0_31 0

%macro ISR_NOERR 1
global isr_%1
isr_%1:
    push 0
    push %1
    jmp isr_common
%assign isr_frame_bytes_noerr isr_frame_bytes_noerr + 16
%assign isr_noerr_count isr_noerr_count + 1
%endmacro

%macro ISR_ERR 1
global isr_%1
isr_%1:
    push %1
    jmp isr_common
%assign isr_frame_bytes_err isr_frame_bytes_err + 8
%assign isr_err_count isr_err_count + 1
%assign isr_err_mask_0_31 isr_err_mask_0_31 | (1 << %1)
%endmacro

ISR_NOERR  0
ISR_NOERR  1
ISR_NOERR  2
ISR_NOERR  3
ISR_NOERR  4
ISR_NOERR  5
ISR_NOERR  6
ISR_NOERR  7
ISR_ERR    8
ISR_NOERR  9
ISR_ERR   10
ISR_ERR   11
ISR_ERR   12
ISR_ERR   13
ISR_ERR   14
ISR_NOERR 15
ISR_NOERR 16
ISR_ERR   17
ISR_NOERR 18
ISR_NOERR 19
ISR_NOERR 20
ISR_ERR   21
ISR_NOERR 22
ISR_NOERR 23
ISR_NOERR 24
ISR_NOERR 25
ISR_NOERR 26
ISR_NOERR 27
ISR_ERR   28
ISR_NOERR 29
ISR_ERR   30
ISR_NOERR 31

%assign i 32
%rep 224
ISR_NOERR i
%assign i i+1
%endrep

; Assemble-time frame audit (exception-table-audit.md §3.1): both classes must
; yield an identical 16-byte stub frame (NOERR = synthetic 0 + vec, ERR =
; 8-byte CPU error code + vec).  Pins each macro's push depth so a future edit
; that breaks uniformity fails the build.
%if isr_frame_bytes_noerr != isr_noerr_count * 16
%error "ISR_NOERR stub frame changed — uniform-frame invariant violated"
%endif
%if isr_frame_bytes_err != isr_err_count * 8
%error "ISR_ERR stub frame changed — uniform-frame invariant violated"
%endif

section .text
isr_common:
    inc qword [gs:0x20]

    ; Capture TSC at ISR entry — rdtsc clobbers RAX and RDX
    push rax
    push rdx
    rdtsc
    shl rdx, 32
    or  rax, rdx
    mov [gs:0x28], rax
    pop rdx
    pop rax

    push r15
    push r14
    push r13
    push r12
    push r11
    push r10
    push r9
    push r8
    push rbp
    push rdi
    push rsi
    push rdx
    push rcx
    push rbx
    push rax

    mov rdi, [rsp + 15*8]
    mov rsi, [rsp + 16*8]
    mov rdx, [rsp + 17*8]
    mov rcx, rsp
    mov r8, [gs:0x28]

    call handle_interrupt_c

    cli
    ; Own CPU index for the per-CPU switch atoms below (r11 is popped from
    ; the ISR frame by .restore, so clobbering it here is safe; every call
    ; block in this epilogue preserves it via push/pop).
    mov r11, [gs:0x10]
    ; Issue #25 C1 nested-apply guard: only the outermost ISR epilogue
    ; (depth 1) or a nested TIMER tick (depth 2, SYSCALL+timer preemption)
    ; may apply a pending deferred switch.  A nested non-timer ISR (e.g.
    ; the SCHED IPI landing inside a tick) must NOT apply: it would park
    ; the outer ISR's C++ frames mid-execution, and
    ; rate_monotonic_schedule holds scheduler_lock_ there — the parked
    ; guard never releases (observed: BSP spins in add_task forever while
    ; the AP idles).  The arm is left set (NOT cleared here); the outer
    ; epilogue applies it microseconds later.  Vector lives at
    ; [rsp+15*8] (same layout the entry block loads rdi/rsi/rdx from).
    ; #678: the depth read here is now per-task-travelling and monotonically
    ; maintained (the force-1 reset that desynchronized it is gone), so a
    ; nested apply no longer nets "depth := 0".
    cmp qword [gs:0x20], 1
    jbe .apply_allowed
    cmp qword [gs:0x20], 3
    jae .restore_tss_fix
    mov rax, [rsp + 15*8]
    cmp rax, APPLY_GATE_X86_LEGACY_PIT
    je .apply_allowed
    ; Issue #26: APIC timer vector moved 64 -> 0xE0 (INV-TPR5).  A nested
    ; tick MUST apply here: a task blocked in a syscall hlt-loop publishes
    ; its voluntary arm and only a depth-1 epilogue could otherwise apply
    ; it — the hlt-loop never reaches one, so without this the arm strands
    ; (RMS sees the pending arm and returns early every tick: total stall).
    ; §1 freeze (issue #67): 0xE0 is THE scheduler tick (64 ordinary
    ; since #26); nested-timer apply rule unchanged.
    cmp rax, APPLY_GATE_X86_APIC_TIMER
    je .apply_allowed
    ; M3 (F3/Q3): self-triggered apply (SCHED_APPLY_VECTOR 0xE1) takes
    ; the same depth-2 nested-apply path.  Unregistered C++ handler by
    ; design (the vector exists only to take the trap); the apply gate
    ; below validates the pending arm, so a stray 0xE1 is a no-op.
    cmp rax, APPLY_GATE_X86_SCHED_APPLY
    jne .restore_tss_fix
.apply_allowed:
    lea rax, [rel scheduler_save_rsp_to]
    mov rax, [rax + r11*8]
    test rax, rax
    jz .restore_tss_fix

    ; Apply gate (see nested-apply guard above): the outermost epilogue
    ; (depth 1) and nested timer ticks (depth 2, SYSCALL+timer) arrive here.
    ; Deeper nesting (≥ 3) cannot reach this point (redirected to .restore
    ; by the guard); the H2 depth-skip audit below is retained as
    ; defense-in-depth.
    cmp qword [gs:0x20], 2
    jbe .depth_ok
    ; H2 depth-skip audit (cold: fires only when a pending apply is skipped due
    ; to excessive ISR nesting).  Preserve every GPR .restore pops.
    push rax
    push rcx
    push rdx
    push rsi
    push rdi
    push r8
    push r9
    push r10
    push r11
    call scheduler_diag_depth_skip
    pop r11
    pop r10
    pop r9
    pop r8
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rax
    jmp .restore_tss_fix
.depth_ok:

    ; Generation-lock: capture the generation that published this deferred-switch
    ; pair (load_rsp_from / load_cr3_from).  RCX is preserved across the
    ; diagnostic call below (the push/pop block includes RCX).
    lea rax, [rel scheduler_switch_generation]
    mov rcx, [rax + r11*8]

    ; Diagnostic: check RSP before saving (preserve caller-saved regs)
    push rax
    push rcx
    push rdx
    push rsi
    push rdi
    push r8
    push r9
    push r10
    push r11
    call scheduler_diag_pre_save
    pop r11
    pop r10
    pop r9
    pop r8
    pop rsi
    pop rdi
    pop rdx
    pop rcx
    pop rax

    ; Verify the deferred switch is still the one we captured.  If the
    ; generation advanced, a concurrent publisher superseded/partially
    ; overwrote this pair — applying it would use a half-written RSP/CR3 pair
    ; (the H2 race).  Skip the apply and leave the atoms untouched: a
    ; superseding publisher's own arm is in place, and a stale arm is ignored
    ; by the next ISR's fresh generation check.
    lea rax, [rel scheduler_switch_generation]
    cmp rcx, [rax + r11*8]
    je .gen_ok
    ; H2 ring: record the generation-skip (captured vs current) before
    ; abandoning the apply.  Cold path.  Preserve every GPR that .restore pops.
    push rax
    push rcx
    push rdx
    push rsi
    push rdi
    push r8
    push r9
    push r10
    push r11
    mov rdi, rcx
    lea rax, [rel scheduler_switch_generation]
    mov rsi, [rax + r11*8]
    call scheduler_record_skip
    pop r11
    pop r10
    pop r9
    pop r8
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rax
    jmp .restore_tss_fix
.gen_ok:
    lea rax, [rel scheduler_save_rsp_to]
    mov rax, [rax + r11*8]
    test rax, rax
    jz .restore_tss_fix

    mov [rax], rsp
    ; Hold the old RSP for the apply-side abort (RBX is restored by the
    ; .restore pops below, so clobbering it here is safe).
    mov rbx, rsp

    ; Apply-side liveness + ownership re-check (H2, IF=0): the arm side
    ; validated the target's frame at publish time, but the arm can survive
    ; past its ISR (nested-ISR depth guard / generation-skip) and the target
    ; task can be terminated + freed in between (IF=1) or the published RSP can
    ; drift from its CURRENT kernel stack (snapshot restore / free+reuse).
    ; Verify the target still exists (id_table_) AND the published RSP lies
    ; within its live kernel stack (or the harness boot stack) BEFORE loading
    ; it — otherwise the iretq would resume on freed/foreign memory (the [H2W]
    ; orphan displacement).  Runs with IF=0, so no task-context removal can
    ; interleave.  RAX is the C return value (1=apply, 0=abort) and is NOT in
    ; the preserve set; the original RAX sits deeper in the ISR frame.  RBX is
    ; callee-saved and still holds the abort RSP.
    push rcx
    push rdx
    push rsi
    push rdi
    push r8
    push r9
    push r10
    push r11
    ; Issue #718 INV-APPLY-4: pass the generation captured above (rcx) to
    ; the revalidating validator; the pops below preserve rcx for the
    ; post-validator rechecks.
    mov rdi, rcx
    call scheduler_validate_pending_switch_gen
    pop r11
    pop r10
    pop r9
    pop r8
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    ; Issue #582 INV-APPLY-1: the gate returns 2 (defer) when the
    ; interrupted context holds scheduler_lock_.  A bare test-then-jump
    ; would mis-apply a deferral; widen the branch so a deferral returns
    ; to .restore with the arm (and the force bit) left pending.
    ; .restore never clears scheduler_save_rsp_to.  rax holds the return;
    ; rbx still holds the abort RSP; r11 (per-CPU index) survives.
    ; Issue #718 return ABI: 2 = defer, 3 = non-destructive skip, 0 = abort,
    ; 1 = apply.  Only 1 continues; 2/3 return to .restore leaving the arm
    ; untouched (never clear here).
    cmp eax, 2
    je .restore
    cmp eax, 3
    je .restore
    test rax, rax
    jz .abort_switch
    ; Issue #718: post-validator rechecks - the generation must still be
    ; the captured one and the arm must still be published before any RSP
    ; load.  Failures are non-destructive (the RMS tick clear owns the arm).
    lea rax, [rel scheduler_switch_generation]
    cmp rcx, [rax + r11*8]
    jne .restore
    lea rax, [rel scheduler_save_rsp_to]
    mov rax, [rax + r11*8]
    test rax, rax
    jz .restore

    ; Issue #718: validate the candidate RSP BEFORE loading it.  A zero
    ; candidate is a fail-defer (the RMS tick clear owns the arm within
    ; one tick); an out-of-range candidate takes the safe abort below.
    lea rax, [rel scheduler_load_kstack_base]
    mov rcx, [rax + r11*8]
    lea rax, [rel scheduler_load_kstack_top]
    mov rdx, [rax + r11*8]
    lea rax, [rel scheduler_load_rsp_from]
    mov rsi, [rax + r11*8]
    test rsi, rsi
    jz .restore
    cmp rsi, rcx
    jb .h2_rsp_abort
    cmp rsi, rdx
    jae .h2_rsp_abort
    mov qword [rax + r11*8], 0
    mov rsp, rsi
    lea rax, [rel scheduler_save_rsp_to]
    mov qword [rax + r11*8], 0

    ; Apply-side RSP-owner check (H2): the deferred switch must resume the
    ; dispatched task ON ITS OWN kernel stack (harness boot stack included via
    ; the shared harness-aware bounds publisher).
    jmp .rsp_owner_ok
.h2_rsp_abort:
    ; H2 asm RSP-owner abort audit (cold): dump the rejected RSP and the kstack
    ; range so we can confirm whether the freeze is this silent abort.  RBX
    ; still holds the original RSP.  Issue #718: restore RSP FIRST - never push
    ; diagnostics onto a rejected stack.  Preserve every GPR .restore pops.
    mov rsp, rbx
    push rax
    push rcx
    push rdx
    push rsi
    push rdi
    push r8
    push r9
    push r10
    push r11
    call scheduler_diag_rsp_abort
    pop r11
    pop r10
    pop r9
    pop r8
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rax
    jmp .abort_arm
.rsp_owner_ok:

    ; Context switch complete — update current_index_ to the next task
    push rax
    push rcx
    push rdx
    push rdi
    push rsi
    push r8
    push r9
    push r10
    push r11
    ; #678 (INV-DEPTH-6): 1 = committed apply; the seam rebases the depth to
    ; the incoming task's parked value and .restore below performs exactly
    ; one dec.  rdi was pushed above, so the interrupted value is intact in
    ; the frame; writing it AFTER the pushes (never before, never after the
    ; call) is the only correct point.
    mov edi, 1
    call scheduler_on_context_switch
    pop r11
    pop r10
    pop r9
    pop r8
    pop rsi
    pop rdi
    pop rdx
    pop rcx
    pop rax

    ; Load the next task's CR3.  If no CR3 was published for this switch
    ; (kernel/harness context) or it was consumed, fall back to the static
    ; kernel PML4 so the harness can never resume on a stale user CR3 from a
    ; previous task (the H2 freeze path).
    ; Issue #156: RAX carries pml4_phys | pcid (low 12 bits) when PCID is
    ; active — mov cr3 preserves the tag (no full flush); raw phys (PCID 0)
    ; keeps today's flush semantics.  No instruction change needed.
    ; Issue #564: the fallback below is kernel-root-only by construction
    ; (scheduler_kernel_cr3 is set from the kernel PML4); it must never
    ; publish a user root — user switches always carry a published tag.
    lea rax, [rel scheduler_load_cr3_from]
    mov rax, [rax + r11*8]
    test rax, rax
    jnz .load_cr3
    mov rax, [rel scheduler_kernel_cr3]
    test rax, rax
    jz .restore
.load_cr3:
    mov cr3, rax
    lea rax, [rel scheduler_load_cr3_from]
    mov qword [rax + r11*8], 0
    ; Issue #74: apply the published TLS base (FS_BASE only — per-CPU GS
    ; routing is untouched). Consume unconditionally; WRMSR only if nonzero.
    ; rax/rcx/rdx are scratch-safe (.restore pops all GPRs below); r11 is
    ; the read-only CPU index; no calls.
    lea rax, [rel scheduler_load_tls_from]
    mov rax, [rax + r11*8]
    test rax, rax
    jz .tls_done
    mov rcx, rax
    lea rax, [rel scheduler_load_tls_from]
    mov qword [rax + r11*8], 0
    mov rdx, rcx
    shr rdx, 32
    mov eax, ecx
    mov ecx, 0xC0000100 ; MSR_FS_BASE
    wrmsr
    jmp .restore
.tls_done:
    lea rax, [rel scheduler_load_tls_from]
    mov qword [rax + r11*8], 0
    jmp .restore

.abort_arm:
    ; Issue #718 INV-APPLY-4: full state-symmetry drop of the arm.  The C
    ; helper captures the armed target id + preempted current, clears via the
    ; single helper (save-first, generation last) and restores the preempted
    ; current (dequeue + READY->RUNNING) plus a both-flag-guarded target
    ; re-enqueue.  Runs with IF=0 and no scheduler lock held.  Preserve every
    ; GPR .restore pops below.
    mov rsp, rbx
    push rax
    push rcx
    push rdx
    push rsi
    push rdi
    push r8
    push r9
    push r10
    push r11
    push rbx
    call scheduler_abort_switch_clear_arm
    pop rbx
    pop r11
    pop r10
    pop r9
    pop r8
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rax

.abort_switch:
    ; The deferred switch was refused (stale/foreign pair or bad target
    ; state - H2).  Restore the original RSP and iretq back to the current
    ; task.  RBX still holds the original RSP.  Issue #718: the atoms are
    ; NOT cleared here - the validator's drop_arm (BSP) or the next AP RMS
    ; tick owns the arm (AP drop early-returns by contract).
    mov rsp, rbx

    ; Rebind TSS.RSP0 to the continuing task's kernel stack: the arm side may
    ; have set it to the aborted next-task's stack (user-task dispatch).  A
    ; subsequent ring-3→ring-0 transition would otherwise push its iretq frame
    ; onto a freed/foreign stack.  Preserve every GPR that .restore pops below
    ; (including RBX) across the call — RSP already points at the ISR frame.
    push rax
    push rcx
    push rdx
    push rsi
    push rdi
    push r8
    push r9
    push r10
    push r11
    push rbx
    call scheduler_abort_switch_fixup
    pop rbx
    pop r11
    pop r10
    pop r9
    pop r8
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rax

.restore_tss_fix:
    ; Issue #730: pre-validator skip paths (depth guard, nested non-apply
    ; vector, generation/save skip) return to the still-running task; arm
    ; publication may have pointed TSS.RSP0 at the prospective target, so
    ; rebind it to current_task() before iretq (CPU0-gated helper).
    push rax
    push rcx
    push rdx
    push rsi
    push rdi
    push r8
    push r9
    push r10
    push r11
    call scheduler_abort_switch_fixup
    pop r11
    pop r10
    pop r9
    pop r8
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rax
.restore:
    ; NOTE: do NOT clear scheduler_save_rsp_to here.  If we reach .restore via
    ; jne .restore (nested ISR, depth != 1), the outer ISR's pending context
    ; switch must be preserved.  The successful switch path at line 117 already
    ; clears it, so any other path must leave it for an outer ISR epilogue.
    pop rax
    pop rbx
    pop rcx
    pop rdx
    pop rsi
    pop rdi
    pop rbp
    pop r8
    pop r9
    pop r10
    pop r11
    pop r12
    pop r13
    pop r14
    pop r15

    add rsp, 16
    ; #678 (INV-DEPTH-4): saturating exit decrement.  A bare dec wraps to
    ; UINT64_MAX on underflow, after which the nested-apply gates above
    ; (cmp 3/jae always taken, cmp 1/jbe never) invert PERMANENTLY.  Cold
    ; path (drift only); dec sets SF and jns tests it, so this adds only a
    ; never-taken branch to the existing dec - no extra load.  Do NOT
    ; rewrite as cmp+dec (adds a load to the hottest line).  RFLAGS clobber
    ; is free: iretq reloads it from the frame.  [rel g_depth_sat] is a
    ; single global evidence counter, not a per-CPU switch atom (INV-PC4
    ; does not apply).
    dec qword [gs:0x20]
    jns .depth_done
    inc qword [gs:0x20]
    lock inc qword [rel g_depth_sat]
.depth_done:
    iretq

global __isr_vector
__isr_vector:
%assign i 0
%rep 256
    dq isr_%+i
%assign i i+1
%endrep

; Bitmask of the 0-31 vectors declared ISR_ERR (CPU-pushed error code).
; Consumed by the exc_table test class (err_macro_consistency) so a future
; misclassification of any vector is caught as a test failure.
section .rodata
global __isr_vectors_err_mask
__isr_vectors_err_mask:
    dq isr_err_mask_0_31
