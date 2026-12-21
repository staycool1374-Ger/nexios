# Scheduler Invariant Remediation Plan — Issues #722 and #718

Status: design and coding plan; Slices A-C are implemented on main; Slice D
is documentation/follow-up only (#723); FU-A (#734) and FU-D (#735) track
remaining enforcement and vector-allowlist work.

## r1 AUDIT FINDINGS - RESOLUTION (r2)

r1 audit: `audits/report-20261219T114515Z-722-remediation-plan.md`
(DECISION: REJECTED, 4x S2 + 3x S3).

- **[S2] Slice C hook-factoring unspecified / no-op at IF=0 callers.**
  RESOLVED: Slice C now specifies the exact local mechanism
  (`SchedulerLockGuard::unlock_defer_hooks()`; dtor runs the deferred hooks
  after the `IrqGuard` is destroyed, in reverse-declaration order) and drops
  the "preserve the console hook" claim: at IF=0 callers
  `console_flush_safe_point()` is a no-op by predicate
  (`defer_required()` rejects IRQs-off / IrqGuard / lock-held), so console
  bytes drain at the next genuine safe point. The default guard path is
  unchanged for the other 38 scopes.
- **[S2] Park hook can `sti()` inside the masked region.**
  RESOLVED: park service is deferred with the console hook and runs only
  after the arm is published and the `IrqGuard` restored; the ordering
  change (published arm + `force_apply=1` before park service) is stated and
  argued harmless (the hook re-validates everything; the arm is no longer
  at risk).
- **[S2] Slice D TSS premise contradicted by `elf.cpp:906`.**
  RESOLVED: Slice D no longer asserts a CPU0-gated TSS. It records the
  ungated exec site as a known cross-CPU `rsp0` hazard, requires the
  TSS-ownership question (shared BSP TSS vs per-CPU TSS) to be answered
  before any behavior change, and files it as a tracked follow-up. No
  `rsp0` behavior changes in this cycle.
- **[S2] Static scanner false negatives as a gate.**
  RESOLVED: §4 now requires per-root visited sets, an annotation table for
  ambiguous/multi-definition wrappers, an explicit depth bound, and an
  enumerated residual false-negative set before the scan is called a gate.
- **[S3] Slice A `ChargeStamp` marker / no-double-charge argument.**
  RESOLVED: the marker moves with the two calls and the argument is stated
  (neither `set_current` nor `restore_preempted_current` bills).
- **[S3] Slice B nested discard precondition.** Documented as an explicit
  precondition (per-hart discard word, not per-arm).
- **[S3] Slice C console ordering after `force_apply=1`.** Covered by the
  r2 Slice C text.


## 1. Purpose and scope

Issues #722 and #718 expose one scheduler failure family from two directions:

1. scheduler critical sections perform work that can be unbounded, blocking,
   cross-CPU, or externally observable while `scheduler_lock_` is held; and
2. deferred-switch state is distributed across arm, clear, apply, termination,
   and restore paths, so an exception path can leave state valid-looking but
   owned by the wrong operation.

The design target is not another site-specific gate. The target is two
mechanically reviewable invariants:

### INV-SCHED-LOCK-BOUND — bounded scheduler critical sections

While a `SchedulerLockGuard` owns `scheduler_lock_`, the protected region may
perform only bounded, non-blocking, scheduler-local operations. It must not:

- acquire or wait on another lock;
- perform wire, port, serial, framebuffer, or formatted logging I/O;
- allocate, free, park, sleep, wait, send an IPI, or synchronously call another
  CPU;
- apply a deferred switch or perform an actual context switch; the single
  bounded arm publication by `switch_to_task` (`INV-DS-12`) is the designed
  protocol and is allowed; or
- walk an unbounded task/EDF chain.

An operation that needs a potentially unbounded traversal must use a named
bounded budget or move the traversal outside the lock with identity/generation
revalidation.

### INV-H2-OWNERSHIP — one arm protocol and one operation owner

Every deferred-switch arm has one publisher, one generation, one target, and
one save-target policy. Clear, abandon, restore, and apply paths must consume
or invalidate that exact arm. No hart-global boolean may survive an abandoned
operation and affect a later termination. All clears continue to use
`clear_pending_switch_atoms(cpu)` with save-first ordering and the generation
release-RMW last.

These invariants refine, and do not replace:

- `scheduler.md` `INV-CLR-1`, `INV-CLR-2`, `INV-APPLY-1..4`,
  `INV-PARK-2`, and `INV-DS-10..12`;
- `ipc.md` §4 deferred-switch machinery;
- `irq-preemption-contract.md` `INV-C1`, `INV-LOCK-*`, and §8; and
- the #718 console deferral contract.

## 2. Evidence and retrieval disposition

### Repository evidence used

- The #722 static audit identifies the deferred-switch exception pattern:
  `set_current`, accounting before physical-owner resolution,
  `s_discard_armed`, the termination publish window, the TSS `rsp0` gate, and
  the depth-2 ISR vector whitelist.
- The current `SchedulerLockGuard` scan covered 39 guard scopes. The highest
  risk overlaps are `switch_away_from_terminating`, `try_direct_switch`,
  `Scheduler::on_tick`, `rate_monotonic_schedule`, `terminate_err`,
  `mailbox_drain`, `admin_resume_err`, `add_task`, `set_affinity_err`, and
  `balancer_tick`.
- GDB dynamic evidence posted to #722 confirmed accounting drift in
  `core_sched` (two physical-owner mismatches per run), observed the
  termination publish boundary with `IF=0`, found no existing-class trigger
  for `s_discard_armed`, and observed only depth-2 vectors `0xE0` and `0xE1`.
- The #718 station failure remains an unresolved SMP wedge: the BSP tick can
  freeze while scheduler state remains held. Earlier fixes removed individual
  I/O, leaf-lock, and arm/clear instances but did not enforce the shared
  invariant.

### Graph and vault retrieval

- Graph query used: scheduler, `switch_to_task`, clear/publish, physical RSP
  owner resolution, `TSS`, and cross-CPU scheduler paths. Used nodes and
  relationships connecting `Scheduler`, `switch_to_task`, `charge_exec`,
  `set_current`, `terminate_err`, `TSS`, `enqueue_ready`, and the H2 restore
  path; unrelated terminal and generic memory nodes were ignored.
- Obsidian searches used: `INV-CLR-1`, `INV-APPLY-1`, `scheduler_lock_`,
  `charge_exec`, and `s_discard_armed`. Used prior #718 plans and audit
  findings for clear/apply ordering, lock-held apply denial, and safe-point
  constraints. No vault note documents `s_discard_armed`; that absence is a
  design gap, not evidence that the flag is safe.

## 3. Concrete remediation slices

### Slice A — account the physical runner

**Problem:** `switch_to_task()` calls `charge_exec(*current)` and
`stamp_exec(next)` before the RSP-owner scan can replace `current` with the
physical runner. #722 dynamically observed `owner=1, current=12`.

**Design:**

1. Resolve the physical owner first.
2. Preserve the existing self-switch decision and accounting event semantics.
3. Move `charge_exec(*current)`, `stamp_exec(next)` and the
   `dispatch_step(ChargeStamp)` marker after owner resolution, but before the
   existing `current == &next` no-op return.
4. If owner resolution calls `set_current(*owner)`, retain all
   `INV-CLR-1/2` behavior and do not introduce a second arm clear.
5. Charge only the resolved physical runner; do not charge the stale
   `current_task()` cache.

**No double charge:** `set_current()` and `restore_preempted_current()`
contain no `charge_exec`/`stamp_exec`; `charge_exec` restamps the TCB it bills
and `stamp_exec` stamps the incoming one, so moving both past the owner
resolution bills the runner exactly once and stamps `next` exactly once on
every return path (including the post-resolution self-switch no-op at
`:589-597`, which now bills the runner before returning).
`idle_note_progress(next, ticks)` stays where it is (it depends only on
`next` and the tick, not on `current`).

**Specification update:** add an explicit physical-runner attribution rule to
`docs/specs/idle_monitor.md` §2.2 and cross-reference it from
`docs/specs/scheduler.md`.

### Slice B — remove hart-global discard state

**Problem:** `s_discard_armed[cpu]` is set by the discard variant, but an
already-published arm returns early after setting `force_apply`; the flag then
survives and can be consumed by a later unrelated termination.

**Design decision:** replace the persistent boolean with an explicit
save-target mode passed through the common termination-switch implementation.
The discard variant selects `SaveTargetMode::Discard`; the ordinary variant
selects `SaveTargetMode::TaskContext`. The mode is local to the invocation and
cannot outlive an early return.

Required behavior:

- an in-flight arm causes the discard invocation to set only the existing
  `force_apply` behavior and return;
- no discard mode is retained for a later invocation;
- the publish block selects the discard word only for the invocation that
  requested it;
- the generation, `save_rsp_to`, and `next_task_id` protocol remains unchanged;
  and
- the mode is represented identically on x86_64, aarch64, and riscv64.

**Precondition (explicit):** `s_discard_rsp[cpu]` remains one word per hart. A
nested discard-on-the-same-hart sequence would still clobber it; that is a
precondition of the discard mechanism, not something Slice B changes.

**Specification update:** add `INV-H2-DISCARD-1`: a termination save-target
selection is invocation-owned and must not be stored as a hart-global
pending flag.

### Slice C — close the termination publish window

**Problem:** `switch_away_from_terminating()` releases
`SchedulerLockGuard` before constructing the `IrqGuard` used by the publish
block. Current callers were observed with `IF=0`, but correctness depends on
that undocumented caller property.

**Design (r2, exact local mechanism):**

1. Extend `SchedulerLockGuard` with two opt-in methods; the default dtor path
   stays byte-for-byte the same for every other scope:
   - `unlock_defer_hooks()`: no-op unless `owns_`; clears `owns_`, decrements
     this CPU's depth, releases the lock, and sets `hooks_deferred_` (one-shot)
     instead of running the depth-0 hooks - it never unlocks twice;
   - the dtor keeps its existing `if (owns_)` block untouched and, after it,
     runs the deferred hooks (park latch, console safe point) exactly once
     when `hooks_deferred_` is set, clearing the flag first.
2. In `switch_away_from_terminating`, declare `arch::IrqGuard ig{}` inside
   the guard scope before releasing, then call
   `guard.unlock_defer_hooks()`, then publish using the existing publish
   block. C++ destroys in reverse declaration order: `ig` restores the
   caller's IRQ state first, then `guard`'s dtor runs the deferred hooks.
   The IRQ-off region is therefore the publish block only, not the whole
   lock scope.
3. Preserve the existing publication order: lock-captured TLS value,
   load-side publication, generation bump, save-target selection,
   `force_apply`.
4. **Console hook:** do not claim preservation. At IF=0 callers
   `console_flush_safe_point()` is a no-op by predicate
   (`defer_required()` rejects IRQs-off, `IrqGuard`, ISR and lock-held
   contexts), so pending console bytes drain at the next genuine safe point.
   The hook still runs at the dtor for IF=1 callers, now after
   `force_apply=1` and the published arm; the drain is bounded, lock-free
   and leaves the arm untouched.
5. **Park hook:** it runs after the arm is published and may `sti()` via
   `resched_park_until_dispatched`. That is harmless here because the arm is
   already published (no competing publish window remains) and the hook
   re-validates the parked runner; a retained latch is harmless.
6. Do not add a lock, allocation, logging, or a new lock rank.

The implementation must prove, over all callers (including the in-flight
early return), that no timer or nested ISR can publish a competing arm
between scheduler-lock release and the termination arm.

### Slice D — make the TSS contract explicit

**Findings:** the predicates at `scheduler_switch.cpp:877` and `:1179` are
`next.get_page_table() && CPU0`, not `next.is_user_ && CPU0`. Dynamic evidence
showed 1453/1636 dispatches were kernel tasks with non-null page tables and
updated `rsp0`; only targets with `page_table_ == 0` skipped the update.
`elf.cpp:903-907` additionally calls `set_tss_rsp0(tcb->kernel_stack_top)`
after `is_user_ = true` with **no CPU0 gate**, unlike the two switch sites and
`core/global_state.cpp:1504`.

**Decision for this cycle:** documentation, a contract test, and a tracked
follow-up - **no `rsp0` behavior change** (issue #730 later kept the
publish-time bind as the direct-probe contract and added apply-time rebind
plus non-commit/cancel restores so a deferred or cancelled arm never leaves
`TSS.RSP0` pointing at a foreign task's kernel stack; see
`per-cpu-smp.md` §3.4.8). The TSS ownership question (is the
`rsp0` written by an AP the BSP's shared entry stack, or does each AP's own
TSS consume it?) must be answered before gating or ungating any site: gating
`elf.cpp` could break AP user tasks if the AP TSS is the live one, and not
gating leaves a BSP entry-stack corruption if it is shared. The current
evidence (per-CPU GDT/TSS registration in `per-cpu-smp.md` §3.2 vs the
CPU0-gated rebind rationale at the switch sites) is contradictory.

Required documentation:

- state that the switch-site gate is page-table based, not user-flag based;
- state the CPU0 shared-TSS limitation and the ungated `elf.cpp` exec site as
  a known cross-CPU `rsp0` hazard with a tracked owner (issue filed by this
  cycle, with the shared-TSS + AP-has-no-TR evidence as its decision input;
  closure requires the shared-vs-per-CPU ownership answer);
- state why a kernel-only target with `page_table_ == 0` does not require an
  `rsp0` update (ring-0 same-privilege interrupts do not use it);
- add the rationale to `per-cpu-smp.md` beside the existing CPU0-gated
  `set_tss_rsp0` text.

## 4. Static enforcement slice

The enforcement pass runs on every `SchedulerLockGuard` scope and is wired
as a baseline-diff build gate (`tools/sched_lock_scan.py --gate
--baseline audits/sched-lock-baseline-722.txt`; classification in
`audits/sched-lock-classification-722.md`; hardening and the holder ring are
tracked in #734). It will:

1. identify the lexical guard extent with a brace-aware parser;
2. classify direct calls and known wrappers into:
   - allowed bounded scheduler-local operations;
   - forbidden blocking/I/O/cross-CPU operations; and
   - explicitly bounded operations requiring a named bound;
3. emit file, line, function, call, and reason;
4. resolve approved wrappers through a small, reviewed annotation table; and
5. fail only when a new unannotated or forbidden call is introduced.

**r2 gate requirements (from the r1 audit):** the scan may only be called a
gate once it has:

- a per-root visited set (or per-path memo) so a wrapper reached from a second
  entry point is not silently dropped;
- an annotation table entry for every ambiguous / multi-definition wrapper
  that the classifier must follow (bare-name resolution stops at
  `len(bodies) != 1` and at the generic-name blocklist);
- an explicit, documented depth bound (default 7) with its rationale; and
- an enumerated residual false-negative set (function pointers, virtual
  dispatch, generic names, macro-expanded calls, depth beyond the bound),
  recorded in the baseline file and accepted by the reviewer before the
  "new violation fails the build" switch is flipped;
- a stable violation identity (file + function + classified call, not the
  raw line number) and an explicit baseline-diff rule, so a "new" violation
  is well defined across line shifts;
- a named review authority for adding or editing annotation entries (a
  suppression can hollow the gate) - annotation changes are reviewed like
  code; and
- fail-closed handling of a newly encountered unannotated ambiguous or
  generic wrapper: the scan reports it as unresolved instead of skipping it.

The initial table must flag, at minimum, EDF chain walks, `all_tasks_` walks,
`switch_to_task`, `iopb_switch_to`, mailbox/IPI operations, direct serial
output, allocation/destruction, park/wait operations, and nested lock takes.

Existing violations are not silently waived. Each is classified as:

- refactor outside the lock;
- replace with a bounded slice;
- prove bounded and annotate; or
- create a separately tracked follow-up with an explicit temporary
  justification and owner.

The static checker is not a substitute for the #718 station gate. Add an
always-on, bounded holder-site diagnostic ring only if static analysis cannot
identify the runtime holder; it must never perform UART I/O while the lock is
held.

## 5. Coding order

1. **Documentation baseline:** add `INV-SCHED-LOCK-BOUND`,
   `INV-H2-OWNERSHIP`, and `INV-H2-DISCARD-1` to the scheduler/IPC/IRQ
   specifications. Record the current 39-scope scan as the baseline.
2. **QE contract tests:** on `testbed`, implement contract tests for
   physical-owner billing, discard-mode non-retention, IRQ-masked termination
   publication, TSS gate semantics, the `set_current` clear/generation
   regression, and the guard deferred-hook contract (landed). The developer
   lane must not edit `src/kernel/test/**`.
3. **Slice A:** move accounting after owner resolution; preserve self-switch
   accounting semantics; add the cross-arch contract hooks.
4. **Slice B:** replace `s_discard_armed` with invocation-owned mode and add
   the in-flight-arm negative case.
5. **Slice C:** add `unlock_defer_hooks()` to the guard, release the
   scheduler lock inside an `IrqGuard`, publish, and let the dtor run the
   deferred park/console hooks after IF restore.
6. **Slice D:** update the TSS documentation, add the kernel/user boundary
   contract test, and file the shared-vs-per-CPU TSS `rsp0` ownership
   follow-up. Do not change `rsp0` behavior in this cycle.
7. **Static enforcement:** land the scan and classification baseline, then
   wire the baseline-diff build gate (new forbidden/unannotated identities
   fail the build; hardening and the holder ring are tracked in #734).
8. **Cross-arch verification:** build and link all three architectures after
   every production slice; run the affected debug classes in order.
9. **Station acceptance:** not part of #722. The #718 KVM station gate is
   tracked and evidenced separately on #718; #722's acceptance uses the
   targeted classes and build/style/scan gates above.

## 6. Non-goals and separate follow-ups

- Do not consolidate or remove the ISR vector whitelist in this cycle. Its
  depth-2 traffic was observed only for `0xE0` and `0xE1`; it needs a separate
  vector-registration design and cross-arch review (tracked in #735).
- Do not change the `INV-CLR-1/2` clear helper, generation ABI, validator
  return values, or assembly epilogue as part of these four slices.
- Do not treat the current `IF=0` observations as proof that the termination
  window is safe.
- Do not convert every scheduler loop to a lock-free algorithm in one patch.
  Each unbounded scope needs its own bounded/refactored change and evidence.
- Do not add a diagnostic serial print inside a scheduler lock.
- The TSS `rsp0` ownership question (shared BSP TSS vs per-CPU TSS, and the
  ungated `elf.cpp:906` exec site) is a separate tracked follow-up (#723);
  this cycle only documents and tests the existing behavior.

## 7. Verification and acceptance

### Static checks

- zero new violations against the baseline after each slice (build gate);
- no forbidden call under a `SchedulerLockGuard` without an approved bound;
- no remaining hart-global discard flag;
- all deferred-switch clears still call `clear_pending_switch_atoms`;
- all three architectures compile and link.

### Runtime checks

QE-owned tests must prove:

1. owner mismatch bills the physical runner and never the stale cache;
2. discard mode cannot be consumed by a later termination after an
   in-flight-arm early return;
3. the termination release/publication seam cannot be interrupted with
   scheduler lock released and IRQs enabled, and the deferred hooks run only
   after the arm is published;
4. TSS behavior for user, kernel-with-page-table, and kernel-without-page-table
   targets matches the documented contract, and the exec-site hazard is
   recorded; and
5. existing `INV-CLR-1/2`, `INV-APPLY-1..4`, `INV-DS-10..12`, and
   `INV-PARK-2` tests remain green.

Run affected classes one at a time, in order, recording the mandatory
test-history row after each run. #722 acceptance requires the targeted
classes and the three-architecture debug/release build matrix; the #718
station gate is tracked and evidenced separately on #718.

## 8. SIL 3 risks and rollback

Primary risks are changing deferred-switch timing, charging the wrong task
after owner resolution, consuming a discard target on the wrong arm, and
moving safe-point hooks so console or park service is lost. Mitigations are
the explicit operation-owned mode, preserved clear/apply ABI, IRQ-off
publication proof, post-release hook test, and cross-arch contract tests.

Rollback is slice-granular: revert the latest production slice and its QE
handoff, leave the specification and audit evidence intact, and rerun the
affected class before forming a new hypothesis. No slice may be stacked on a
failed hypothesis.

## 9. Required evidence before closure

- approved plan and production code audits for every production slice;
- static scan report with all 39 baseline scopes classified;
- QE test counts and zero ResourceTracker deltas;
- x86_64, aarch64, and riscv64 build/link evidence;
- targeted #722 QE tests and affected-class test-history rows (no #718
  station claim);
- follow-up issues #723 (TSS ownership), #734 (gate hardening/holder ring),
  #735 (vector allowlist) linked; and
- updated scheduler, IPC, IRQ, per-CPU SMP, and idle-monitor specifications.

