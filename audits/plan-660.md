# PLAN: aarch64 `create_user` never rewrites the dispatched trap-frame entry — yield-stub install is display-only (issue #660)

## AFFECTED FILES
- `src/kernel/task/task.cpp` — `install_user_yield_stub()` (currently L705-776): add the missing `CONFIG_ARCH_AARCH64` arm to the hoisted placeholder gate, and rewrite the **stacked trap-frame ELR slot** (`context.sp_el0 + 256`) instead of only `context.elr_el1`; update the function's rationale block (L643-659). Sole call site is `create_user()` L1783.
- `src/kernel/task/task.hpp` — doc-only: `kUserYieldStubVa` block (L235-240) and `create_user()` declaration doc (L1354 region) must state that all three arches rewrite the *dispatched* frame slot and skip install for a caller-supplied user entry.
- `docs/specs/memory.md` — verified **unchanged**: §5 item 3 (L133-135, `0x40000000` collides with `kUserYieldStubVa`) stays true for kernel-half placeholder entries; no edit unless the coder finds the wording now misleading.
- No test file edits. `src/kernel/test/test_debug_syscall.cpp` is QE-owned, read-only reference (`debug_spawn_child()` L85-111, `debug_attach_parent_ok` L315-343).

## INVARIANTS & CONCURRENCY BOUNDARIES
- **INV-STUB-1 (all arches):** `install_user_yield_stub()` rewrites *only* the frame slot the dispatcher consumes. x86_64 = iret frame at `context.rsp`; riscv64 = `context.sp` qword 31 (SEPC); aarch64 = **qword 32 of the save area at `context.sp_el0`** (offset 256), never `context.elr_el1` alone.
- **INV-STUB-2:** a caller-supplied *user* entry is never rewritten and never causes an allocation/mapping (x86: `#533`; riscv64: `frame[31]` gate; aarch64: **to be added**). A kernel-half placeholder is *always* replaced.
- **INV-STUB-3 (frame-slot contract, 3 independent consumers must agree):** `task.cpp` create_user push order → `vectors.S` `save_all`/`restore_all` (`sp+248` SP_EL0, `sp+256` ELR_EL1, `sp+264` SPSR_EL1) → `scheduler_switch.cpp:665-668` (`f[256/8]`, `f[264/8]`). 36 qwords = 288 B; `frame[31]`=SP_EL0, `frame[32]`=ELR, `frame[33]`=SPSR.
- **No new lock, no IRQ-window change, no ISR-reachable path:** the whole edit is create-time, before the TCB is published (`create_user` returns the pointer; `add_task` is the caller's later step). Matches x86/riscv64 which already mutate the frame lock-free here.
- **No TCB layout change** (LEARNINGS caution #20: TCBs are memset-zeroed; a new field would need all four memset sites). Use an existing field only.
- **Allocation accounting:** on aarch64 the gate hoists *above* `PMM::alloc_user_page()`, so user-entry tasks stop consuming one user page + one `U|X` PTE. ResourceTracker deltas must stay 0.
- **Cross-arch isolation:** every edit lands inside `#if defined(CONFIG_ARCH_AARCH64)` regions or in arch-neutral comments. x86_64 and riscv64 emitted code must be byte-identical (prove with per-function `objdump -d` diff on the x86 build).

## STEP-BY-STEP CHANGES
1. **Root-cause confirmation (read-only, before any edit)** — record these four facts in the issue work-begun comment:
   - `task.cpp:762-768`: the aarch64 arm sets `tcb.context.elr_el1 = kUserYieldStubVa` only; `context.elr_el1` is read solely as debug `exit_rip` (`scheduler_switch.cpp:603-604`). Initial dispatch restores the stacked save area at `context.sp_el0` (`scheduler_switch.cpp:657-670`, `vectors.S:157-181`), so the **placeholder ELR is dispatched unchanged**.
   - `test_debug_syscall.cpp:90-91`: `debug_spawn_child()` passes the x86-shaped placeholder `0xFFFFFFFF80000000` — kernel-half but **outside** the aarch64 TTBR1 window.
   - `boot.S:192-299`: aarch64 kernel space is TTBR1 L0[256] only; `0xFFFFFFFF80000000` has VA[47:39] = **511**, unmapped in every cloned root (TCR `T0SZ=T1SZ=16`).
   - Therefore the first EL0 fetch traps with EC 0x20, IFSC 0b000100 = `esr=0x82000004`; `aarch64_el0_fault_handler` terminates the child → reap → `TASK_DEBUG_ATTACH` returns `-ESRCH`. Exactly one test uses this spawner ⇒ 83/1 on aarch64 while x86_64 is 89/89.
2. **`src/kernel/task/task.cpp`, anon namespace near L661-665** — add, inside `#if defined(CONFIG_ARCH_AARCH64)`, two named constants with provenance comments: `kAa64TrapFrameQwords = 36`, `kAa64FrameElrIdx = 256 / 8` (cite `vectors.S` save_all, `scheduler_switch.cpp:665`, `interrupt_controller.cpp:324` `EL0_FRAME_ELR_SLOT`). Keep them arch-gated so no unused-const diagnostic appears on x86_64/riscv64.
3. **`install_user_yield_stub()` hoisted validation (after the riscv64 `#elif` at L726-736)** — add `#elif defined(CONFIG_ARCH_AARCH64)`: `uint64_t frame_va = tcb.context.sp_el0;` with a *bounded* check: `frame_va >= reinterpret_cast<uint64_t>(tcb.kernel_stack) && frame_va + kAa64TrapFrameQwords * 8 <= tcb.kernel_stack_top`, else `return false`. `auto *frame = reinterpret_cast<uint64_t *>(frame_va);` (`// NOLINTNEXTLINE(performance-no-int-to-ptr)`) and `if (!TaskControlBlock::is_kernel_address(frame[kAa64FrameElrIdx])) return false;` — hoisted **above** `PMM::alloc_user_page()` (INV-STUB-2).
4. **`install_user_yield_stub()` rewrite arm (replace L762-768 body)** — aarch64 arm becomes: `frame[kAa64FrameElrIdx] = kUserYieldStubVa;` (the dispatched source) **and** keep `tcb.context.elr_el1 = kUserYieldStubVa;` with a comment marking it display-only (`exit_rip`).
5. **`install_user_yield_stub()` rationale block (L643-659) + `@brief/@post`** — replace "documented arch-equivalent, issue #533" with the parity statement: all three arches rewrite the dispatched frame slot; aarch64 slots are `frame[32]`/`frame[31]` (ELR/SP_EL0).
6. **`src/kernel/task/task.hpp` L235-240 doc** — state the placeholder-only contract per arch and that `kUserYieldStubVa` is only installed when the stacked entry is kernel-half.
7. **Cross-arch no-touch verification** — `git diff` must show zero changed lines inside the `CONFIG_ARCH_X86_64` / `CONFIG_ARCH_RISCV64` regions and zero changes to `vectors.S`, `hal/page_table_impl.hpp`, `scheduler_switch.cpp`, `interrupt_controller.cpp`. Confirm with per-function `objdump -d` diff of `install_user_yield_stub`/`create_user` on the pre/post x86_64 debug ELF.
8. **Build** — all three arches (`tools/meson/build.sh`, debug + release link) and `make check-style` (0 errors).

## TEST STRATEGY
- New tests: **none in the dev lane** — `test_debug_syscall.cpp` is QE-owned. QE follow-up request (testbed): `aarch64_stub_frame_elr_rewrite` and `aarch64_stub_frame_user_entry_preserved`.
- Existing classes (one row per run, measured TIME):
  - `--arch aarch64 --build debug --class core_syscall` — **primary gate**; expect 84/0 (today 83/1), no `SPAWN-DEATH` line.
  - `--arch x86_64 --build debug --class core_syscall` — regression 89/89 + step-7 objdump byte-identity.
  - `--arch aarch64 --build debug --class arch_aarch64` — frame contract + page-table behaviour.
  - `--arch aarch64 --build debug --class core_task` (and `core_memory`) — changed allocation profile, ResourceTracker 0.
  - `--arch x86_64 --build release --class core_syscall` + `--arch riscv64 --build debug --class core_syscall` — release-seam + third-arch no-regression.
- If still failing: **do not** re-hypothesize in code. Capture `g_last_el0_esr` **and** `g_last_el0_far` via `tools/meson/gdb_run.py`.

## SIL 3 / SAFETY RISKS
- [S1] Wrong frame slot leaves placeholder dispatched → identical EL0 fault. Mitigation: slot from three agreeing sources (INV-STUB-3) + `aarch64_context_init_stack`/`aarch64_clone_frame_readback` asserts.
- [S1] Unbounded `context.sp_el0` dereference. Mitigation: range guard, fail-closed `return false`.
- [S1] Placeholder-entry tasks become dispatchable on aarch64 (previously guaranteed fatal). Mitigation: intended contract + x86 parity; verify dispatch into YIELD loop.
- [S2] One fewer PMM user page + PTE per spawn for user-entry tasks. Mitigation: teardown reclaims; ResourceTracker net 0.
- [S2] Converts immediate death into SVC→YIELD path; fallback hypothesis + FAR capture if symptom changes.
- [S2] `context.elr_el1` stays display-only; comment both write and field reference.
- [S3] Frame-slot offset in third TU; named constant + provenance; dedupe follow-up out of scope.

## RETRIEVAL
- graphify `query_graph` "aarch64 user entry create_user yield stub install_user_yield_stub TTBR0 switch" → used: single call site between frame build and publication.
- graphify `query_graph` "TaskControlBlock create_user page table install debug attach child spinner" → used: bounded mapping hypothesis (no defect in map/split/clone), steered cause to entry value.
- graphify `query_graph` "install_user_yield_stub kUserYieldStubVa frame ELR kernel placeholder dispatch" → used: death routes via EL0 fault handler (dispatch happened), explains -ESRCH.
- graphify `shortest_path create_user → aarch64_el0_fault_handler` → used: no direct edge; confirmed fault-then-kill chain.
- graph staleness noted (install_user_yield_stub line numbers drifted); files treated as truth.
- vault `search_vault "issue #533"` → `audits/report-2026-11-13T13-10-02Z-533.md` decisive: S3-2 records aa64 arm as dispatched-dead `elr_el1` write.
- vault `search_vault "yield stub"` → gs-base-swapgs audit, ROADMAP_done, STATE stub saga; used: stub bytes untouched.
- vault `search_vault "0x41000000"` → ignored (off-arch fixture).
- vault `search_vault "core_syscall"` → plan-633/606/194; used for class/parity matrix.
- vault `search_vault "arch-equivalent"` → INV-MK-10 + plan-589; used: real implementation required.
- LEARNINGS cautions #20/#60/#73 + entry #385 → applied.

## OPEN QUESTIONS
- none (blocking)
