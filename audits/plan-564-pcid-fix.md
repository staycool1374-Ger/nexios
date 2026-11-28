# PLAN-564-PCID-FIX: enforce the live-CR3 tag invariant (tagged root retarget + tag-preserving flush fallback)

**Issue:** #564 (convicted: live CR3 loses the dispatched task's PCID tag; first validating syscall trips TRAP_OWNER → first_chance_halt). **Phase:** plan only — NO code, test, worktree changes.
**Branch:** `main`. **Status:** DRAFT — pending plan audit.

## Conviction summary (hunt evidence, all KVM origin/main unless noted)

- proc_elf stalls deterministically after test 115 (loader completed, task 10 dispatched RUNNING, silence; no test-116 S: line; TCG 147/147 green; 4 station runs same spot).
- Wedged guest: `crash_halt <- first_chance_halt`, IF=0 (MI-interrupt census; GDB breakpoints proven dead — see below).
- FIRST_CHANCE record (COM1 only): TRAP_OWNER, vec=0x2c=BRK(44), site=SYSCALL(4), expected=task 10, frame_owner=task 10, trapped=NULL, live=(0x6f40000,pcid 0).
- Task 10: pt=0x6f40000, pcid=61, RUNNING, kstack [0xab000,0xbb000) contains frame. ExecTicks=3 (ran user code).
- Reading: live root lost task 10's PCID tag (61→0) after dispatch; first validating entry trips the (correct) validator. #597 excluded (pc=0≠0xa, sp valid, syscall-entry not waitpid-wake).
- GDB note: Mac AND station hw/sw breakpoints never trap (stub ACKs Z1/OK, hit count 0; guests run to completion; GDB 17.2/18.1 × QEMU 11.0.1/11.1.3). Surveillance path for the fix gate: MI-interrupt + reads (proven), or post-boot sw breakpoints if delivery is ever restored.

## Fix shape (planner-recommended: (ii)-led + bounded (i); (iii) as observability only)

- **(ii) primary:** eliminate phys-only CR3 writes on every path reachable with a live user root.
- **(i) bounded companion:** the x86 full-flush fallback needs `write_cr3(cr3 & ~0xFFF)`; restore the tag immediately after inside a local IRQ-off window (3 instructions, no lock/log/alloc): capture tag → strip → restore tag if nonzero; add `TlbFlushStats::tag_restored`.
- **(iii) rejected standalone** (would codify untagged dispatch → silent cross-context aliasing); adopted as WARN+latch observability only.

## Changes

1. `arch/x86_64/hal/page_table_impl.{hpp[,cpp]}`: add tag-capturing reload helper; route `tlb_flush_all()`, `tlb_purge_context()` fallback, `tlb_purge_all()` fallback through it (+ `tag_restored` counter).
2. `arch/x86_64/hal/io_impl.hpp` (+ aa64/rv64 twins): `switch_address_space(root_phys, context_id)` composing `context_id_tag(root, id)`; aa64 TTBR1 = phys-masked, TTBR0 tagged; rv64 SATP tagged; `write_cr3` contracts untouched + "never for a live user root" doc.
3. `kernel/elf/elf.cpp:971`: `switch_address_space(new_pml4, tcb->context_id())`, order/comments unchanged; tail postcondition via mismatch-latch (WARN only).
4. `kernel/task/scheduler_integrity.{hpp,cpp}`: `live_root_tagged_matches(t)` + `note_live_root_tag_mismatch(site)` (latch+counter+dmesg WARN; no halt) + `live_root_tag_mismatch_count()`.
5. `kernel/task/scheduler_lifecycle.cpp` (~689/715): tagged temp switch (`context_id_tag(parent pt, parent cid)`), compare against tagged, restore captured live verbatim; `converge:` mismatch latch site "waitpid-store".
6. Writer-audit table (17 rows per planner brief: epilogue tagged ✔; kernel-cr3 fallback kernel-only; both publish sites tagged ✔; elf.cpp:971 MUST-FIX (convicted); lifecycle waitpid MUST-FIX; flush_all/purge fallbacks MUST-FIX; aa64/rv64 switch_address_space MUST-FIX; test-tree sites QE-owned) → spec doc + INV-LIVETAG statement + one-line comment at isr_stubs.asm:434.
7. Build: healthcheck; 6-leg link (x86_64/aa64/rv64 debug+release); check-style Errors 0. Then one-class-at-a-time gates + history rows.

## Invariant (INV-LIVETAG)

At every validating kernel entry and every return-to-user, live root == `context_id_tag(task.page_table, task.context_id())`. No CR3/SATP/TTBR0 writer may publish a live user root with tag 0, nor leave tag 0 after a mandatory strip. ID 0 = untagged by construction (kernel root, unsupported CPU, exhausted allocation).

## Concurrency / safety

- Strip→restore non-preemptible (IRQ-off, 3 insns, no lock/alloc/log; verify guard ISR-nest-safety incl. `tlb_shootdown::on_tick`, else arch save/restore primitive).
- Exec tail: scheduler lock already released; single tagged instruction; lifecycle temp switch inside existing recovery window.
- No new tracked resources. Full chain: plan audit → implement → code audit (diff-patch protocol). Max 3 fix attempts with revert discipline.

## Tests (QE implements on testbed; dev ships stubs only)

- `live_root_tag_preserved_after_exec`, `flush_fallback_preserves_live_tag` (forced-fallback unit, `tag_restored` delta == 1), `dispatch_tick_drain_syscall_validates` (trip count 0, mismatch count 0), `waitpid_store_keeps_parent_tag`, `untagged_task_dispatch_compatible` (pcid-0 leg).
- Gates: proc_elf 147 ×3 KVM (determinism proof) + ×1 TCG, selftest, core_task, smp_waitpid, invpcid + vmm classes, arch_aa64/arch_rv64 + off-x86 proc_elf legs. Record has_invpcid()/has_pcid() per leg.

## Risks

- [S1] Partial fix (exec only) leaves waitpid/flush strips → same wedge, new signature. Mitigation: single choke point + 17-row table + regression gate.
- [S1] IRQ-off window around strip/restore (deadlock/latency; ISR-reachable via on_tick). Mitigation: nest-safety verified pre-implementation; 3-insn window.
- [S1] Retag masking stale-TLB for reused context IDs. Mitigation: no flush-issue change; live-bitmap never reissues; pcid_free purges.
- [S2] INVPCID-less per-context purge not truly scoped (pre-existing; file follow-up, don't silently change semantics).
- [S2] PCID/ASID exhaustion → untagged (invariant defines 0-case; `untagged_task_dispatch_compatible` pins it).
- [S2] aarch64/riscv64 shim contracts (write_cr3 root-only/TTBR0-only) — tagged composition inside switch_address_space only; all three link first.
- [S2] Debug postcondition must never halt (WARN+latch only).
- [S3] `tlb_flush_stats` additive field only. Kernel-root paths unchanged by design.

## Retrieval (check-7)

- graphify switch/publish/VMM communities (USED); obsidian "564" (plan-564 + design-review-564-code-r1, USED); zero-hit searches recorded.
- This hunt's MI-census evidence: latch (count=1 expected=10 trapped=0 site=4 owner=10), task table (task 10 pcid 61), bt (crash_halt<-first_chance), COM1 FIRST-CHANCE record.

## Open questions (auditor input requested)

- ISR-nest-safe IRQ primitive for the fallback window on all three arches (IrqGuard vs irq_save_disable)?
- Release posture: WARN+latch sufficient, or hard ENSURE in exec tail (risks re-halting a self-healing shape)?
