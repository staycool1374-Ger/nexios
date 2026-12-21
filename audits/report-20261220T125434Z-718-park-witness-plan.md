# PLAN AUDIT #718 — park-witness (r1) — 2026-12-20T12:54:34Z

Artifact: `audits/plan-718-park-witness.md`; branch `fix/722-scheduler-discipline`; HEAD `7db7ce0a9` (+ uncommitted worktree).

## FINDINGS

- **[S2] Hypothesis contradicted by the tree's park admission gates.** Plan :27-29 says
  `resched_park_until_dispatched` is reachable from inside the timer ISR via :1956/:1763 — it is not.
  Timer vector is a 0x8E interrupt gate (`hal/idt.cpp:66`; SYSCALL/BP 0xEE also interrupt gates),
  stub never `sti`s (`isr_stubs.asm:135-170`), tick lambda never `sti`s (`hal/timer.cpp:118-150`),
  so IF==0 throughout the timer ISR. `resched_park_gate_base` denies at `scheduler_tick.cpp:1629`
  (bit 4 `isr_context_park_denied(entry_if)`) and :1633 (bit 5 `!entry_if && !in_syscall_trap_level`),
  so no park candidate; `lockpark_service_hook` (`core/global_state.cpp:1857-1866`) requires
  `isr_nesting_own()==0 || in_syscall_trap_level()` AND `interrupts_enabled()` → `None` in ISR.
  Plan must retract or restate the hypothesis and name an observable that could prove it.
- **[S2] Witness lacks the decisive discriminator; decision rule non-decisive.** Plan :43-54 logs
  only entry `if=`; task-context parks are also IF==1 (HMP IF=1 capture is equally consistent).
  `[PARK] enter` fires on every healthy park; no exit marker; "serial ends with [PARK] => confirmed"
  is satisfied by a healthy entry followed by a stall elsewhere. Need `isr=<isr_nesting_own()>`,
  `lk=<scheduler_lock_depth_own()>` at entry, a `[PARK] exit` line (or reuse `park_trace_record`
  ReschedParkExit), and timer state (MSR 0x6E0 TSC_DEADLINE read == 0 ⇒ unarmed; else
  `timer_active`/LVT mask/TPR). Rule: last lines = same-park hlt100(n≥N) with no exit ⇒ isr>0
  confirms ISR wedge, isr==0 refutes it (points to timer disarm / lock starvation / TPR mask).
- **[S2] IF=0 capture explanation is wrong.** Plan :33-34 "sampled between cli and sti" cannot apply
  to a PC in `arch_hlt`: the park's hlt is preceded by `sti` (`scheduler_tick.cpp:1731-1732`), so
  its IF==1; the IF=0 capture is a different hlt site (idle/panic/other `cli;hlt`) and possibly a
  different stall. The worktree already carries a TEMP IF==0 `[HLTP] caller/isr/lk` probe
  (`hal/io_impl.hpp:319-327`, `scheduler_debug.cpp hlt_probe`) — the plan must reconcile and say
  which capture the witness targets.
- **[S2] Rollback is destructive to uncommitted work.** Plan :81 `git checkout -- src/kernel/task/scheduler_tick.cpp`
  discards the 4 uncommitted #718 I2 hunks in that file (`smp_phase(1/2/9)` + `g_bsp_tick_seq`),
  and the affected-files list ignores 8 uncommitted instrumented files in the worktree
  (`io_impl.hpp`, `scheduler_debug.cpp`, `scheduler_debug_internal.hpp`, `scheduler_smp.cpp`,
  `scheduler_registry.cpp`, `scheduler_switch.cpp`, `scheduler_queue.cpp`). Rollback must be
  witness-hunk-only (reverse patch / save-restore) and the plan must state the run builds over
  those probes (`[SMPTICK]`/`[HLTP]` interleaves on the same wires).
- **[S3] Competing wake source mis-modelled.** Plan :31-32 assumes no IPI while AP idle;
  `ap_tick` (`scheduler_smp.cpp:214`) drains the mailbox and `set_task_ready`
  (`scheduler_registry.cpp:582`) sends SCHED_VECTOR IPIs; a nested non-timer ISR inside a tick
  blocks switch-apply (`isr_stubs.asm:180-200`), so an IPI can wake hlt and still not escape —
  "sleeps forever" is too strong; log nesting in the line.
- **[S3] Plan hygiene.** "at most 5 lines/park" (:46) vs entry + 5 hlt100 = 6 — state concrete
  bound. `CONFIG_DEBUG` guard must wrap helper definition and call sites (release compiles the
  loop; pattern at :1701-1706). hlt100 output after `arch::cli()`, never between sti and hlt
  (INV-P5). TEMP x86-only guard `CONFIG_ARCH_X86_64 && CONFIG_DEBUG` acceptable for a reverted
  probe; state it and that aarch64/riscv64 build clean.

## CHECKS SUMMARY

1. Coherence: one-shot TSC-deadline re-arm only at lambda end confirmed (timer.cpp:145,149;
   apic.cpp:462-471), reschedule reachable from tick, but both park gates deny ISR context — S2-1.
2. Design/decision rule: bounded, direct-wire, no lock; non-decisive and missing isr/timer/exit — S2-2.
3. Competing wake: IPI nested-apply means wake ≠ escape — S3.
4. Missing/rollback/guards: rollback destructive — S2-4; guards/line bound/INV-P5 — S3. No NEW S1 seen.

## REQUIRED PLAN CHANGES

1. Correct coherence: cite bits 4/5 and hook IF==1 admission; refute statically or restate the
   hypothesis (task-context park + timer disarmed/lock-starved/TPR-masked, or gate bypass with
   IF==1+isr>0) and name its confirming observable.
2. Add witness fields `isr=`, `lk=`, TSC_DEADLINE MSR, a `[PARK] exit` line; debounce the rule on
   last hlt100(n) vs exit + isr.
3. Fix the IF=0 capture explanation; reconcile with the existing `[HLTP]` probe.
4. Make rollback witness-hunk-only; list the pre-existing uncommitted probes in the run.
5. State exact line bound, CONFIG_DEBUG/x86 guards on def+call sites, INV-P5 placement.

DECISION: REJECTED
