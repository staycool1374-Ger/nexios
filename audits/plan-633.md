# PLAN: #633 — convict the rv64 Kk-entry-0 publish/restore asymmetry and retire the residual x86 flake by evidence

## AFFECTED FILES
- `docs/specs/syscall-abi-picolibc.md` §7 (L127–143) — **dev lane, only production-lane edit.** Add the normative zero-publish/zero-restore rule: `switch_to_task` publishes `next.is_user_ ? tls_base_ : 0` (`scheduler_switch.cpp:761-762`, `:1045-1046`) and `:785-786`, `:1056-1057`; each arch's epilogue arms a *skip* on 0, so a kernel-task dispatch leaves system-register TLS (`FS_BASE`, `TPIDR_EL0`) at its pre-dispatch value but restores `tp` from the incoming frame. Add the per-arch expectation table and the no-leak invariant. No binary impact.
- `src/kernel/test/test_tls.cpp` — **QE-owned, dev MUST NOT edit** (see test-sanctity below). Exact hand-off spec in Step 3: `:147-151` (constants), `:343-358` (test-idea comment), `:369-378` (arch split + new `k_partb_expected`), `:405-448` (loop + break), `:443` (break predicate), `:449-477` (log / assert-last / drain order).
- `src/kernel/test/core-testhistory.txt` — appended by `qemu_test.py` only (never hand-edited; 5-row trim per class). Existing #633 evidence rows: `:34-35`.
- `audits/plan-633.md` — this plan; audit artifact for the plan gate.
- **No kernel source change** (`src/kernel/**` outside `test/`). This is a ruling-plus-expectation issue: the publish path is already correct on all three arches (proof in H1).

## INVARIANTS & CONCURRENCY BOUNDARIES

### Hypotheses (falsifiable, one at a time)
- **H1 — rv64 Kk-entry-0 is correct behaviour, the test expectation is arch-wrong (deterministic).**
  Publish is arch-shared and correct: `next.is_user_ ? next.tls_base_ : 0` (`scheduler_switch.cpp:761-762`, `:1045-1046`, mirrored `:785-786`, `:1056-1057`). Kk is a kernel task, so the published slot is **0 on every arch**. The divergence is the *restore*:
  - x86_64 `isr_stubs.asm:451` `jz .tls_done` → zero arms a **skip** → stale `FS_BASE` (=X) survives.
  - aarch64 `vectors.S:371` `cbz x3, 8f` → zero arms a **skip** → stale `TPIDR_EL0` (=X) survives.
  - riscv64 `syscall_entry.S:472-475` consumes the slot into `OFF_TP(sp)` **only when non-zero** (`beqz t1, 8f`), and `:514` `ld x4, OFF_TP(sp)` restores `tp` from the incoming Kk frame, which was built fresh by `TaskControlBlock::create` with TP = 0 → Kk entry reads **0**.
  Falsifiers: a Kk-entry value that is neither `0` nor `k_base_x` on rv64; or `first_noise != 0` on rv64 (it is 0 in the QE control run, i.e. the harness window is never the rv64 failure site).
- **H2 — the x86 88/1 leg was load-correlated observation-window noise, not a publish defect (residual risk: the failing value was never logged pre-fix).**
  Pre-fix, a tick could land between `tls_call` staging X and the harness read (`test_tls.cpp:417-424` is the QE `IrqGuard` fix; issue comment 7253636121: x86 89/89 ×4 under dilated 23–26 s walls). The Kk-entry observation is still **outside** any guard, so a synthetic-user dispatch in that window would legitimately publish a non-X value: the arch-correct expectation alone does not prove the window is unreachable, and `[TLS-PARTB] live=… first_noise=…` (already in main at `:451-467`) is the discriminator.
  Falsifier of the flake reading: any FAIL whose logged `live=` is `k_base_b`, or a value no task ever staged, or a reproduction at load < 1.
- **H3 — a genuine publish defect (rejected pending H1/H2 evidence).** Would show `live == k_base_b` at Kk entry (leak) or a value nobody staged, and would be **load-independent**. Current evidence: no `k_base_b` sighting in any run; rv64 is byte-identical `live=0x0 / first_noise=0x0 / attempts=8` pre- and post-fix.

### Invariants that must hold after the change
- **INV-TLS-1 (no-leak, all arches):** a kernel task's nonzero `tls_base_` must never reach the live TLS register. Enforced by `g_live_after != k_base_b` on every arch — this is the assertion that must survive the rv64 relaxation.
- **INV-TLS-2 (user publish unaffected):** Part A (`test_tls.cpp:381-393`) keeps asserting that a synthetic-user dispatch publishes `k_base_b`; the user path is never weakened by the arch split.
- **INV-TLS-3 (no publish/apply change):** zero diff under `src/kernel/**` outside `test/`; therefore no new lock-order, IRQ-window, `ResourceTracker` or RT-path exposure.
- **Concurrency boundaries touched: none.** `set_tls_base_err` (`scheduler_registry.cpp:284-325`: `IrqGuard` + scheduler lock, live write outside the lock) and the arm window (`scheduler_switch.cpp:855-913`, IRQ-off through `save_rsp_to`) are read-only evidence in this plan.
- **Retrieval artifacts (dispositions):** graphify `query_graph "tls_publish syscall handler scheduler publish TLS"` (402 nodes) → USED `Scheduler`, `reschedule`, `publish_task_death`, `switch_to_task` neighbourhood; ignored `sporadic_server`/id-table chords (wrong layer). graphify `"test_tls.cpp core_syscall test registry"` → USED `test_tls.cpp` + `test_registry.cpp`; vault `obsidian_search_vault "tls_publish_applies"` → USED `audits/pending_plan-74.md:119` (original Part-B intent: kernel task "leaves the live register untouched") and `audits/report-2026-10-27T14-37-02Z-171-p2-delta.md:77` (Part B failed identically pre-delta; the 0x7A7x constant bug was the earlier, now-fixed defect); vault `"633"` → USED `audits/plan-564-tails.md:102` (#633 is tolerated in the release gate **only** as identical-binary rerun-green). Direct reads: the four publish/apply sites, `syscall_entry.S:445-544`, `test_tls.cpp:1-478`, `list_tests.py:39-43`.

## STEP-BY-STEP CHANGES
1. **V1 — static proof (no code, no run).** Record in `audits/plan-633.md` + the issue: the four publish sites and the three apply/restore sites with the exact instruction at each (`jz .tls_done` / `cbz x3, 8f` / `beqz t1, 8f` + `ld x4, OFF_TP(sp)`). Conclusion to be written verbatim: *zero-publish is universal; only the restore differs; rv64 0 is correct and preserving X there would leak a user `tp` into kernel context.*
2. **V2 — rv64 census corroboration (#575 path: MI-interrupt, no breakpoints).** Run `python3 tools/meson/gdb_run.py debug-test --arch riscv64 --build debug --class core_syscall` with a batch MI script; because Z1 breakpoints never fire on this host, use `-exec-interrupt` sampling (the `/tmp/mi_census.py` + `/tmp/mi_analyze.py` scratch pattern) at ≥3 interrupts while the class is inside `core_syscall`, and read: `$tp`, `scheduler_load_tls_from[0]`, `Scheduler::SwSlots::next_task_id()`, and the current TCB's `tls_base_`/`is_user_`. Required witness set (any one suffices with V1): `scheduler_load_tls_from[0] == 0` while a Kk arm is pending, and `$tp == 0` in a kernel-task body. If GDB cannot deliver a witness in 30 min, fall back to `objdump -d` of `restore_all`/exit-consume in `build/meson-riscv64/src/kernel-*.elf` (deterministic, satisfies the same claim) and record the fallback explicitly.
3. **QE hand-off (dev posts as an issue comment; QE authors on `testbed`; dev does not touch the file):**
   a. `test_tls.cpp:369-378`: keep the per-arch `k_base_b`/`k_base_x`; add directly below them
      `#if defined(CONFIG_ARCH_RISCV64)` → `constexpr uint64_t k_partb_expected = 0;` (tp is a GPR restored from the fresh Kk frame: `syscall_entry.S:474-475,514`) `#else` → `constexpr uint64_t k_partb_expected = k_base_x;` (system register, zero arms a skip: `isr_stubs.asm:451`, `vectors.S:371`) `#endif`.
   b. `:443`: break predicate → `g_live_after == k_partb_expected || g_live_after == k_base_b` (leak still ends the loop immediately).
   c. `:451-467`: add `expected=` to the `[TLS-PARTB]` dump (keep `live/first_noise/attempts/ticks/after`).
   d. `:468`: assert `k_partb_expected` instead of `k_base_x`, and add the explicit universal invariant `JARVIS_ASSERT(g_live_after != k_base_b);`.
   e. **Assert-last (LEARNINGS:35,296):** move `Scheduler::drain_zombie_list()` (`:476`) and the `gs_before/gs_after` read (`:469-475`) **before** the assertion block so a failing assert cannot skip the drain; keep the `tls_hygiene` `ScopeGuard` (`:380`) as the only exit path that zeroes live TLS.
   f. Update the test-idea comment (`:343-358`) to state the per-arch expectation and cite the three apply sites — no behavioural change beyond (a)–(e).
   g. Keep the landed `IrqGuard` publish→observe window (`:417-424`) unchanged; it is the H2 mitigation and is not the rv64 failure site (`first_noise=0`).
   h. **Mutation control (must be run once, then reverted):** locally set `kk->is_user_ = true` near `:437` so Kk publishes `k_base_b` → the patched test must FAIL with `leak=<k_base_b>`; revert the line. A passing run here proves the rv64 relaxation masked a leak and blocks the patch.
4. **Dev doc delta:** add to `docs/specs/syscall-abi-picolibc.md` §7 a "Zero-publish and restore semantics (per arch)" paragraph + a 3-row table (x86_64 `FS_BASE` → stale value survives; aarch64 `TPIDR_EL0` → stale value survives; riscv64 `tp` → 0 from the fresh frame), the no-leak invariant INV-TLS-1, and a pointer to the census in V1/V2. No other §7 text changes.
5. **Issue hygiene:** post the plan-audit verdict path, the V1/V2 witness set, the QE hand-off comment, the per-run history rows, and the mutation-control result on #633; close only when the matrix in TEST STRATEGY is fully green (or the off-x86 leg is green after the QE patch merges to `main`).

## TEST STRATEGY
- **New tests:** none. This is an expectation correction plus a documentation ruling; dev authors no test code (test tree is QE-owned) and no stub is requested.
- **Control (pre-patch, on current `main`):** `python3 tools/meson/qemu_test.py --arch riscv64 --build debug --class core_syscall` → expect the known `83/84`, sole failure `tls_publish_applies` with `[TLS-PARTB] live=0x0 first_noise=0x0 attempts=8` (matches `core-testhistory.txt:35`). This is the H1 control, not a regression hunt.
- **Post-patch matrix (each run appends its own history row via `qemu_test.py`; one class at a time, 0 failures before moving on):**
  1. `--arch riscv64 --build debug --class core_syscall` → FAILED: 0 (H1 convicted).
  2. `--arch x86_64 --build debug --class core_syscall` ×3, **identical binary** (build once, no rebuild between legs), one leg under synthetic load > 2 (`yes` procs, `uptime` sampled and logged **into the row**) per the #383/#625 flake-hunt bar; reap the `yes` procs afterwards. All three must be 89/89.
  3. `--arch aarch64 --build debug --class core_syscall` → FAILED: 0; if the known #235-family `debug_attach_parent_ok` flake appears, identical-binary rerun control and record the tally (do not attribute to this change).
  4. `--arch x86_64 --build release --class core_syscall` → FAILED: 0 (or a recorded policy SKIP; confirm the TF_RELEASE subset first).
  5. 3-arch builds green: `tools/meson/build.sh` for `x86_64`, `aarch64`, `riscv64` (BRIEFING §6 syntax) — docs+test edit must not move any build.
  6. `make check-style` → `Errors: 0` (the QE test hunk must not add style errors; dev re-runs after the merge to `main`).
- **Negative control:** the Step 3h mutation must fail loudly (`leak=<k_base_b>`); that is the proof the rv64 relaxation did not gut the test.

## SIL 3 / SAFETY RISKS
- [S1] none — zero kernel-source diff; the publish/apply path (`scheduler_switch.cpp`, `isr_stubs.asm`, `vectors.S`, `syscall_entry.S`) is untouched and only read as evidence.
- [S2] Relaxing the rv64 Part-B assertion to `0` could mask a real publish-to-zero defect (e.g. a user base silently zeroed on dispatch) — mitigation: the split applies **only** to the kernel-task Kk leg; Part A still asserts the user publish of `k_base_b` (INV-TLS-2), and the explicit `!= k_base_b` leak assertion plus the Step 3h mutation control keep INV-TLS-1 enforced.
- [S2] Closing #633 while a red off-x86 class exists would leave `core_syscall` non-runnable on rv64 and entrench an ad-hoc "known-red" — mitigation: rv64 must be FAILED: 0 post-patch, with its history row, before the issue is closed. (`core_syscall` is **not** in `RISCV64_CLASSES`, `list_tests.py:39-43`; the red is therefore outside the designed rv64 gate but is still a real failure and is fixed, not dismissed.)
- [S2] The x86 88/1 leg was never value-captured; declaring it fixed on 4 green runs alone would be a #625-style unproven flake conviction — mitigation: the ×3 identical-binary + load>2 hunt, with `[TLS-PARTB]` already printing `live=` on any future failure; a non-X/non-B value converts #633 into a kernel issue instead of closing it.
- [S3] §7 previously said only "apply in the ISR epilogue", which is where the rv64/x86 divergence went unrecorded — mitigation: the explicit zero-publish/restore table, with instruction-level citations so it can be re-verified after any epilogue refactor.
- [S3] Test hygiene: today the assert at `:468` returns before `drain_zombie_list()` at `:476` (assert-before-teardown) — folded into the QE hand-off (Step 3e).
- [S3] Deliberately **rejected alternative**: making x86_64/aarch64 also apply `0` on kernel dispatch, so all arches read 0. It would unify the expectation but adds a per-dispatch `WRMSR`/`MSR` write on a SIL-3 publish path for a test-only issue, changes observable TLS state for every kernel dispatch, and needs its own audit — not adopted; noted in §7 as the reason the asymmetry is deliberate.

## OPEN QUESTIONS
- Q1: does QE author the `test_tls.cpp` hunk on `testbed` (default per `AGENTS.md` test sanctity), and is a dev one-shot exception intended? This plan assumes QE authorship and a dev-only doc delta.
- Q2: should `core_syscall` be added to `RISCV64_CLASSES` (`tools/meson/list_tests.py:39-43`) once it is green on rv64, or stay out per the designed-list doctrine? Recommendation: leave out of this cycle; file a follow-up if the rv64 gate should cover it.
- Q3: confirm whether `core_syscall` is in the TF_RELEASE subset (determines whether matrix row 4 is a run or a recorded SKIP).
