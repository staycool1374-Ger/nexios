# PLAN-564-STALL-HUNT: hunt the deterministic proc_elf user-dispatch stall (test 117/147)

**Issue:** #564 (F11 proc-mgr; T3 55cc36fbe moved stall 116→117). **Phase:** hunt only — NO code, test, worktree/main, ROADMAP/BUGS changes.
**Branch:** `main`. **Failing:** proc_elf stalls at test 117 (libc_verify user dispatch) on KVM, 3x identical incl. pristine control. Mac TCG last green 11-26.
**Status:** DRAFT — pending plan audit.

## Read-only forensic anchors

- `src/kernel/test/test_libc_verify.cpp:182` (`run_verify_impl`; 116/117 identical bodies → "second dispatch" is residue, not code difference).
- `src/kernel/test/test_registry.cpp:1270` (proc_elf composition: 115 last secure_exec, 116 printf_write, 117 malloc_growth).
- `src/lib/test.cpp:204/:324` (S: header before body; result line carries [LEAK:]).
- `tools/meson/qemu_test.py:268` (watchdog=debugcon size), `:440` (retry/STALL-*), `:141` (serial=debugcon vs com1).
- `src/kernel/elf/elf_loader.cpp:1106` (reset), `:1130` (wait_loader_idle), `:1146` (task_main), `elf_loader.hpp:241` (retention) — candidate A (loader never IDLE).
- `src/kernel/test/test_isolate.cpp:885` (snapshot_restore: memory+software state only; CR3/PCID/TLB/TSS.RSP0/RFLAGS.AC partly rewound) — candidate B (test-boundary residue).
- `src/kernel/task/scheduler_lifecycle.cpp:637` (deliver_wait_status/wake_waiting_parent; #597/#588/#614 site — residual-hole check only).
- `src/kernel/arch/x86_64/isr_stubs.asm:300`, `hal/gdt.cpp:120` (trap-return/iretq path for wild-dispatch class).
- `src/kernel/task/scheduler_debug.cpp:254` (g_diag_tick/switch/rms counters — read-only liveness targets).

## Invariants & boundaries

- Zero edits; src/kernel/test/** read-only; scored runs unattended (attach only to dedicated non-scored boots); one QEMU per checkout (:1234 not namespaced, /tmp shared — scope -name, reap after); test-history append-only, measured TIME, STATUS on abnormal; respect IRQ discipline (waitpid publication one IRQ-atomic unit; restore runs IF=0); never infer "no ticks" from "no output" without counter probe; eventual fix preserves INV-WAIT-2/3/4/6 + #597/#614 rule (never write a saved frame unless target not current and saved SP in own kstack); cross-arch: no single-arch defect claim without aa64/rv64 path read (classification only this phase); hard stops: 3 analysis iterations, 2 boots GDB proof, 3 fix attempts later.

## Steps

1. Baseline header: tip, porcelain, QEMU/GDB versions, host, /dev/kvm, uptime load → hunt log. Request the three station stall logs (debugcon+com1).
2. Decisive cheap datum from those logs: last line = `S: proc_elf libc_verify_malloc_growth 117/147:` (hang in body) vs `116/147: PASS [LEAK:]` (hang in restore/hooks). Grep [FIRST-CHANCE]/[STALLDUMP]/[IRQ-INV]/[SNAP:IPC]/[LEAK:]/PANIC + [HOST] exit code. (If QE can't hand logs over → fresh station repro, +1-3 boots.)
3. Local TCG repro, ONE scored run: `qemu_test.py --arch x86_64 --build debug --class proc_elf`, tee'd, expect_timeout 90s (56.8×1.5), policy watchdog default. Row + (result/elapsed/load).
4. Repro → skip to 9. Green → 5, then station at 8.
5. Forensics over captured log: last 40 debugcon + 20 com1 lines, S: count (101 = mid-suite wedge), [FIRST-CHANCE] vec/err/addr/pc/sp/pgtbl, [LEAK:] on 116 (category names PMM/MemPool/Tasks/VNodes/OpenFDs), QEMU exit code, stall-vs-calm (file-size growth over last 30s mtime).
6. Second-dispatch discriminator, no edits: `--class libc_verify` (8) then `--class libc_stdio` (5). 2/8 stall ⇒ order-independent second dispatch (residue); 8/8 ⇒ proc_elf-prelude dependent.
7. Liveness probe, dedicated stall-capture boot: `ps -o %cpu=` twice 10s apart. ~100% ⇒ spin; ~0% ⇒ hlt ring. Record pid/tag/samples.
8. Station repro (only if local green): same command KVM -cpu host ×3, STATUS rows, accel/CPU recorded; single pass needs 3 more boots before "deterministic" claimed.
9. GDB delivery proof FIRST (one boot, no test claim): station-Linux GDB, break reset-vector/higherhalf_entry, continue. Hit before test output = pass. 2 consecutive no-hits ⇒ abandon hw bps permanently (`GDB-BP-UNRELIABLE: host/qemu/gdb`), go to 11. Max 2 boots.
10. Breakpoint surveillance (delivery pass only), dedicated boot: test-entry symbol or stall-window interrupt; capture $rip/$cr3/$cr4/$eflags(AC), per_cpu current, current_on_cpu, g_diag_* twice 10s apart, SwSlots load_cr3_from, fpu_owner, TSS rsp0, child TCB (is_user/state/in_ready_queue/context.rsp/page_table) + 64B PML4/entry. One interrupt, capture, detach.
11. Local MI-interrupt census (Z1-defect-proof backup): mi2 + host sleep past stall window + -exec-interrupt + -data-evaluate-expression (step-10 set) + -data-read-memory-bytes (TCB/PML4/stack, base64) + bitmap dumps, two samples for tick delta; resolve $rip offline via nm.
12. Bisection (local deterministic repro only): (a) revert ONLY 55cc36fbe stac/clac hunk in worktree — stall vanishing convicts T3, moving implicates same family; (b) request one pre-055998a97 testbed run from QE (their property); (c) at most one PROC_MGR/CARVE_FORK on/off corroboration (carve exonerated per #597, no re-litigation).
13. #597 relationship by evidence: (a) any [FIRST-CHANCE]? (b) pc == task id (pc=0xa signature)? (c) sp == 0? (d) waitpid-wake vs first-dispatch path? Same ⇒ reopen #597 lane; different ⇒ independent #564 defect.
14. Decision (two independent observables required):
    - U user-dispatch corruption: 117 S: header + [FIRST-CHANCE] vec=0xe/0x11 with pc/sp/pgtbl not the child's ELF, or $rip in isr restore/iretq with foreign PML4 → dev fix, invariant "entry/stack/CR3 published only after page tables certifiably live".
    - S scheduler/wake failure: no fault, ticks advancing, child READY+queued (or BLOCKED wakerless), current=idle, runq empty → dev fix, INV-WAIT-* + switches liveness.
    - H harness/env: last line = 116 result → RIP in restore/memcpy IF=0; or harness BLOCKED in wait_loader_idle (state!=IDLE, loader BLOCKED); or harness BLOCKED in IPC recv → QE harness lane if test-side; kernel lost-wake = dev lane.
    - R cross-boundary residue: 116 [LEAK:] + libc_verify 2/8 + flat 12(b) → dev teardown lane (free_user_pages/PML4/TSS/PCID order), invariant "teardown frees no table reachable from CR3/TSS.RSP0/SwSlot/TLB".
15. Report: #564 comment (retrieval dispositions, run table, S-line localization, class, fix-plan request or narrowed hypothesis). All rows appended same session.

## Tests

- None this phase. Post-conviction QE stub spec: `libc_verify_second_dispatch_survives` (run_verify_program twice, both join clean, zero LEAK delta) + ordering pin libc_verify 8/8.
- This phase (x86_64 debug): proc_elf (147, 90s budget, 220s watchdog) → libc_verify (8) + libc_stdio (5) → proc_elf ×3 station if local green → core_task (66) + process_waitpid (11) only if TCB/wake implicated → fix gate later (147, selftest 165, core_task 66, waitpid 11 ×3, aa64/rv64 link + off-x86 proc_elf 85).
- Controls: "does not reproduce" needs ≥3 consecutive identical greens + load (single green ≠ evidence); stall rows paired with retry rows (STALL-RECOVERED vs UNRECOVERED).

## Risks

- [S1] Attaching GDB to a scored run re-attributes the wedge → attach only dedicated non-scored boots; one interrupt/capture/detach.
- [S1] Single-signal conviction misroutes the lane → two observables per class; every routed fix re-opens with own plan+audit.
- [S2] Parking/skipping libc_verify deletes the only Ring-3 libc coverage — forbidden; only new QE regression allowed; dev never edits tests.
- [S2] Estimated rows destroy the evidence trail (116 [LEAK: PMM +28] load-bearing) → append-only, measured TIME, STATUS always.
- [S2] Parallel QEMUs collide on :1234 + /tmp files (#372) → one debug boot at a time, scoped names, reap by -name.
- [S3] Re-bisecting carve/PM wastes cleared axis → one corroboration pair only.
- [S3] Mac TCG vs station KVM (-cpu host, SMAP) can differ for SMAP/PCID defects (#606 precedent) → accel+CPU on every row, never mix verdicts.

## Retrieval (check-7)

- graphify "proc_elf user dispatch hang libc_verify ELF loader waitpid wake release" → 584 nodes incl. ElfLoader/waitpid/dispatch/libc_verify (USED); PCI/VMM/virt noise IGNORED.
- obsidian "564" → audits/design-review-564-code-r1.md + plan-564.md history (USED: Stage A baseline).
- obsidian "564 proc_elf dispatch" / "elf_loader dispatch" → 0 hits (gaps, recorded).

## Open questions

- QE handover of the three stall debugcon+com1 files (else fresh station repro, +1-3 boots)?
- Linux GDB + kernel-debug.elf toolchain on qe-station, or local-MI-only for surveillance?
- Owner authorization for boot budget (1 local + ≤3 station repro + 1 GDB proof) and dev-lane station use, or schedule into a QE window?
