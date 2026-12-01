# PLAN: #641 v2 addendum — BSP SSIE enable (rv64 direct-switch apply line)

Addendum to `audits/plan-641.md` (v1 APPROVED; Fix A rebase implemented in-tree,
TEMP census still present, not yet audited/committed). v1 was necessary but not
sufficient: the rebase flattened nesting to 1,1,1 and armed_delta rose 0->1966,
yet the bench slope stayed 300 because the apply *trap* can never fire on UP
rv64 (live TEMP evidence: sie_ssie=0, sie_stie=1 on every try_direct_switch
call). Per-hop latency medians 6/12/18/24 are bit-identical pre/post fix — every
arm still waits for the next timer tick.

## AFFECTED FILES
- `src/kernel/arch/riscv64/interrupt_controller.cpp` — named sie bit constant +
  extend the single RMW at :75 with SSIP; comment records the M3 dependency.
- `docs/specs/irq-early-init.md` — the ONE documentation home: rv64 row in §2
  and one sentence in §1.
- (v1, already in tree, unchanged by this addendum) `syscall_entry.S` rebase +
  comments, `cpu_context.hpp` contract, `irq-preemption-contract.md`
  INV-NEST-2, `test-harness.md` §5.2, `irqguard-ledger.md`.
- NOT touched: any x86_64/aarch64 file, any test file, `task.hpp` /
  `scheduler.hpp` (no new field, no size delta), `sched_trigger.hpp` (already
  correct), `timer.cpp`, `smp.cpp`, `syscall_entry.S` (routing already
  complete).

## INVARIANTS & CONCURRENCY BOUNDARIES
- INV-SSIE-1 (new): on rv64 the BSP unmasks `sie.SSIP` before any code path can
  publish a direct-switch arm. BOOT_ONLY, one idempotent RMW, behind the
  `g_plic_initialized` latch.
- INV-SSIE-2: `sip.SSIP` has exactly one kernel setter
  (`sched_apply_trigger`, `sched_trigger.hpp:60-61`) and one clearer
  (`handle_plic_trap` code==1, clear-first,
  `interrupt_controller.cpp:157`). A trap with an empty mailbox is a no-op: no
  count, no task-state change, no re-assert.
- INV-SSIE-3: the line enable changes no depth/guard contract — trap entry masks
  SIE before touching state (`syscall_entry.S:62`), INV-NEST-2 rebase
  untouched, no lock taken on the SSIP path, and `storm_gate` is PLIC-ID keyed
  so it is not engaged by a core-CSR line.
- INV-4b preserved: no new lock or park on the trap path; `handle_sswi_ipi` is a
  single atomic exchange + three flag tests (`smp.cpp:345-358`).
- Snapshot: `sie` is a per-hart CSR, absent from `TaskFields` and from every
  capture/restore path (grep-verified: no sie writer in `test_isolate`) — no
  rewind obligation; the enable survives snapshot cycles by construction.
- TCB budget: zero delta (no field added).

## STEP-BY-STEP CHANGES

0. **Placement decision (recorded, no code): ArchInterruptController::init.**
   - *Ownership:* the in-tree convention is feature-owner-enables-its-line —
     PLIC/SEIE in `IC::init` (:75), timer/STIE in `Timer::set_frequency`
     (:91-95), IPI/SSIP in smp AP bringup (:585-591). On the BSP there is no
     IPI-module boot hook (`smp::bring_up` early-returns without a DTB at
     :363-368; the M3 trigger is a header-only inline with no init), so
     `IC::init` is the only guaranteed, latch-guarded, pre-scheduler site that
     enables S-mode core-CSR lines.
   - *Boot order (verified):* `early_irq_init` = IDT::init -> IDT::load (stvec
     live, `idt.cpp:34-37`; `boot.S:229-232` earlier still) ->
     ArchInterruptController::init -> asid/fpu -> Timer::init/calibrate. The
     vector is installed before the line is unmasked; `sstatus.SIE` is still 0,
     so even a stale pending SSIP cannot trap until the scheduler enables SIE,
     and no arm can exist before tasks run.
   - *Clobber check (exhaustive over `src/`):* exactly three `sie` writers —
     IC:75 (csrs RMW), timer:95 (csrr -> OR bit5 -> csrw, RMW, preserves unknown
     bits), smp:590 (csrr -> OR bits1|5 -> csrw, AP only). No wholesale
     `csrw sie` with a computed constant and no `csrc sie` anywhere;
     `percpu_init_bsp` never writes sie. The bit therefore survives
     `Timer::init`/`calibrate` and every later re-init.
   - *Rejected:* timer site (feature mismatch; `set_frequency` is re-invoked on
     frequency change and by AP bringup, and the AP path sets SSIE itself — proof
     it is not timer-owned). *Rejected:* dedicated new site (new boot-order
     obligation, no latch, no guaranteed call point).

1. `interrupt_controller.cpp`: add TU-local
   `constexpr uint64_t kSieSsip = 1ULL << 1;` beside the existing PLIC constants,
   and extend the existing single `csrs sie` at :75 to `kSieSeip | kSieSsip` —
   one instruction, no enable window between bits. Extend the comment: SSIP is
   the M3 self-trigger apply line (`sched_trigger.hpp:60-61` sets it); the
   enable must precede any arm; this is a core-CSR line, not a PLIC source, so
   the :63-66 "lines stay disabled / no unsolicited delivery" rule for PLIC
   lines is unaffected. Note this function is globally latched, which is why APs
   keep their own RMW (:585-591); both forms are idempotent.

2. *(recommended, debug-only)* first-arm canary: in `try_direct_switch`, next to
   the existing `CONFIG_DEBUG` `ds_attempted_` counter, read `sie` once
   (TU-local `static bool` guard, so one predictable branch after the first
   call) and warn once if SSIP is clear. Converts a future regression from a
   silent 300-slope into a loud line. If the reviewer prefers zero debug code on
   that path, drop this step — nothing else depends on it.

3. `docs/specs/irq-early-init.md` (single home): §2 rv64 *Controller* row gains
   "SSIP (S-soft — M3 direct-switch apply line)"; §1 gains one sentence: "The
   core-CSR line enables installed here are BOOT_ONLY and precede the scheduler,
   so no direct-switch arm can be published with the apply line masked." No
   duplicate in timer docs; `irq-preemption-contract.md` INV-NEST-2 stays
   depth-only and unchanged (one place per fact).

4. Strip the TEMP-641 census (entry census ~`scheduler_switch.cpp:1170-1185`
   and refuse-site census ~:1199-1212). Keep the `sie_ssie` read only for the
   evidence run, then revert. Final diff must contain no `TEMP-641` text (grep
   gate before hand-off).

5. No other change. Explicitly untouched: `sched_trigger.hpp`
   (`csrs sip, 1<<1` already correct), `syscall_entry.S` (cause routing
   complete: :150-197 dispatch, :252-256 depth==1 apply, :259-271 nested
   allowlist, :462-478 saturating tail), `smp.cpp`, `timer.cpp`,
   `.Ltrap_park` (:546-555).

## TEST STRATEGY
- *Primary gate, rv64 debug bench:* `slope_x100 < 100` AND `armed_delta > 0`
  (expect ~2k) AND `unmarked == 0` — the full gate, not a subset. Record
  per-hop latency medians pre/post; they must collapse from 6/12/18/24 into one
  band.
- *TEMP evidence run (revert after):* `sie_ssie == 1` on every
  `try_direct_switch` call; the three call sites (`ipc.cpp:1178`, `:1414`,
  `:1572`) all benefit.
- *No-regression, rv64 debug:* `ipc`, `ipc_core`, `core_sched`, `hal`
  (extra trap source on hot paths), then rv64 release `run_all_classes` (the
  enable is unconditional, so release must be covered).
- *Untouched-arch proof:* x86_64 + aarch64 bench + `ipc_core` field-identical to
  a pre-change capture with identical build flags; the diff must not touch those
  trees.
- `check-style` Errors 0.
- *QE stubs proposed* (dev lane writes no tests): (a) an SSIP trap with an empty
  mailbox leaves oracle counters and task state unchanged; (b) `sie.SSIP` is
  still set after a snapshot restore cycle.
- History rows auto-appended; final diff contains no test files.

## SIL 3 / SAFETY RISKS
- [S1] Unmasking a line the BSP never took introduces trap entry in contexts that
  never saw one — mitigation: single Direct-mode stvec entry
  (`boot.S:229-232`, `idt.cpp:34-37`), exhaustive cause dispatch (:150-197),
  clear-first then mailbox drain, empty-mailbox no-op, entry masks SIE before
  any state change (:62), and a gate requiring `armed_delta > 0` with
  `unmarked == 0`.
- [S2] Firmware SBI-SSIP storm with no rate limiter — the code==1 path has no
  `storm_gate` (unlike code==9 at :177-183). Mitigation: on a single-hart UP
  image the kernel is the only `sip` bit-1 writer (grep-verified), each trap
  consumes by clear-first, and the handler is O(1) with no spin, so no
  self-propagation; residual is firmware behaviour, out of scope for QEMU virt —
  file a follow-up to rate-limit code==1 when a HW target appears.
- [S2] Timing perturbation of hot classes from extra traps — mitigation: run
  `ipc`/`ipc_core`/`core_sched` on debug and release; the tick-path fallback
  keeps today's behaviour if an apply is missed, so the failure mode is "no
  gain", never a stall.
- [S2] One expected spurious trap at first enable if firmware left `sip.SSIP`
  set — mitigation: documented expect-once for the evidence run; empty-mailbox
  no-op; assert no counter or task-state delta.
- [S3] AP double-enable — `IC::init` is globally latched (:60-62) so APs never
  reach it; their own RMW (:585-591) already sets bit 1; both forms idempotent
  (state it in the comment).
- [S3] Snapshot rewind of `sie` — per-hart CSR, not in `TaskFields`, absent from
  all capture/restore paths; nothing to rewind; the BOOT_ONLY latch keeps it set.
- [S3] `g_plic_initialized` is global rather than per-hart — correct today
  because APs self-enable, but must stay documented if AP bring-up ever calls
  `IC::init` on a hart that skipped :585-591.

## V1 PIECES UNCHANGED (explicitly retained)
- Fix A rebase: `isr_nesting_depth = 1` between the arm clear (:363) and the
  re-derive block (:376), committed path only (`gen_skip` :400-415, `abort`
  :417-429, defer `a0==2` :338 all excluded).
- INV-NEST-2 as written in `irq-preemption-contract.md:69-74` and its
  consequences (`g_depth_sat` expected noise; abandoned frames never leak).
- All v1 documentation edits (`cpu_context.hpp` contract, `syscall_entry.S`
  :219-238 / :462-478 comments, `test-harness.md` §5.2 state line,
  `irqguard-ledger.md` class-A row).
- Zero x86_64/aarch64 edits; zero test-file edits; no new C++ store for depth;
  the 8c contingent seam stays dormant and non-default.
- The v1 evidence-gating table (V-A / V-A2 / V-B) and the side-condition census
  with its two filed follow-ups (stale `SyscallTrapScope`, M3 production
  reachability from syscall context).

## OPEN QUESTIONS
- Step 2 canary: keep the debug-only first-arm `sie` read (recommended) or drop
  it? Default: keep.
- If the gate still fails with SSIE enabled and `armed_delta > 0`, is the next
  move the already-filed M3-reachability re-scope or a v3? Default: stop and
  escalate with per-hop latency evidence — do not stack a third mechanism.
