# Plan — #644: `in_syscall_trap_level()` cross-task false positive (planner v1, 2026-12-03)

## 0. Retrieval / evidence base
- graphify `query_graph("in_syscall_trap_level SyscallTrapScope park gate irq_guard isr_nesting consumers", depth=2)` — USED: fenced the reader set to the five call sites below plus `park_seam`; no asm/TU outside them. obsidian `search_vault("in_syscall_trap SyscallTrapScope park")` and `("isr_nesting trap level park deny")` — 0 matches, IGNORED (vault has no note for this marker); in-repo evidence used instead: `audits/report-20261115-545-cycB.md:6` (migration S3), `audits/design-review-583-r1.md:12`, #641 comments (TEMP census "nest=1,2,3 trap=1 depth=0", "waiters parked inside their own syscall trap").
- Read: `arch/hal/irq_guard.hpp:20-216`, `core/global_state.cpp:100-129,1640-1698`, `kernel.cpp:2760-2930`, `sync/park_lock.cpp:130-229`, `sync/irq_contract.hpp:18-96`, `sync/irq_contract.cpp:1-149`, `task/scheduler_tick.cpp:1520-1589`, `task/scheduler_switch.cpp:1150-1229`, `task/scheduler_integrity.cpp:274-432`, `arch/cpu_context.hpp:90-113`, `arch/riscv64/syscall_entry.S:150-509`, `arch/x86_64/isr_stubs.asm:26-530`, `arch/aarch64/{syscall_entry.S,hal/percpu.cpp}`, `task/task.hpp:1312,1595-1599`, `test/test_park_seam.cpp:20-139`, `prompts/CODING_STYLE.md:233-282`.

## 1. Objective
Make `arch::in_syscall_trap_level()` return true only for the task that actually entered the syscall trap on this CPU. Today the marker is per-CPU and cleared only at trap exit (`irq_guard.hpp:205-208`), so a task parked inside a trap (recv hlt-loop, frame live) leaves it set for an unbounded time, and the only discriminator is integer equality of the ISR nesting counter (`:71-72`) — not an identity. Any later or foreign context on the same CPU whose nesting happens to equal the recorded entry depth reads true.

## 2. Mechanism verdict (confirmed in-tree)
### 2.1 Lifetime is unbounded and can outlive the task
`SyscallTrapScope` is a stack object in `syscall_handler` (`kernel.cpp:2898,2904`); its dtor is the only clear (`irq_guard.hpp:205-208`). A task that parks inside the trap keeps that frame live, so the flag outlives the task's residency. Worse: a task terminated while parked in a trap is reaped without unwinding, so the dtor **never runs** and the slot stays set for the rest of the boot until another trap entry on that CPU overwrites it. The "a stale set is inert: task context runs at nesting 0 which never equals a trap entry ≥ 1" claim (`:58-61`) is the load-bearing false assumption.

### 2.2 Nesting equality is not an identity key — per-arch window
Entry depth recorded at `irq_guard.hpp:203` = `isr_nesting_own()` at ctor; reader compares the same counter later (`:72`). That key is arch-dependent and co-matches foreign contexts:

| arch | recorded entry depth | reader contexts that match | false-positive window |
|---|---|---|---|
| x86_64 | ≥1 (stub inc `isr_stubs.asm:128`, dec `:530`, rebase `:418-421`) | every hardware IRQ delivered from task context (nesting 1) | **all depth-1 ISRs while any trap scope is live on the CPU** — high frequency, not a narrow race |
| aarch64 | **0 always** — no counter maintenance anywhere (`syscall_entry.S:55-61` no inc; `hal/percpu.cpp:28-39` "verify-only … reads 0") | every context on the CPU: task, ISR, boot | **100 %** of reads while the flag is set; #583's IF carve-out is the only remaining cover |
| riscv64 | ≥1 (`syscall_entry.S:159-163`), rebased to 0-incoming by #641 (`:378-388`, dec `:476-496`) | depth-1 IRQ from task context; any stale/baseline carry equal to the recorded depth (pre-#641 aggregate carry made nest 1,2,3 all matchable — #641 census) | small post-#641, wide pre-/on-carry |

### 2.3 Consumer impact (direction of the false positive)
- `arch::isr_context_park_denied()` (`irq_guard.hpp:92-95`) ← `sync::deny_reason()` (`park_lock.cpp:198`) and `resched_park_gate_base()` bit 4 (`scheduler_tick.cpp:1556`): the trap term removes a conjunct ⇒ **deny NARROWED (fail-open)**. A real ISR at the recorded depth stops being classified IsrContext. Residual guard: the `!interrupts_on` conjunct (ISRs never re-enable IF — #583 enumeration) still denies the park.
- `resched_park_gate_base()` bit 5 (`scheduler_tick.cpp:1558`, `!entry_if && !in_syscall_trap_level()`): the trap term is the *only* way to clear this bit inside an IF==0 context, so a false positive deletes an independent fail-closed deny bit. Masked by bit 4 today, still a defense-in-depth loss.
- `irq_contract::classify()` (`irq_contract.hpp:37-48`) → `check_wait_ctx` C1 (`irq_contract.cpp:88-92`) and `check_block_store` C1 (`:108-126`): Isr/Task mislabeled **SyscallTrap ⇒ C1/C2 enforcement suppressed** (pure evidence loss; default policy `CONFIG_IRQ_CONTRACT_ASSERT==1` = warn-once, policy 2 would halt on a real violation).
- Five-term park discriminator (`global_state.cpp:1677-1687`, `(isr_nesting==0 || in_syscall_trap_level())`): **admission WIDENED** — the trap term bypasses the "ISR-ish" term for any nesting!=0 context. Remaining nine conjuncts (IF==1, guard depth 0, spinlock 0, tick Hz, cur valid/non-idle/BLOCKED, cur==latched, generation) still gate it.
- Test seam (`test/test_park_seam.cpp:48,102`, QE-owned): the "not in a syscall-trap level" conjunct becomes precise; seam windows can flip open where they previously closed.

## 3. Candidate shapes
**A — task-tagged per-CPU slot (recommended).** Ctor records the trapping TCB pointer + its `generation` (`task.hpp:1312`) beside the flag/nesting; reader additionally requires `current == tag && current->generation == tag_gen` (magic-checked, fail-closed). Dtor clears only if the slot still carries its own tag.
+ Fixes all three arches, including aa64's degenerate 0==0 match; SMP-shaped (per-CPU slot, `% CONFIG_MAX_CPUS` unchanged); closes the #545-cycB migration S3 as a side effect; matches CODING_STYLE §12.2 (generation-tagged stored pointers); no TCB/asm/switch-path change; no debug/release divergence.
− One tag per CPU = "most recent entrant", so a *resumed* parked scope whose tag was superseded reads false (fail-closed: park-in-place denied → tick path). x86_64/rv64 already read false in that shape post-#641 (nesting 0 vs entry ≥1) ⇒ no regression; aarch64 reads true today ⇒ aa64 admissions narrow, must be measured.
S-impact: removes the S2 false positive on every arch; converts one class of reads to fail-closed deny; generation kills the reaped-in-trap pointer-recycle S1.

**B — clear on deschedule, re-set on resume.** Exact per-execution-context semantics, but needs a resume hook in all three trap tails (`isr_stubs.asm`, `riscv64/syscall_entry.S`, `aarch64/vectors.S`) plus every deschedule site (park window, `try_direct_switch`, tick arm, terminate). Any missed resume path makes the flag false everywhere ⇒ over-denial and hlt-loop exemption loss (S1 stall class). Asm edits on three arches is the highest-risk surface in this area (#641 shows how subtle those tails are). **Reject.**

**C — per-task storage in the TCB.** Zero cross-task leak by construction and migration-exact, but the TCB is at the pool-class ceiling (x86_64 8064/8192, `task.hpp:1595-1599`; #641 already ruled out TCB fields) and it adds create-zeroing, reaped-in-trap lifetime, `test_isolate` snapshot and `task_tcb_log` duties for the same defect. Larger blast radius, no safety gain over A. **Reject.**

## 4. Recommendation
**Shape A**, with three non-optional refinements:
1. **Owner-checked exit** — the dtor compares the slot's tag with the tag it captured at entry and never clears a foreign live scope (today's unconditional clear already stomps a newer scope on the same CPU, turning genuine trap-level reads false).
2. **Instantiate the scope after frame validation** — `kernel.cpp:2904` runs *before* `validate_trap_frame`/`trap_owner_trip`, which may `set_current_task(o.trapped)` (`scheduler_integrity.cpp:409-416`); tagging the pre-repair current would disable the trap level for the whole trap. Move the scope to after the block that ends `kernel.cpp:2926` (nothing between `:2904` and `:2926` reads the trap level — verified).
3. **Ordered, per-index atomic access** (CODING_STYLE §11.6): entry stores nesting → generation → tag, then flag with RELEASE; exit clears flag with RELEASE first, then tag/generation; reader loads flag with ACQUIRE. A preempting same-CPU ISR then sees either "not a trap" or a fully written tag.

Direction summary: every false positive is removed; the only new denials are fail-closed (foreign/superseded/resumed scopes), and the rv64 6-deep utrap census is what must be measured for cost.

## 5. Change list (kernel + docs only; no `src/kernel/test/` hunk)
1. `src/kernel/arch/hal/irq_guard.hpp`
   - Add `extern "C" uint64_t syscall_trap_owner[CONFIG_MAX_CPUS]` and `syscall_trap_owner_gen[CONFIG_MAX_CPUS]` beside `:62-63`.
   - Declare the one definition point: `uint64_t syscall_trap_enter() noexcept;`, `void syscall_trap_exit(uint64_t entry_tag) noexcept;`, `bool syscall_trap_owner_is_current(uint64_t cpu) noexcept;` (out-of-line: the identity check needs the TCB definition, the header must not).
   - Rewrite `in_syscall_trap_level()` (`:69-73`) as: flag (ACQUIRE) → nesting equality → `syscall_trap_owner_is_current(cpu)`.
   - `SyscallTrapScope`: ctor body `tag_ = arch::syscall_trap_enter();`, dtor `arch::syscall_trap_exit(tag_);`, private `uint64_t tag_ = 0;` (no alloc, no IF change).
   - Replace the `:50-73` doc block: tag semantics, why nesting equality is not identity (per-arch table above), single-tag limit + fail-closed direction, owner-checked exit, aa64 nesting vacuity, "no asm reader/writer of these symbols" (verified).
2. `src/kernel/core/global_state.cpp`
   - Define the two arrays next to `:117-118`; extend the `:114-118` comment (single definition point).
   - Add `namespace arch { … }` with the three helpers (place before `namespace kernel` at `:149`; `task.hpp`/`scheduler.hpp`/`irq_guard.hpp` already included): enter (captures `Scheduler::current_task()` ptr + `generation` with magic check, store order per §4.3), exit (tag==0 or slot tag != own ⇒ return; else flag=0 RELEASE, then tag/gen=0), owner_is_current (ptr == current, magic, generation).
   - Add the DEBUG-only evidence counter `gs::`-style TU-local `s_syscall_trap_stale_tag` bumped when flag+nesting matched but the tag did not (no gate may read it — `ds_*` precedent, zero behavior divergence).
3. `src/kernel/kernel.cpp` — move `arch::SyscallTrapScope trap_scope{};` from `:2904` to immediately after the validation block (`:2926`), one comment line citing the repair path. No other change.
4. `docs/specs/irq-preemption-contract.md` — new **INV-NEST-3**: trap level is owner-keyed (task pointer + generation) and nesting-matched; lifetime may span the task's residency and a reaped-in-trap scope never clears; per-arch window table; per-consumer direction; single-tag fail-closed limit.
5. `docs/specs/scheduler.md:137-145` — one clause: the trap-level conjunct is owner-verified (INV-NEST-3), stale per-CPU sets cannot admit a park.
6. `docs/specs/test-harness.md:212-262` — one sentence in §5.1/§5.2: the seam's trap-level conjunct is owner-keyed (predicate form unchanged).
7. `docs/irqguard-ledger.md` — class-A row next to `:167` (two extra per-CPU stores, no guard/lock, same-CPU-only writer, owner-checked clear).
8. Process: file a follow-up issue for "aarch64 never maintains `isr_nesting` (verify-first)" and cite it in the commit message; do **not** implement it here.

## 6. Invariants the implementation must hold
- INV-A: slot `[cpu]` is written only by the context executing on `cpu` (ctor/dtor); ordering per §4.3 ⇒ no observer sees flag=1 with a half-written tag.
- INV-B: exit never clears a slot whose tag is not its own.
- INV-C: the reader allocates nothing, takes no lock, writes no serial, and dereferences the TCB only after pointer equality with `current` (liveness by construction).
- INV-D: no new CONFIG gate on any behavioral path; no park-gate conjunct reordered or removed; no new `ParkDenyReason`.
- INV-E: single definition of the reader/predicate — `isr_context_park_denied` keeps calling `in_syscall_trap_level()` (no fork, #583 lesson).
- INV-F: per-CPU indexing stays `cpu_index() % CONFIG_MAX_CPUS` (single-hart today, SMP-shaped tomorrow); no cross-CPU write.

## 7. Verification matrix
Static: 3-arch build (`tools/meson/build.sh` / `make debug NO_LTO=1`), `make check-style` Errors 0, and a census proving the symbol set — `rg -n 'in_syscall_trap|syscall_trap_nesting|syscall_trap_owner' src/` must show only `irq_guard.hpp`, `global_state.cpp` (+ existing readers at `park_lock.cpp`/`scheduler_tick.cpp`/`irq_contract.hpp`/`kernel.cpp`), zero asm hits.
Runs (one row appended per run via `tools/meson/test_history.py`; runner: `python3 tools/meson/qemu_test.py --arch <a> --build <b> --class <c>`):
- x86_64 debug: `core_sync` (synchronization_sync + park_lock + resched_park: both predicate consumers), `core_sched` (scheduler groups + s582 park latch), `ipc`, `ipc_core` (6-deep utrap census / multiple live scopes), `ipc_blocking`, `bench` (direct-switch oracles + slope), `hal` (irq_guard/arch seam class), `smp` (per-CPU shape), `testrunner`.
- x86_64 release: `ipc` (debug/release divergence check; release subset by policy).
- station aarch64 debug: same list minus `smp`/`ipc_blocking` per policy — the aa64 narrowing case (no nesting counter) is the arch this fix changes most.
- station riscv64 debug: `core_sched`, `ipc`, `ipc_core`, `bench`, `hal`; capture the bench slope and require it to stay in the post-#641 band (16-ish, not 300) — tag-stomp narrowing would show up here first.
- Capture for the audit: `resched_park_denied_why` bits 4/5, `s_lockpark_pending`, `ds_armed`/`ds_refused_*`, `irq_contract` C1/C2 counters (warn-once dmesg) and the new stale-tag counter, before/after per class.
Flake rules: any park/ipc failure is re-run on the identical binary before a hypothesis (no stacking); TIMEOUT/PANIC in `ipc_core`/`elf_loader`/`all` is the known H2 deferred-switch family (BUGS.md) only with a serial trace proving that shape; x86_64 `ipc` flakes under host load are green-on-identical-rerun by precedent (#641). A newly tripped C1 is a genuine pre-existing finding — report it, never silence it by widening the predicate.

## 8. Rollback
Single commit, no persistence, no ABI/TCB/asm change; arrays are statically zeroed and re-derived per trap entry, so `git revert <sha>` restores the exact prior behavior with no state migration. If the narrowing turns into a measurable park regression (rv64 bench slope or aa64 class counts), revert and report — do **not** split the predicate per consumer or per arch (that is the #583 defect class).

## 9. Non-goals
- #627, #645, #655, #656 untouched.
- No aarch64 nesting-counter maintenance (tracked follow-up, §5.8); aa64 ISR safety keeps resting on the IF==0 conjunct, documented.
- No rework of the other nine conjuncts of the `global_state.cpp` discriminator, of `classify()`, of the park/direct seams, or of `try_direct_switch`.
- No `src/kernel/test/` hunk (QE owns park-depth tests); the dev deliverable is production code + a QE handoff note with the stub list: (1) `park_trap_scope_identity_cross_task` (foreign task context on the same CPU reads false, trapping task reads true), (2) `park_trap_scope_exit_owner_check` (superseded tag is not cleared by the older exit), (3) `park_trap_scope_reaped_in_trap` (terminated-in-trap slot does not match a recycled TCB address). No `test_expected_counts` row changes from this fix.

## 10. Open questions
none — every step above is decidable without a further architectural choice.
