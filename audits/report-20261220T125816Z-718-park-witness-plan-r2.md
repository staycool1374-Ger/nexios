# PLAN RE-AUDIT #718 — park-witness (r2) — 2026-12-20T12:58:16Z

Artifact: `audits/plan-718-park-witness.md` (r2); branch `fix/722-scheduler-discipline`; HEAD `7db7ce0a9` (+ uncommitted worktree). Scope: verify r1 resolutions + new S1/S2 only.

## FINDINGS

- **[S2] Operative PROBLEM still asserts the retracted hypothesis and the wrong IF=0 story.** Plan :70-78
  is unchanged: "park executes inside the timer ISR … sleeps forever, matching both HMP captures
  (IF=1 at the hlt; IF=0 if sampled between cli and sti)". Contradicts the r2 resolution (:12-16,
  :31-35) and the tree gates (`scheduler_tick.cpp:1629` bit 4, `:1633` bit 5; hook
  `global_state.cpp:1857-1866` requires `isr_nesting_own()==0||in_syscall` and IF==1). S2-1/S2-3
  fixed only in the appendix; the executable body still instructs the retracted shape.
- **[S2] Operative decision rule (:99-101) is still the r1 non-decisive one.** "serial ends with
  `[PARK]` lines proves the park-in-ISR wedge" is satisfied by any healthy entry; it contradicts
  the debounced rule at :23-30. S2-2 unresolved in DESIGN.
- **[S2] `deadline=<MSR 0x6E0 != 0>` is unsound and ungated.** (i) RDMSR 0x6E0 needs
  `APIC::has_tsc_deadline()` (`apic.hpp:53`) around it — otherwise #GP on bus-clock/periodic CPUs
  (`apic.cpp:380-390`); (ii) the MSR holds the last *written* deadline. `set_timer_oneshot` zeroes
  `periodic_ns_` (`apic.cpp:413`) and `timer_start()` no-ops (`:464`), so after a `Timer::oneshot`
  (`timer.cpp:392-395`) the tick is never re-armed yet the MSR is non-zero for the just-fired
  deadline — exactly at a park inside/before an ISR the field reads 1 while disarmed. Log
  `armed = deadline != 0 && deadline > arch::rdtsc()` (and `is_timer_active()`); only `armed==0`
  is conclusive.
- **[S2] Rollback still destructive to the 3 uncommitted I2 hunks in the same file.** `git diff
  src/kernel/task/scheduler_tick.cpp > /tmp/witness.patch; git apply -R` (plan :124-126) captures
  `scheduler_tick.cpp:89-92`, `:1329-1332`, `:1566-1569` (`smp_phase(1/2/9)`, `g_bsp_tick_seq`)
  together with the witness hunks; `-R` deletes all of them — ":125-126 I2 hunks stay" is false.
  The whole-file diff at :37 would additionally revert the 8 probe files. Use a pre-witness
  snapshot (copy file, or `git diff -- <file> > /tmp/pre.patch` BEFORE editing) and restore from it.
- **[S3] Guard mismatch.** Step 1 (:118-119) says `CONFIG_DEBUG` only; :46-47 requires
  `CONFIG_ARCH_X86_64 && CONFIG_DEBUG` on def and call sites. Align (QemuDebugcon/Serial::puts
  need the x86 include under the arch guard).
- **[S3] Candidate (a) mechanism not named.** `set_timer_oneshot`/`Timer::oneshot` (`apic.cpp:413`,
  `timer.cpp:394`) is a concrete disarm path; name it and its observable (`armed==0`,
  `is_timer_active`).
- **[S3] "matching both captures"** leftover (:77-78) must go; IF=0 capture belongs to the existing
  `[HLTP]` probe (`io_impl.hpp:318-323`, `scheduler_debug.cpp:489-509`) per :31-35.

## CHECKS SUMMARY

1. Candidate set (a)/(b)/(c): coherent; `isr`/`lk`/`exit` discriminate (a) vs (b) vs gate-bypass; (c) rests on HMP LAPIC state — OK. Operative decision rule still old — S2.
2. MSR 0x6E0 on x86_64/CONFIG_DEBUG: safe only with `has_tsc_deadline()` guard; `!=0` not meaningful as "armed" — S2.
3. Rollback: not witness-hunk-only for scheduler_tick.cpp I2 hunks; whole-tree variant worse — S2.
4. Guards: stated at :46-47, contradicted at :118; bound 1+5+1 OK; INV-P5 after `arch::cli()` OK.
No NEW S1 found.

## REQUIRED PLAN CHANGES

1. Rewrite PROBLEM :65-81: drop the ISR-park hypothesis and the "between cli and sti" IF=0 claim; state the park is IF==1 and the IF=0 capture is the `[HLTP]` site.
2. Replace :99-101 with the debounced rule (:23-30): last lines = same-park hlt100(n>=100) no exit; isr>0 (tripwire), isr==0&&lk>0 lock starvation, armed==0 disarmed timer, no park open -> HMP LAPIC.
3. Fix timer field: `has_tsc_deadline()`-gated RDMSR; log `armed = deadline>rdtsc()` and `is_timer_active()`; name the `periodic_ns_=0` disarm path.
4. Rollback: snapshot scheduler_tick.cpp before editing and restore from the snapshot (no reverse of a diff that contains I2 hunks).
5. Unify guards `CONFIG_ARCH_X86_64 && CONFIG_DEBUG` in step 1.

DECISION: REJECTED
