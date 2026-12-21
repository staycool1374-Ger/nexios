# PLAN: #718 save-owner validation at runner-cache writers (INV-SAVE-OWNER-1 implementation)

Design basis: `audits/plan-718-save-owner.md` (r4) — read, not re-derived. Branch `fix/722-scheduler-discipline`. All file:line references are current-tree.

## r1 AUDIT FINDINGS - RESOLUTION (r2)

r1 audit: `audits/report-20261219T171715Z-718-save-owner-impl-plan.md`
(REJECTED, 2x S2 + 5x S3).

- **[S2-1] harness boot-stack window keyed on the saved context, not the
  live RSP.** RESOLVED: the save-side helper is
  `save_window_of(TaskControlBlock &t, uint64_t live_rsp, uint64_t &base,
  uint64_t &top)`. It selects `[_stack_start,_stack_end)` iff
  `&t == get_harness_task()` AND `live_rsp` is inside that range; otherwise
  the TCB window. `publish_x86_kstack_bounds` keeps its LOAD-side predicate
  (`task_stack_ptr(next)`) unchanged - only the save window uses the live
  RSP. Call sites pass the arm-time live RSP already captured under the lock
  (`cur_rsp` in `switch_to_task`, `current_sp()` in the termination path).
- **[S2-2] hook store can resurrect a concurrently cleared arm.**
  RESOLVED: the re-point is one
  `__atomic_compare_exchange_n(&scheduler_save_rsp_to[slot], &observed,
  discard, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)`; the generation is
  snapshotted before and rechecked after the base/top reads; count and
  H2 record only on CAS success and generation equality. Cross-CPU clear
  (`cancel_pending_switch_cpu`, `invalidate_pending_switch_to`) is documented
  as the reason a plain store is forbidden.
- **[S3] H2 record shape.** RESOLVED: `H2_REC(H2_EV_SKIP, captured_gen,
  current_gen, H2_SKIP_SAVE_OWNER)` - same a/b/c shape as every other skip
  tag (`scheduler_debug.cpp:174-175`).
- **[S3] restore_state order.** RESOLVED: the BSP `save_rsp_to`/base/top
  clear moves BEFORE `set_current_index()` in `restore_state`.
- **[S3] mixed atomic/plain accesses.** RESOLVED: every new array access in
  `capture_percpu`/`restore_percpu` is `__atomic_load_n`/`__atomic_store_n`
  (CODING_STYLE §11.6).
- **[S3] QE stub wording.** RESOLVED: the stub drives the hook via
  `set_current_task` only (never the private `set_current_ptr`), and asserts
  (a) the TCB `context.rsp` is byte-unchanged, (b) the discard word received
  the save, (c) the generation is unchanged, (d) a live boot-stack RSP case
  is not redirected.
- **[S3] affected-file list.** RESOLVED: `scheduler_switch_internal.hpp`
  (hook/discard declarations), `scheduler_integrity.hpp` include in
  snapshot.cpp, SwSlots writer-table doc, `arch_aarch64`/`arch_riscv64`
  class legs, and the test-only `publish_carry_live` writer are added.

## AFFECTED FILES

- `src/kernel/task/scheduler_switch_internal.hpp` — declarations of the save-owner hook (`validate_pending_save_owner_cpu/local`) and `discard_save_target`.
- `src/kernel/task/scheduler_debug.cpp` — extend the H2 skip-tag enumeration (174-175) with `H2_SKIP_SAVE_OWNER`.
- `src/kernel/task/scheduler.hpp` — extern "C" forward decls for the two new per-CPU arrays (45-57, mirrored at 2093-2140); `SchedPerCpuPod` fields (61-76); hook declarations in namespace `sched_switch` before `class Scheduler` (after 95); counter accessor `Scheduler::save_owner_rewrite_count()` next to `apply_defer_count()` (~376); `SwSlots::save_stack_base()/save_stack_top()` accessors (1694-1724); `set_current_ptr` (1759-1763) wraps the current-cache RELEASE store and the hook in one `arch::IrqGuard`; include `<kernel/arch/hal/irq_guard.hpp>` if not transitively present.
- `src/kernel/task/scheduler_switch.cpp` — arch-neutral `save_window_of(t, live_rsp, ...)` helper used ONLY by the save-bounds publisher (64-97); `publish_x86_kstack_bounds` (81-95) keeps its own load-side `task_stack_ptr(next)` predicate; `clear_pending_switch_atoms` clears base/top (121-143); `set_current_task` coverage comment (216-227, hook reached via `set_current_ptr` at 221); both arm publish sites capture bounds under lock and publish base/top + RELEASE fence before `save_rsp_to` (switch_to_task 969-1047, store at 1031; switch_away_from_terminating_impl 1195-1228, store at 1227); definitions of `sched_switch::discard_save_target(cpu)`, the hook core, and `Scheduler::save_owner_rewrite_count()`.
- `src/kernel/core/global_state.cpp` — storage for `scheduler_save_stack_base[CONFIG_MAX_CPUS]` and `scheduler_save_stack_top[CONFIG_MAX_CPUS]` (zero-initialised) in the AsmSwitchState `extern "C"` block next to the load kstack arrays (~84-86).
- `src/kernel/core/global_state.hpp` — new tag `H2_SKIP_SAVE_OWNER = 0x105` after `H2_SKIP_STATE` (line 78, single H2 tag home).
- `src/kernel/task/scheduler_snapshot.cpp` — `capture_percpu` captures both new atoms (129-151); `restore_percpu` restores both atoms and invokes the per-slot hook (153-186); `restore_state` BSP clear zeroes both atoms (226-245); `clear_switch_globals` zeroes both atoms (260-272); add include of `scheduler_switch_internal.hpp` (and `scheduler_integrity.hpp` if `task_stack_ptr` is not already visible).
- `docs/specs/scheduler.md` §2 — `INV-SAVE-OWNER-1` line 121: status `[PLANNED - #718]` -> `[IMPLEMENTED]` with the concrete rule (clear order, zero-bounds fail-closed, discard-word idempotence, `restore_percpu` candidate = restored current's saved RSP / 0 -> fail closed).
- `docs/specs/ipc.md` — lines 246-249: point the save-owner rule at the implemented plan/spec wording (no new rule text beyond the scheduler.md canonical row).
- **No asm changes** — `src/kernel/arch/x86_64/isr_stubs.asm`, `aarch64/vectors.S`, `riscv64/syscall_entry.S` are untouched; the hook is arch-neutral C++ (cross-arch parity by construction).
- **Test files (testbed, QE-owned)**: `src/kernel/test/test_save_owner.cpp` (new stubs; registration class `smp_sched` / `core_sched` per QE choice; if a new TU, `gen.mk` regen is QE-owned) and verification of `test_isolate.cpp` snapshot-size chain (`off_tpr_shadows` derives from `sizeof(SchedPerCpuPod)`, lines 199-205 — no dev edit on main).

## INVARIANTS & CONCURRENCY BOUNDARIES

- **Retrieval artifacts (pre-read, dispositions):**
  - `graphify query_graph("deferred context switch save_rsp_to owner validation set_current_ptr restore_percpu")` + `shortest_path("set_current_ptr","scheduler_snapshot.cpp")` -> used: confirmed SwSlots/set_current_ptr/restore_percpu boundary and `current_sp()` home in `scheduler_switch_internal.hpp:87`; ignored graph's stale node locs where the tree disagreed (files are truth).
  - `obsidian_search_vault(vault=jarvis, query="save_rsp_to", limit=15)` -> used: prior H2/validator traps (`design-review-582-code-r1.md`, `plan-582-final.md` arm-preserving `.restore`, `gs-base-swapgs-audit-v0.3.9.md` snapshot-clear contract); ignored older pre-#718 ad-hoc clear patterns (superseded by INV-CLR-1).
- **INV-CLR-1 unchanged, extended**: `clear_pending_switch_atoms(cpu)` keeps save-first order; `save_rsp_to=nullptr` (RELEASE) -> `__atomic_thread_fence(RELEASE)` -> `save_stack_base=0` / `save_stack_top=0` -> load fields / next_task_id=MAX / force=0 -> generation `fetch_add` RELEASE last. `IrqGuard` stays inside; no lock/allocation/logging.
- **INV-APPLY-1/2/3/4 untouched**: the hook never bumps/clears generation, never touches load atoms, target state, force bit, or queues; a pending arm still applies (load-side validated), only its save destination is re-pointed. Deny-and-rearm semantics unchanged.
- **INV-CTX-RSP / new INV-SAVE-OWNER-1**: the arm publishes `[save_stack_base, save_stack_top)` = the save target's window: save owner TCB `kernel_stack..kernel_stack_top`; harness boot-stack range `[_stack_start,_stack_end)` when the save owner is the harness task and the **arm-time live RSP** lies in that range (the load-side `publish_x86_kstack_bounds` predicate is separate and unchanged). On any runner change the hook reads `save_rsp_to` (ACQUIRE) then base/top (relaxed), computes `live = current_sp()` (or the restored candidate RSP in `restore_percpu`), and on `base==0 || top==0 || base>=top || live<base || live>=top` stores `&s_discard_rsp[cpu]` (RELEASE) — zero bounds with a non-null save = fail closed (discard), never passthrough. Already-discard destination (`save_rsp_to == discard_save_target(cpu)`) is an idempotent no-op (no record/count) so `switch_away_from_terminating_discard` arms are not double-recorded.
- **Publication/reader ordering (weak-arch safe)**: publisher captures `save_base`/`save_top` under `scheduler_lock_` (from the final `current` after owner resolution; from `exiting` for the terminate arm) and, inside the existing IRQ-masked publish block, stores base then top (relaxed) -> `__atomic_thread_fence(__ATOMIC_RELEASE)` -> `save_rsp_to` (RELEASE). Reader: `save_rsp_to` ACQUIRE first, then base/top relaxed. All new array accesses are `__atomic_*` builtins only (CODING_STYLE §11.6 all-or-nothing per index).
- **Same-CPU mask window**: `set_current_ptr` takes `arch::IrqGuard` around the current-cache store and the hook call so no same-CPU trap can save through the old target between cache publish and re-point; the hook takes its own nested `IrqGuard` (nesting no-op; not a lock-rank take — precedent `clear_pending_switch_atoms` / `republish_entry_kstack`). Per-CPU arm slots are consumed only by the owning CPU's epilogue; `restore_percpu` remote slots run under quiesce (AP parked), so no remote epilogue races the remote re-point.
- **Generation unchanged**: no bump in the hook; a racing ISR that already loaded the pre-hook `save_rsp_to` is bounded by the same-CPU mask; an epilogue entering after the hook observes the discard pointer (or null after a clear) and its generation rechecks are unaffected.
- **INV-SCHED-LOCK-BOUND / INV-DS-12 / INV-H2-OWNERSHIP / INV-H2-DISCARD-1**: hook is bounded (2-3 atomic loads, compare, at most one atomic store, one relaxed counter fetch-add; `H2_REC` compiles to `(void)0` unless `CONFIG_DEBUG_IPC_SCHED`), lock-free, no allocation, no formatted logging, no traversal, no lock take. No new hart-global state; discard word remains the per-hart sink (documented precondition: per-hart, no nested use introduced).
- **Snapshot/restore**: both new atoms in `SchedPerCpuPod` capture/restore; BSP clears them in `restore_state` (with `save_rsp_to`); `clear_switch_globals` clears all CPUs; `SchedPerCpuPod` size growth flows through `test_isolate.cpp` offset chain via `sizeof(SchedPerCpuPod)`.
- **Debug/release must not diverge in control flow**: the re-point decision and store are unconditional in both builds; only the H2 ring record (macro) and the always-compiled relaxed counter differ in visibility.

## STEP-BY-STEP CHANGES

1. `src/kernel/core/global_state.cpp` (AsmSwitchState `extern "C"`, ~84-86): define `uint64_t scheduler_save_stack_base[CONFIG_MAX_CPUS] = {};` and `uint64_t scheduler_save_stack_top[CONFIG_MAX_CPUS] = {};` zero-initialised; no asm symbol requirement (C++ only).
2. `src/kernel/task/scheduler.hpp` (45-57 and 2093-2140): add `extern uint64_t scheduler_save_stack_base[CONFIG_MAX_CPUS];` / `..._top[...]` to both extern "C" blocks with the same NOLINT/comment style as `scheduler_load_kstack_*` (2116-2118).
3. `src/kernel/task/scheduler.hpp` (61-76): add `uint64_t save_stack_base[CONFIG_MAX_CPUS];` and `uint64_t save_stack_top[CONFIG_MAX_CPUS];` to `SchedPerCpuPod` next to `save_rsp_to`.
4. `src/kernel/task/scheduler.hpp` (1694-1724 SwSlots): add `static uint64_t &save_stack_base() { return scheduler_save_stack_base[this_cpu()]; }` and `save_stack_top()` returning the `this_cpu()` slots.
5. `src/kernel/core/global_state.hpp` (line 78): add `inline constexpr uint64_t H2_SKIP_SAVE_OWNER = 0x105;` after `H2_SKIP_STATE`.
6. `src/kernel/task/scheduler_switch.cpp` (64-97): add arch-neutral anonymous-namespace helper `void save_window_of(TaskControlBlock &t, uint64_t live_rsp, uint64_t &base, uint64_t &top) noexcept` — `base=reinterpret_cast<uint64_t>(t.kernel_stack)`, `top=t.kernel_stack_top`; iff `&t == Scheduler::get_harness_task()` AND `live_rsp` lies in `[_stack_start, _stack_end)`, use the linker boot-stack range. `publish_x86_kstack_bounds` keeps its LOAD-side predicate (`task_stack_ptr(next)`) unchanged and does not share the save helper.
7. `src/kernel/task/scheduler_switch.cpp` (`clear_pending_switch_atoms`, 121-143): after `save_rsp_to=nullptr` + RELEASE fence (126-128) add `__atomic_store_n(&scheduler_save_stack_base[slot], 0ULL, __ATOMIC_RELAXED);` and `..._top[slot] ...` before the load-field clears; leave the generation `fetch_add` last.
8. `src/kernel/task/scheduler_switch.cpp` (switch_to_task, ~969-1047): after owner resolution and `save_target` is final (615, 1031 site), compute `uint64_t save_base = 0, save_top = 0; save_window_of(*current, cur_rsp, save_base, save_top);` under the lock (before `release_lock()`; `cur_rsp` is the arm-time live RSP already captured at 511); inside the IRQ-guarded block, after the generation `fetch_add` (1029) and before the `save_rsp_to` store (1031), store `scheduler_save_stack_base() = save_base` and `..._top() = save_top` relaxed, then `__atomic_thread_fence(__ATOMIC_RELEASE)`, then `save_rsp_to = save_target` (existing RELEASE store). Do not change TLS/next/gen ordering.
9. `src/kernel/task/scheduler_switch.cpp` (switch_away_from_terminating_impl, 1195-1228): capture `const uint64_t live_rsp = sched_switch::current_sp();` under the lock before `guard.unlock_defer_hooks()`, then compute `save_window_of(exiting, live_rsp, save_base, save_top)`; inside the IRQ block store base/top relaxed -> RELEASE fence -> `save_rsp_to = save_target` (1227), keeping the current generation-bump-before-arm order (1213). For `discard_save == true` the destination stays `&s_discard_rsp[cpu]`; bounds are still published (destination already discard is short-circuited by the hook).
10. `src/kernel/task/scheduler_switch.cpp`: add public `sched_switch::discard_save_target(uint64_t cpu) noexcept` returning `&s_discard_rsp[cpu % CONFIG_MAX_CPUS]` (use it at 1225 too so there is one accessor); declare it in `scheduler_switch_internal.hpp` (or in scheduler.hpp's pre-class declaration block with the hook). Add `namespace sched_switch { void validate_pending_save_owner_cpu(uint64_t cpu, uint64_t live_rsp) noexcept; void validate_pending_save_owner_local() noexcept; }` declarations visible to `scheduler.hpp` and `scheduler_snapshot.cpp` (define in scheduler_switch.cpp). Implement the bounded hook:
    - `arch::IrqGuard guard{};` (nested no-op when caller already masked);
    - `slot = cpu % CONFIG_MAX_CPUS`; `gen0 = __atomic_load_n(&scheduler_switch_generation[slot], __ATOMIC_ACQUIRE);`
    - `uint64_t *save = __atomic_load_n(&scheduler_save_rsp_to[slot], __ATOMIC_ACQUIRE);` if `nullptr` return;
    - if `save == discard_save_target(slot)` return (idempotent, no record/count);
    - `base = __atomic_load_n(&scheduler_save_stack_base[slot], __ATOMIC_RELAXED); top = ...;`
    - `gen1 = __atomic_load_n(&scheduler_switch_generation[slot], __ATOMIC_ACQUIRE);` if `gen1 != gen0` return (arm cleared or republished);
    - mismatch = `base == 0 || top == 0 || base >= top || live_rsp < base || live_rsp >= top`; if !mismatch return;
    - `if (!__atomic_compare_exchange_n(&scheduler_save_rsp_to[slot], &save, discard_save_target(slot), false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;` (count/record only on success)
    - post-CAS residual window documented: a clear+republish to the SAME address between gen1 and the CAS is accepted as a bounded race (the arm remains valid; the save is redirected, not lost). A post-CAS generation recheck increments a debug counter when it differs.
    - `H2_REC(H2_EV_SKIP, gen0, __atomic_load_n(&scheduler_switch_generation[slot], __ATOMIC_ACQUIRE), H2_SKIP_SAVE_OWNER);` (macro expands to nothing unless `CONFIG_DEBUG_IPC_SCHED`; no formatting/logging);
    - `__atomic_fetch_add(&s_save_owner_rewrite_count, 1ULL, __ATOMIC_RELAXED);` (file-static atomic counter in scheduler_switch.cpp; `validate_pending_save_owner_local()` calls `validate_pending_save_owner_cpu(arch::cpu_index(), sched_switch::current_sp())`).
    Define `uint64_t Scheduler::save_owner_rewrite_count() noexcept { return __atomic_load_n(&s_save_owner_rewrite_count, __ATOMIC_RELAXED); }` (accessor declared in scheduler.hpp near 376).
11. `src/kernel/task/scheduler.hpp` (`set_current_ptr`, 1759-1763): wrap the RELEASE current-cache store and `sched_switch::validate_pending_save_owner_local();` in one `arch::IrqGuard`; add an INV-SAVE-OWNER-1 comment. `set_current_task` (`scheduler_switch.cpp:216-227`) reaches the hook through `set_current_ptr` (221); document that coverage in a comment (no duplicate call, one record per rewrite). Verify every writer in the SwSlots writer table reaches `set_current_ptr` or `restore_percpu`: `set_current_index` (200-214), `set_current` (376), `set_current_task` (221), registry (635/854/879), lifecycle (1050/1055/1116), smp idle init, integrity repair (`set_current_task`), `on_context_switch` (`global_state.cpp:646` is post-apply with arm consumed), and the test-only `publish_carry_live` (`test_isolate.cpp:1189`). Update the SwSlots writer-table doc (`scheduler.hpp:1673-1686`) with the hook.
12. `src/kernel/task/scheduler_snapshot.cpp`:
    - `capture_percpu` (129-151): add `out.save_stack_base[c] = __atomic_load_n(&scheduler_save_stack_base[c], __ATOMIC_ACQUIRE); out.save_stack_top[c] = __atomic_load_n(&scheduler_save_stack_top[c], __ATOMIC_ACQUIRE);` before the mailbox lock.
    - `restore_percpu` (153-186): restore `__atomic_store_n(&scheduler_save_stack_base[c], src.save_stack_base[c], __ATOMIC_RELEASE);` and `..._top[c] ...` next to the other atom restores (171-176); after the current-cache store (160-166) and save-array restore, compute `candidate_rsp`: if the selected restored current `t` is non-null, magic-valid and id_table-matched -> `sched_verify::task_stack_ptr(t)`, else `0ULL`; then call `sched_switch::validate_pending_save_owner_cpu(c, candidate_rsp)` (0 = fail closed -> discard when a non-null non-discard save exists). Hook takes its own IrqGuard (masks BSP only; AP is quiesced).
    - `restore_state` (226-245): clear `save_rsp_to[0]`, `scheduler_save_stack_base[0]` and `_top[0]` BEFORE `set_current_index()` (206) - the cache store reaches the hook, and a stale arm must not be re-pointed/counted during restore - and keep the generation store (244) last.
    - `clear_switch_globals` (260-272): add base/top zero stores per CPU next to `save_rsp_to[c]` (269-270).
    - Add includes: `<kernel/task/scheduler_switch_internal.hpp>` (hook decls; if the hook decls live in scheduler.hpp instead, include `scheduler_integrity.hpp` for `task_stack_ptr`).
13. `docs/specs/scheduler.md` line 121: flip `INV-SAVE-OWNER-1` to `[IMPLEMENTED]` and state: arm publishes the save window with base/top -> RELEASE fence -> save release; clear helper zeroes base/top with the arm (generation last); runner-cache writers (`set_current_ptr` incl. `set_current_task`, and `restore_percpu`) re-point a pending non-discard arm whose window excludes the live RSP to the per-hart discard word (zero bounds = fail closed; already-discard idempotent), record `H2_EV_SKIP/H2_SKIP_SAVE_OWNER` and count; generation protocol unchanged. `docs/specs/ipc.md` 246-249: keep the cross-reference, no rule duplication.
14. **Rollback**: single `git revert` of the implementation commit; no config, no persistent state, no asm/data-layout external dependency (the two arrays and pod fields are compile-time only).

## TEST STRATEGY

- **QE stub contracts on `testbed` (stub-first: `JARVIS_TEST_PASS()` + `/* Pseudocode: ... */`, dev creates templates, QE implements; must run on x86_64, aarch64, riscv64):**
  - `test_save_owner_rewrite_to_discard` — under `IrqGuard`, record target TCB `context` bytes, publish an arm for a foreign save target by storing `save_rsp_to` (non-null, non-discard) + a mismatching `[base,top)` window (e.g. far range), call `set_current_task` ONLY (never the private `set_current_ptr`); assert old TCB `context` is byte-unchanged, the switch generation is unchanged, `save_rsp_to == discard_save_target(cpu)`, `save_owner_rewrite_count()` delta 1, no scheduler-lock panic; write a sentinel through `*save_rsp_to` and assert it lands in the discard word.
  - `test_save_owner_zero_bounds_fail_closed` — non-null `save_rsp_to` with `base==0 || top==0` (both variants), runner change -> discard word, never passthrough, count/record.
  - `test_save_owner_matching_window_untouched` — arm whose window contains the live RSP (use current SP or a stack-range covering it) -> `save_rsp_to` unchanged, count delta 0 (legitimate save preserved, including harness boot-stack range case).
  - `test_save_owner_discard_idempotent` — arm already at discard word -> no rewrite, count delta 0.
  - `test_save_owner_restore_percpu` — `capture_percpu`/`restore_percpu` round-trip carries `save_stack_base/top`; mismatched restored window vs restored current's saved RSP re-points AP slot to that CPU's discard word; null save -> no-op; invalid/absent restored current -> fail closed on non-null save.
  - `test_save_owner_clear_zeros_bounds` — `clear_pending_switch_atoms` and `clear_switch_globals` zero base/top with the arm; generation bumped last (existing ordering asserts intact).
  - Per-arch coverage: same tests compile/run arch-neutral (no asm); aarch64/riscv64 `smp_sched` class legs exercise the hook on the real paths.
  - Existing fixture caution (QE): tests that store `save_rsp_to` directly (`test_preemption.cpp:349/437`, `test_atomic_context_switch.cpp:58/150/172`, `test_scheduler.cpp:1293-1299` stub) now see fail-closed discard on a later runner change unless they publish bounds; update fixtures on `testbed` (dev does not edit test files on `main`).
  - QE verification of snapshot size chain: `test_isolate.cpp` offsets derive from `sizeof(SchedPerCpuPod)` (199-205); confirm total snapshot buffer sizing covers the +2 arrays and `s_verify_pod` (3267-3281) still passes.
- **Local class order (x86_64 debug, one class at a time, append a history row after every run via `test_history.py` per AGENTS.md):** `core_sched` -> `smp_sched` -> `ipc` -> `selftest`. Then build/link all three arches (`tools/meson/build.sh --arch <arch>`), and run `smp_sched` on `aarch64` and `riscv64` for the arch-neutral hook parity (known off-x86 baseline timeouts tracked separately; record STATUS rows, never invent TIME).
- **Station acceptance (KVM, per r4):** repeated `smp_sched` runs on the station to confirm the I3 corruption/panic signature no longer reproduces, then the 45+45 acceptance via the station scripts used for #718 (`run_718_station.sh` + `wait_station.sh 718`) with raw serial captures; post tally/evidence on #718.
- **Existing classes to run (rationale):** `core_sched` (set_current/switch paths), `smp_sched` (AP current writers, restore_percpu), `ipc` (deferred arm + deny-and-rearm save path), `selftest` (CI gate, snapshot/restore and harness boot-stack paths).

## SIL 3 / SAFETY RISKS

- [S1] **Wrong window re-points a legitimate save to discard**, losing a task's saved RSP on its next dispatch — mitigation: single `stack_window_of` helper shared by publisher (both arm sites) and the x86 load-bounds helper; reader order ACQUIRE save then relaxed bounds paired with publisher RELEASE fence; QE test `test_save_owner_matching_window_untouched` pins the pass direction (including harness boot-stack range); misclassification affects only the destination of a save whose runner no longer matches, and the event is counted/recorded.
- [S1] **Runner-cache writer missed** (stale arm survives a runner change into a foreign TCB) — mitigation: hook placed inside the low-level primitive `set_current_ptr` (covers `set_current`, `set_current_task`, `set_current_index`, registry/lifecycle/idle/reconcile writers by construction) plus explicit per-slot call in `restore_percpu`; writer enumeration in step 11; `on_context_switch` is post-apply with arm consumed.
- [S1] **Weak-arch ordering**: bounds observed after an old save pointer or vice versa — mitigation: documented publish order base/top -> RELEASE fence -> save_rsp_to RELEASE, reader order save ACQUIRE -> base/top relaxed; all new accesses atomic builtins only (no plain/atomic mixing, §11.6).
- [S2] **Same-CPU trap between cache store and hook** saves through the old target — mitigation: `set_current_ptr` holds `arch::IrqGuard` across the store and hook; hook takes nested guard; remote slots only touched under quiesce.
- [S2] **Zero-bounds passthrough** would allow an unvalidated foreign save — mitigation: `base==0 || top==0 || base>=top` on a non-null non-discard save is treated as mismatch (fail closed -> discard), pinned by `test_save_owner_zero_bounds_fail_closed`; already-discard destination short-circuits so no spurious count.
- [S2] **`restore_percpu` remote slot has no live RSP** — mitigation: candidate RSP is the restored valid current's saved context RSP (`task_stack_ptr`), or 0 -> fail closed when the restored current is invalid; arms restored from the same pod are window-consistent; QE test covers both directions.
- [S2] **Snapshot pod growth changes layout/size** — mitigation: both atoms captured/restored with the arm; offsets in `test_isolate.cpp` derive from `sizeof(SchedPerCpuPod)`; QE verifies total size chain and existing pod assertions.
- [S2] **Counter/H2 record on hot path** — mitigation: `H2_REC` compiles out unless `CONFIG_DEBUG_IPC_SCHED`; counter is one relaxed atomic fetch-add (bounded, no lock/log/I/O); no formatted logging in the hook (INV-SCHED-LOCK-BOUND).
- [S3] **Debug/release divergence** — mitigation: re-point control flow unconditional; only ring/debug visibility differs (§6 rule).
- [S3] **FP-freedom / WCET of runner writers** — mitigation: hook is integer-only C++ (no asm change, no FP; aarch64 general-regs gate still applies), bounded fixed loads + at most one store; arch tests and existing no-kernel-FP build gate cover it.
- [S3] **Direct test writes to `save_rsp_to` without bounds** now divert to the discard word — mitigation: documented QE fixture updates on `testbed` for `test_preemption.cpp`, `test_atomic_context_switch.cpp`, `test_scheduler.cpp` direct-store sites.

## OPEN QUESTIONS

- none
