# PLAN: #678 — SMP-ready snapshot_restore (A∪B∪C live-set freeze, dual repair, carry-live publish)

**REVISION r6** — revised 2026-12-14 against plan audit
`audits/report-20261214-103021-plan-smp-restore-r5.md` (DECISION: REJECTED, 1x S2 + 5x S3; all r4
findings accepted as resolved — only r5's *new* machinery was found wanting).
Previous: r5 against plan audit
`audits/report-20261214-102107-plan-smp-restore-r4.md` (DECISION: REJECTED, 1x S1 + 2x S2 + 5x S3).
Revision history: `audits/report-20261214-082214-plan-smp-restore.md` (r1 -> r2; REJECTED),
`audits/report-20261214-082836-plan-smp-restore-r2.md` (r2 -> r3; REJECTED, 1x S2 + 4x S3),
`audits/report-20261214-091420-678-code.md` (r3 **code** audit: APPROVED),
`audits/report-20261214-102107-plan-smp-restore-r4.md` (r4 -> r5; REJECTED, 1x S1 + 2x S2 + 5x S3).
**Status:** r3 is implemented in the working tree (uncommitted) and code-audited APPROVED, but its
efficacy gate was **NOT met** (see NEW EVIDENCE). r4 was a plan-only revision and was **REJECTED**: its
class B was not self-consistent (it skipped the stack rewind while `restore_task_fields()` still
rewound the context) and its publish re-staled post-freeze completions. **r5** fixed both. **r6** closes r5's own findings: the belt branch is now INV-7 gated, the belt/C
`isr_depth_save` bound and the array-capacity accounting are stated, INV-6's IF=0 claim is corrected
to the real premise, the `is_queued_on` torn-read and the per-boot scope of the one-shots are named.
r6 is a **delta on the implemented r3 code** (`freeze_remote_currents()` / the repair pass / the
publish call / the frozen-entry structure); everything r3 established stays.
This document is self-contained; it supersedes r1-r5. Every revision is marked **(r2)** / **(r3)** /
**(r4)** / **(r5)** / **(r6)** and mapped to its finding in the five REVISION LOG tables below.

Issue: #678 "tlb_shootdown AP-witness timeouts on KVM (x86_64, -smp 2)".
Scope: **test-harness only** — `src/kernel/test/test_isolate.cpp` + binding spec text in
`docs/specs/test-harness.md` (2.3, 7). No production kernel logic changes.
Branch: `main`. Pipeline: full (plan audit + code audit).
TEMP-DIAG currently in the tree (`isr_stubs.asm`, `crash_dump.*`, `kernel.cpp`) is **ignored** and
must be reverted before the first measurement (it is never part of this diff).

## REVISION LOG (r1 -> r2)

| # | Finding | r2 correction |
|---|---|---|
| R1 | **[S1]** freeze vs `quiesce_enter()` order unbound (steps 2+8 / INV-1) | The quiesce entry move is promoted **into Phase 1** and the order is *bound*: `quiesce_enter()` is the first scheduler-touching statement, the freeze is the **second** and must sit directly after its cancel-all. INV-1 rewritten to name the true first scheduler-touching call and to require window/frozen-set agreement. |
| R2 | **[S2]** repair mutates on TCB magic alone | `repair_frozen_remote_fields()` is gated by `Scheduler::find_task(t->id) == t` + magic. On failure it mutates **nothing** (no context, no `isr_depth_save`, no state, no queue flags) and emits a one-shot diagnostic; the failure shape is then handled by the fail-closed terminator introduced in r3 (R8). New INV-SMP-RESTORE-7 makes "validated mutation" a rule, not a site detail. |
| R3 | **[S2]** nested-quiesce auto-cancel could destroy a live AP arm | **Auto-cancel dropped.** INV-5 is now "the restore cannot leave a *restore-sourced* arm" (by construction) and the post-restore probe is **CONFIG_DEBUG log-only** with an explicit triage meaning for a nonzero observation. |
| R4 | **[S2]** UAF shape deferred with log-only detection | Promoted to a **DEBUG fail-closed** action in this diff: an unregistered frozen remote current causes `MemPool::pin_block()` (leak-not-UAF) immediately after the MemPool meta restore, plus a one-shot ERROR. **Landing is contingent on the follow-up issue being filed** — copy-ready issue text is in TRACKED FOLLOW-UP below and the commit message must carry its number. *(r2 mechanism superseded in r3 — see R8; the tracking + landing requirement survives unchanged.)* |
| R5 | **[S3]** INV-5 is CONFIG_DEBUG-only | Stated in the plan **and** in the binding spec text (Phase 3 / step 10): release relies on construction only. |
| R6 | **[S3]** Phase 2 pool-byte safety rests on suite discipline | The 2.3/7 spec note must carry the assumption explicitly: the widened window stops AP **dispatch**, not in-flight AP syscalls, so MemPool/PMM/PML4-user byte safety additionally assumes the AP is non-allocating at the boundary (the `poll_ap_idle` join discipline). Step 10 spells the sentence out. |
| R7 | **[S3]** redundant `is_current_on_any_cpu()` OR-clause | Kept, and now labelled in step 3 as a **deliberate re-ordering belt** (accepted by the audit), not dead code to be cleaned up later. |

## REVISION LOG (r2 -> r3)

| # | Finding | r3 correction |
|---|---|---|
| R8 | **[S2]** post-rewind pin cannot contain the shape (clobber precedes pin; free-at-snapshot block trips `pin_block`'s `ENSURE(!freed)` panic) | **Scheme replaced.** r3 specifies ONE coherent mechanism: an explicit **fail-closed panic at freeze time**, before any restore step, in both builds. Rationale (why no test-only containment exists) and release behaviour are in step 8; every "leak-not-UAF" / "WARN+ERROR" / "for the cycle" / "DEBUG-only pin" claim is removed, as is the pin helper itself. |
| R9 | **[S3]** pin permanence unstated and wrongly described | Void: **no pin is taken anywhere in this plan**. The plan now states that the pre-existing baseline TCB pins (`snapshot_create`) keep their documented recapture behaviour (post-reload `capture_pool_meta` makes them permanent baseline state by design) and that this plan changes none of it; rollback therefore leaves no pinned residue. |
| R10 | **[S3]** release-absence check not executable | Replaced by three paste-able commands with expected outputs (see TEST STRATEGY, "Release-build evidence"). |
| R11 | **[S3]** INV-5 rests on an unstated baseline assumption | Added explicit **Assumption A1** (no in-flight AP arm at baseline) with its justification, and named the step-7 log-only probe as A1's detector. |
| R12 | **[S3]** `g_frozen_remote_unregistered` has no consumer | **Removed** the counter (and the `registered` struct field): the freeze panics on the first unregistered entry, so there is nothing to count. |

Unchanged across r1->r3: single-CPU no-op, arch-neutral whole-`TaskContext` copy,
repair-before-rebuild ordering, rollback story.

## REVISION LOG (r3 -> r4)

| # | Finding | r4 correction |
|---|---|---|
| R13 | **[S1/efficacy]** the KVM gate is not met: 23/30 clean (batches A+B) vs the 15/15 gate — the r3 frozen set is *provably incomplete* | The frozen set becomes **two-class**: class A = per-CPU registry currents (r3 behaviour: repaired, forced RUNNING, republished, fail-closed terminator) and class B = every live task labelled `RUNNING` or idle (pointer-only, **read-only** — skip the rewind, mutate nothing). New section ANALYSIS enumerates the four windows in which a task executes without being `cpu_ctx(c).current`, with code references; new INV-SMP-RESTORE-8 proves the union is complete. |
| R14 | **[S2]** the apply-side window (`mov rsp,[load_rsp_from]` at isr_stubs.asm:361 precedes the `current` publish at :423) leaves the *incoming* task live and unfrozen | Closed by class B: `switch_to_task` sets `next.state = RUNNING` (scheduler_switch.cpp:847) before the epilogue can run, so the incoming is always RUNNING-labelled when its stack becomes live. |
| R15 | **[S2]** `restore_percpu()` transiently publishes the *snapshot's* AP current before the republish, so an AP arm/owner-resolution in that window can save its live RSP into a foreign TCB (or, when the owner scan finds nothing, into the **harness** TCB — scheduler_switch.cpp:459-469) | Republish is now a **single publish**: the pod is built from the snapshot buffer with `current[c]` already patched to the frozen value, then one `restore_percpu(pod)` call. The wrong-current window is eliminated (and the extra `capture_percpu` sweep with it). |
| R16 | **[S3]** the wider set weakens stack-rewind isolation | Stated cost analysis in DESIGN (a) + new **INV-3b** (class B is read-only: no field, state or queue write). Only idle tasks, the local current and mislabelled leftovers lose the rewind; sleeping/blocked baseline tasks keep it. |
| R17 | **[S3]** the residual `zombie_count` and `scheduler_lock_ unreleased` signatures are unattributed | TEST STRATEGY gains an attribution table: which `[S582-FC]` / `[SMP-RESTORE]` / heartbeat fields separate "same wedge" from "different mechanism", plus a one-shot `[SMP-RESTORE] frozen A=<n> B=<m>` census line. |

## REVISION LOG (r5 -> r6)

| # | Finding | r6 correction |
|---|---|---|
| R25 | **[S2]** the belt branch's inline scheduling repair mutates `state` and the shared runq lists with no INV-7 gate, on a pointer sourced from a live cross-CPU registry read | **Gate-first (step 3).** The belt branch now runs the same `magic == TCB_MAGIC && Scheduler::find_task(t->id) == t` gate as the class-C repair; on failure it **mutates nothing** and logs the **pointer** (`(uint64_t)t`, never the untrusted id — code-audit S3 #2), then continues. The class-C failure log is likewise changed to log the pointer. Mutation happens only on a pass. |
| R26 | **[S3]** the save-before-load argument covers `context.rsp` but not `isr_depth_save`, and belt-only is written where C is identical | **INV-2 extended** and reworded "belt- **or** C-only": for those tasks no freeze-time copy exists (they are detected *after* `restore_task_fields()`), so the depth **cannot** be re-applied — the bound is the shared tail dec's saturation at 0 (`cpu_context.hpp:104-111`: "the only decrement is the shared asm tail dec, which saturates at 0"), so a rewound depth can only **under-count, never wrap**; and the switch-in rebase (`global_state.cpp:789`) is followed by exactly one saturating dec. |
| R27 | **[S3]** the class-C append has no specified bound check and the A+B+C accounting is never shown | **Accounting stated and defended in code (step 1 + INV-8):** A <= `CONFIG_MAX_CPUS-1` = 7, B <= `CONFIG_MAX_TASKS` = 64 minus A-duplicates, C <= `CONFIG_MAX_CPUS-1` = 7, so total <= 71 <= the array bound 72. Every append site now carries `if (g_frozen_count >= capacity) { one-shot log; break; }`, so a future membership change cannot silently overflow the `.bss` array. |
| R28 | **[S3]** INV-6's "only under IF=0 on the BSP" excludes nothing on the AP — the cross-CPU TCB writes are lock-free against AP paths that write the same fields under `scheduler_lock_` | **Premise corrected (INV-6).** IF=0 on the BSP orders the BSP's own reads/writes, not the AP's. The real premise is the healthy-suite one r3 was code-audited against — no mid-window block or dispatch of a frozen task — plus **value-idempotence**: for a running task the repair writes the values its own switch path writes (RUNNING, dequeued), and the AP's next save overwrites our re-applied `context`/`isr_depth_save` with the live ones *before* any load. `scheduler_lock_` was considered and rejected (it re-introduces the AP-dependent wait the design forbids, for a critical section whose only concurrent writer is the one task being repaired). |
| R29 | **[S3] (a)** the `is_queued_on` lock-free torn read is folded into the residual without being named; **(b)** the one-shots are suite-persistent, so absence-within-a-boot is not proof | **(a)** INV-9 now names it: `is_queued_on` walks per-CPU buckets lock-free, so a torn read can miss a task mid-splice; over-freeze is safe, under-freeze of a queued-but-not-running task is safe, so a tear only **microscopically widens** the already-stated belt->memcpy residual (it cannot create a new hole). **(b)** Steps 3/5/7 state the scope: the latches are `static bool`, i.e. **per boot**; every `qemu_test.py` run is a fresh boot so the gate sees the first-fire lines, and a *suppressed* second fire inside one boot must not be read as "no event". |

## REVISION LOG (r4 -> r5)

| # | Finding | r5 correction |
|---|---|---|
| R18 | **[S1]** INV-3b / the DESIGN "pair" proof is false: class B skipped only the stack rewind while `restore_task_fields()` (scheduler_snapshot_fields.cpp:90-106) still rewound `context`/`isr_depth_save`/`state`/queue flags, so a registered B-only task could be re-enqueued READY and dispatched with a snapshot `context.rsp` on a live stack | **The repair is no longer class-A-only.** Every frozen entry (A and B) captures `TaskContext` + `isr_depth_save` at freeze and re-applies them after `restore_task_fields()`, INV-7 gated (new **INV-3c**). Scheduling state stays split: A (and the new class C) force `RUNNING` + dequeue; B leaves state/queue alone. INV-3b is reworded from "class B is read-only" to "class B is *scheduling*-state read-only". The "resumes at its own un-rewound rsp" and "parked tasks harmless" claims are corrected: both now rest on the *context* repair, not on the skip alone. |
| R19 | **[S2]** INV-8 completeness: a pre-`:847` incoming is invisible to A∪B, and the single publish deterministically re-staled the registry for completions in (freeze, step 5], so the stack-loop belt read stale | Two changes. (a) **The publish carries the LIVE value** — `s_pod.current[c] = Scheduler::current_on_cpu(c)` read at publish time — so the registry is never re-staled and the belt is truthful; the freeze-time value is used only to *detect* a change. (b) New **class C**: a detected post-freeze completion gets the class-A scheduling repair (RUNNING + dequeue) + a stack skip + a one-shot `[SMP-RESTORE] post-freeze switch cpu=<c> old=<id> new=<id>` log, and the belt branch in the stack loop performs the same inline repair for later completions. INV-8 is re-scoped honestly (freeze-time completeness) and new **INV-9** states the post-freeze coverage *and its residual* (a completion landing inside one entry's belt-check→memcpy interval) — no "residual: none identified" claim. |
| R20 | **[S2]** attribution cells compare per-id frozen membership that the census never logs | The one-shot census now logs **ids** (bounded, 16 per class, `+N more` suffix): `[SMP-RESTORE] frozen A=[id..] B=[id..]`, and every attribution cell names which observable it uses (`[SMP-RESTORE] frozen` ids vs the panic dump's `[S582-CENSUS] id=/st=/inrq=` rows). |
| R21 | **[S3]** three r3 leftovers: `kernel::panic(...)` although `panic` is an `extern "C"` global (assert.hpp:29), release evidence globbing the never-emitted `src/kernel-release.elf`, AFFECTED FILES still saying "(r2)" | Fixed: bare `panic(...)`; release loops now use `build/meson-<arch>` (debug) and `build/meson-<arch>-release` (release), both containing `src/kernel-debug.elf` (tools/meson/qemu_test.py:902-923); AFFECTED FILES re-dated to r5. |
| R22 | **[S3]** "the census row for that id" is ambiguous between the panic dump's per-task census and the frozen A/B counts | Every attribution cell now names its source explicitly (`[S582-CENSUS]` = the panic dump, global_state.cpp:1097-1108; `[SMP-RESTORE] frozen` = our one-shot). |
| R23 | **[S3]** "single-CPU behaviour identical by construction" overstates the r4 delta | Reworded: on single-CPU class B still *fills* and newly spares the BSP idle (and any RUNNING-labelled) stack from the rewind — a **behavioural delta**, benign (an idle stack has no consumer, and the BSP's own runner is already spared by `t == current`/`on_live_stack`) and empirically gated by the TCG `selftest`/`all` classes. |
| R24 | **[S3]** the single publish silently discards AP arms / `need_resched` raised in (freeze, step 5], which r3's capture-then-patch preserved | Stated as an explicit trade in step 5 + INV-4: pre-freeze arms were already cancelled by `quiesce_enter()`; a discarded in-window arm is generation-guarded and simply re-arms on the AP's next tick (`switch_to_task` re-publishes), so the loss is bounded to one scheduling quantum and cannot name a rewound frame. Also reworded the attribution zombie row: a stale *frozen* current is an r5 residual (INV-9), **not** the unregistered-shape exemption the follow-up issue owns. |

### r4 -> r5 DELTA MAP (on top of the r4 plan, which was never implemented)

| r4 artefact | r5 change |
|---|---|
| `FrozenCurrent g_frozen_cur[]` (ctx) + `TaskControlBlock *g_frozen_live[]` (pointer-only) | **one** `FrozenEntry { uint64_t cpu; uint8_t cls; TaskControlBlock *t; TaskContext ctx; uint16_t isr_depth_save; }` array of `CONFIG_MAX_TASKS + CONFIG_MAX_CPUS`; every entry carries its context (R18) |
| `freeze_remote_currents()` Pass B membership | `state == RUNNING || is_idle_task(t) || is_queued_on(t, c) for some c >= 1` (AP-dispatchable tasks are protected too — shrinks the INV-9 residual) |
| `repair_frozen_remote_fields()` (class A only) | `repair_frozen_entries()` — context+depth for **every** frozen entry; scheduling repair for A (and C) only |
| `publish_frozen_currents(snapshot_pod)` (patch frozen currents into the pod) | `publish_carry_live(snapshot_pod)` — `current[c]` = the **live** value read at publish time; freeze-time values used only for class-C change detection |
| census `frozen A=<n> B=<m>` | `frozen A=[ids] B=[ids]` (bounded ids) + the same counts |
| INV-3b read-only | INV-3b (scheduling-read-only) + INV-3c (context repair) + INV-9 (post-freeze coverage/residual) |

### r3 -> r4 DELTA MAP (historical: r4 was never implemented; superseded by the r4 -> r5 map above)

| r3 artefact (implemented, code-audited APPROVED) | r4 change |
|---|---|
| `FrozenRemoteCurrent g_frozen_remote[]` / `g_frozen_remote_count` | rename to class A (`FrozenCurrent g_frozen_cur[]` / `g_frozen_cur_count`) **and** add class B (`TaskControlBlock *g_frozen_live[]` / `g_frozen_live_count`) |
| `freeze_remote_currents()` | add **Pass B** (RUNNING/idle superset, no membership check, no panic) after the existing Pass A |
| `frozen_remote_is()` | scan class A **and** class B |
| `repair_frozen_remote_fields()` | iterate class A only (unchanged body); repair-skip log now prints the frozen index (code-audit S3 #2) |
| `republish_frozen_remote_currents()` | replaced by `publish_frozen_currents(const SchedPerCpuPod&)` — patch the snapshot pod, **one** `restore_percpu()` call at the r3 `restore_percpu` site; the r3 capture-then-restore second call is deleted |
| INV-5 probe block | unchanged, plus the one-shot `frozen A=<n> B=<m>` census line |
| fail-closed terminator (step 8) | **unchanged** (class A only) |
| stack-loop predicate, steps 6/7/8/9, docs 2.3/7 | unchanged except the predicate now covers both classes and the spec text gains INV-3b / INV-8 / the two-class definition |

## RETRIEVAL ARTIFACTS (mandatory before source reads)

| Query | Tool | Disposition |
|---|---|---|
| "snapshot_restore test isolation SMP per-CPU current task kernel stack restore" | `graphify query_graph` | **used** — located `snapshot_restore()` @ test_isolate.cpp:891, `PerCpu`, `Test`, `current_task`; confirmed the restore chain hangs off test_isolate only. |
| "is_current_on_any_cpu per-CPU current task registry set_current_task" | `graphify query_graph` | **used** — `Scheduler::is_current_on_any_cpu()` @ scheduler.hpp:1463, `current_on_cpu()` @ 1541, `create_ap_idle()` @ scheduler_registry.cpp:653, `CpuContext` @ cpu_context.hpp:58. |
| "rebuild_ready_queue run queue lock-free tick scheduler snapshot" | `graphify query_graph` | **used** — `rebuild_ready_queue()` @ scheduler_queue.cpp:676, `restore_rqpod`/`restore_percpu` in scheduler_snapshot.cpp; consumers confirmed BSP-only. |
| `graphify get_neighbors("snapshot_restore()")` | `graphify` | **ignored** — the graph carries only a `kslot_backend.cpp [contains]` edge for the test TU (static-fn granularity gap); files read instead. |
| vault "jarvis": "test-harness", "test isolation", "snapshot restore SMP", "678 ISR depth travel", "plan audit template" | `obsidian_search_vault` | **used** — the vault does **not** index `docs/specs/test-harness.md` (0 matches on SMP/snapshot terms); it hosts `audits/*` only. `audits/plan-516.md` S2 row (test-isolation quiesce discipline) and `audits/plan-583*` (quiesce depth) dispositioned: both authorise the "quiesce + cancel-all, no AP dependency" pattern reused here. In-tree `docs/specs/test-harness.md` 2.3 and 7 read directly as the authoritative spec. |
| `audits/report-20261214-082214-plan-smp-restore.md` | read (r2 input) | **used** — S1/S2/S3 findings drive R1-R7; its evidence block (quiesce semantics, `capture_percpu` mailbox locks, `rebuild_ready_queue` routing, create-window capture point :543-:583) re-verified against the tree and folded into the invariants below. |
| `audits/report-20261214-082836-plan-smp-restore-r2.md` | read (r3 input) | **used** — R8-R12 (pin unsoundness, permanence, exactness, A1, dead counter). |
| `audits/report-20261214-091420-678-code.md` | read (r4 input) | **used** — code audit APPROVED; its three S3 notes are folded into the r4 DELTA MAP (repair-skip logs the frozen index; one-shot flag vacuous on the panic path; the KVM efficacy gate is a landing condition — which is exactly what r4 addresses). |
| KVM efficacy tally, two 15-run `smp_multicpu` batches (QE station `/home/arnold/dev678-rip0`) | operator-supplied evidence | **used** — the r4 driver (NEW EVIDENCE, R13). Re-verified against the code: the residual signatures map to W1-W4 in ANALYSIS. |

## SCOPE and CONVICTED MECHANISM

1. `snapshot_restore()` is **not SMP-ready**. The kernel-stack loop (test_isolate.cpp:1664-1752)
   `memcpy`s snapshot bytes over *every* captured kernel stack unless the task is this CPU's
   `current` or holds this CPU's live RSP. A task live on another CPU (always: the AP idle;
   sometimes: a daemon/test task) is byte-rewound while executing -> its ISR frame / return
   addresses are replaced with snapshot-time bytes -> `ret` pops 0 -> RIP=0 with CS=8 -> nested #PF
   inside the APIC timer ISR -> first-chance halt without EOI -> `ISR=0xE0` latched -> AP wedge.
2. **TCB-field side** (operator note, in scope): `Scheduler::restore_task_fields()`
   (scheduler_snapshot_fields.cpp:57) re-assigns `t->context` (incl. `context.rsp`) and
   `t->isr_depth_save` for **every** task, including tasks live on another CPU. The compensating
   block at test_isolate.cpp:1754-1785 (`TASK_STACK_PTR(t) = live_rsp`, `Scheduler::set_current(*t)`)
   repairs only the **local** current — and `set_current()` publishes the *local* per-CPU current,
   so it cannot be reused for a remote CPU.
3. **The registry predicate is necessary but not sufficient — twice over.** (a) `is_current_on_any_cpu(t)`
   is evaluated in the stack loop at line 1674, i.e. **after** `restore_percpu()` (1598) has
   overwritten `cpu_ctx(c).current` with the *snapshot* value, so a registry read at use time is
   already wrong. (b) **(r4)** even a registry read at *freeze* time is not the live truth: see
   ANALYSIS W1-W4 — a task can be executing on CPU c while `cpu_ctx(c).current` names another task.
   Hence the design samples a frozen **set** (never the registry at use time) and that set is a
   **superset** of the registry currents (never only them).
4. **Quiesce is not a park.** `quiesce_enter()` sets `sched_quiesced_` + cancels every CPU's arm;
   the only consumer is `ap_tick()` (scheduler_smp.cpp:161-168), which *returns early*. Quiesce
   stops new **dispatch**, never live execution — and (per audit finding R3) never **task-context
   arming** either. The AP keeps running its task, arming its own switches, and taking ISRs for the
   whole window.

## NEW EVIDENCE — the r3 efficacy gate is NOT met

Two 15-run batches of `smp_multicpu` (x86_64 debug, KVM, QE station `/home/arnold/dev678-rip0`),
r3 code in tree, TEMP-DIAG reverted:

| Batch | Clean | `scheduler_lock_ unreleased` panic | host-watchdog TIMEOUT | `:419` AP witness never dispatched (+ `:624` teardown purge) | `test_smp_sched.cpp:629` `zombie_count() != 0` |
|---|---|---|---|---|---|
| A | 11 | 2 | 1 | 1 | 0 |
| B | 12 | 0 | 0 | 1 | 2 |
| **total** | **23/30** | 2 | 1 | 2 | 2 |

Baseline (pre-r3) was ~1/3 clean, so r3 is a large improvement but **not a fix**: the AP-wedge
signature still reproduces, and two further signatures appear that r3 never explained. Conclusion
driven into r4: **the frozen set is incomplete** — `cpu_ctx(c).current` is not the live truth.

## ANALYSIS — how a task can be executing on CPU c without being `cpu_ctx(c).current`

All references are to the current tree. Four windows are real; three candidate windows are provably
NOT windows (listed so the completeness argument in INV-8 is auditable).

**W1 — the apply-side RSP swap precedes the `current` publish (the r3 miss).**
`isr_stubs.asm:315` stores the outgoing live RSP into the outgoing's `context.rsp` (save target fixed
at arm time: `save_target = &task_stack_ptr(current)`, scheduler_switch.cpp:412/509), then `:361`
`mov rsp, [load_rsp_from]` moves the CPU onto the **incoming** task's kernel stack, and only at
`:423` does `scheduler_on_context_switch` run — which resolves `t = find_task(next_task_id)` and calls
`set_current_task(t)` (global_state.cpp:655-700). Between `:361` and `:423` the *incoming* task's stack
is live while `cpu_ctx(c).current` still names the outgoing. r3 freezes only the registry current, so
an incoming task in that window is **not** frozen and its live stack is rewound -> identical wedge,
just a narrower window (tens of instructions, IF=0, per switch).

**W2 — the apply can publish nothing, leaving a permanent drift.** `scheduler_on_context_switch`
resolves the incoming by `find_task(id)`; when the id no longer resolves (the task was removed from
`id_table_` by a restore/terminate between arm and apply), `t == nullptr` and the publish at
:698-700 is skipped — but `:361` already moved the CPU onto that task's stack. `current` then names
the outgoing *indefinitely* while the CPU runs the incoming.

**W3 — documented drift (`current_task()` != physical runner).** The kernel states this explicitly
and corrects it lazily: owner-resolution rescans every TCB for the live RSP and republishes
(`scheduler_switch.cpp:443-474`, `Scheduler::set_current(*owner)`); the dispatch guard handles
"`next` IS the physically-running task but `current_task()` has drifted onto a peer TCB"
(`:674-707`); `restore_preempted_current()` re-publishes without a switch (`:318-358`); reap recovery
re-publishes a *recovered* current (`scheduler_lifecycle.cpp:1055`); `ScopedCurrentTask` impersonates
a foreign task on the BSP (`:274`). Any of these leaves the registry pointing at a non-runner for an
unbounded time.

**W4 — `restore_percpu()`'s own snapshot-current publish.** r3 step 5 publishes the *snapshot's*
`current[c]` for every AP (scheduler_snapshot.cpp:150-181) and republishes the frozen value ~2
statements later. Inside that window an AP that arms a switch uses `current` for its save target
(`scheduler_switch.cpp:412`); if the owner scan then finds no owner — the true runner was dropped from
`all_tasks_` by `restore_state()` — it falls back to the **harness** TCB (`:459-469`) and writes the
AP's live RSP into the BSP harness's `context.rsp`. That is BSP-side context corruption, not an AP
wedge, and it is a plausible parent of the `scheduler_lock_ unreleased` / `zombie_count` signatures.

**Not windows (verified):**
- *ISR-on-interrupted-task*: `current` keeps naming the interrupted task for the whole ISR; the
  nested apply path (`isr_stubs.asm:189-210`, timer `0xE0` / `0xE1` at depth 2) simply repeats W1.
- *Arm-published-before-`RUNNING`*: `load_rsp_from` is published at `scheduler_switch.cpp:728`, ~120
  lines **before** `next.state = RUNNING` (`:847`), but nothing can act on the arm until
  `switch_to_task` returns and the epilogue runs, which is after `:847`. The arm is therefore not a
  liveness source at freeze time — it is a *state* source only.
- *User-mode dispatch*: `current` is published before the final `iretq`, so a ring-3 task never runs
  under a stale registry.
- *Parked tasks*: a parked task has switched away (not running); its label may stay `RUNNING`, which
  the r4 superset simply over-freezes (harmless, INV-8).

## AFFECTED FILES

- `src/kernel/test/test_isolate.cpp` — window-bound **A∪B** freeze with the **dual repair** (context
  for every entry, scheduling for A), the class-C post-freeze completion detector, the **carry-live**
  single publish, the **INV-7-gated belt repair** (r6), the DEBUG fail-closed panic for the
  unregistered shape, the CONFIG_DEBUG log-only arm probe + bounded frozen-id census, quiesce window
  placement (both directions), per-boot one-shot diagnostics, defensive array-bound checks.
  **Only production-tree file with executable changes.**
- `docs/specs/test-harness.md` — 2.3 "Restore order (binding)" + 7 invariant table: freeze step,
  new ordering, DEBUG-only probe note, AP-non-allocating pool-safety assumption.
- `audits/plan-678-smp-restore.md` — this artifact (r6).
- No production file (`src/kernel/task/**`, `src/kernel/arch/**`, `src/lib/**`) is modified.

## DESIGN OPTIONS, EVALUATION, DECISION

### (a) Minimal containment — window-bound freeze + two repairs *(CHOSEN, Phase 1)*
Sample the live set **inside the quiesce window, immediately after the cancel-all**. The set is
**A ∪ B**; the treatment has **two independent repairs**:

**Membership (r5; gates/bounds tightened in r6).**
- **class A** — each AP's `cpu_ctx(c).current` (`c >= 1`). Fail-closed panic if it is absent from the
  snapshot task set (r3 rule, unchanged).
- **class B** — every live task with `state == RUNNING`, **or** `Scheduler::is_idle_task(t)`, **or**
  `Scheduler::is_queued_on(t, c)` for some `c >= 1` (a task the AP could dispatch in the next
  microsecond — this membership is what shrinks the INV-9 residual). No membership check, no panic.

**Repair 1 — context (every frozen entry, A and B; new in r5, R18).** At freeze, capture the entry's
`TaskContext` and `isr_depth_save`; after `Scheduler::restore_task_fields()` re-apply both, INV-7
gated. This is what makes the skip safe: `restore_task_fields()` rewinds `context`/`isr_depth_save`
for *every* task (scheduler_snapshot_fields.cpp:90-106), so skipping only the stack rewind would
leave a **mixed** pair (snapshot rsp on a live stack) — the r4 defect. With the context re-applied,
the pair `(stack bytes, context.rsp, isr_depth_save)` is the freeze-time triple in all three
components: self-consistent for a running task (its rsp is dead until the next save anyway) **and**
for a parked task (it resumes exactly where it was switched out, on the bytes it left there).

**Repair 2 — scheduling state (class A, plus class C below).** `state = RUNNING`, dequeue from the
ready/EDF queues. Class B deliberately does **not** get this: forcing `RUNNING` on a task that is not
running would strand it (RUNNING + unqueued is never dispatched), so B keeps whatever scheduling
state the field restore gave it and remains normally dispatchable.

**Class C — post-freeze completions (new in r5, R19).** At the publish site, compare each CPU's live
`current_on_cpu(c)` with the freeze-time class-A value. If they differ, an AP completed a switch
inside the window: that task gets the class-A scheduling repair (RUNNING + dequeue), joins the
stack-skip set, and is logged one-shot. The publish itself then installs the **live** value, never a
freeze-time one, so the registry is never re-staled and the stack-loop belt stays truthful.

**Why the over-skip is safe, stated honestly.** A frozen task that is not actually running keeps its
freeze-time context and its un-rewound stack; it resumes on a consistent triple. The isolation cost
is therefore: that task's test-era stack bytes survive instead of the baseline ones. Membership is
narrow (RUNNING / idle / AP-queued), so sleeping, blocked and merely-READY baseline tasks — the bulk
— keep the full rewind. A RUNNING-labelled **dead** task cannot be frozen: `TERMINATED`/`REAPED` are
distinct states and a freed block is 0xDD-poisoned, so `magic == TCB_MAGIC` fails.

- Correctness: removes the convicted write (frame + TCB) for every live-runner class — the registry
  currents, the W1/W2/W3 runners, and post-freeze completions.
- Single CPU: class A is empty (`current_on_cpu(1..7) == nullptr`); class B still fills and newly
  spares the BSP idle / RUNNING-labelled stacks from the rewind — a **behavioural delta, benign**
  (an idle stack has no consumer, and the BSP's own runner was already spared by
  `t == current`/`on_live_stack`), gated empirically by the TCG `selftest`/`all` classes (R23).
- TCG vs KVM: no timing dependency. **Measurement status:** r3 (registry-only set) measured 23/30
  clean on KVM and is this design's *control*; r5's deltas are argued from the code, not yet
  measured — the gate in TEST STRATEGY is the measurement.
- 3 arches: arch-neutral (pointer/`state` reads, `is_queued_on`, the existing whole-`TaskContext`
  copy). `CONFIG_MAX_CPUS == 8` on all three; no `#if`, no fallback path.
- Latency/memory: O(CONFIG_MAX_CPUS + task_count × CONFIG_MAX_CPUS) reads at one boundary
  (`is_queued_on` scans per-CPU queues), no allocation, no lock, no serial on the healthy path; the
  frozen array is `CONFIG_MAX_TASKS + CONFIG_MAX_CPUS` entries × ~296 B (x86 `TaskContext` = 22×8 B,
  aarch64 = 35×8 B worst case) ≈ **21 KB `.bss`** — never on the harness stack.
- Audit/S1: every write carries the INV-7 gate; the widened membership adds only *reads* plus the
  context re-apply that R18 requires.
### (b) Full quiesce — APs park at a known barrier *REJECTED as primary mechanism*
No rendezvous primitive exists (no AP-ack IPI, no park loop; `sched_quiesced_` is read only by
`ap_tick()`). Building one means BSP publishes a park request -> IPI -> each AP spins IF=0:
1. **S1 deadlock class**: the AP can be parked holding a leaf lock (`scheduler_lock_`,
   MemPool/PMM/kslot locks, `wake_mailbox_lock_`) which the restore path takes
   (`restore_pool_data`, `rebuild_free_list`, suspended-capability resets) -> the BSP blocks forever
   on a lock whose holder is parked waiting for the BSP. Safe only with a
   park-at-a-lock-free-point dispatcher hook: scheduler surgery, far outside a test-harness fix.
2. **S2 latency**: >=1 IPI round trip **per test** (~1000 boundaries per suite) plus a bounded wait
   for the AP to reach the park point (it may be mid user task).
3. **It does not solve the problem**: a parked AP's stack is still *live* (its parked frames are
   exactly what the memcpy would destroy) and its TCB is still `current` — a barrier buys
   *knowledge*, not safety. Containment (a) remains mandatory.
4. **Cross-arch**: IPI/park semantics are per-arch and `smp_multicpu` is a documented hole on
   aarch64/riscv64 (#525) -> the primitive would ship untestable on two of three arches.

### (c) Hybrid *(CHOSEN)*
(a) with the A∪B superset and both repairs + a **single publish that carries the live registry value**
(r5, R19: the pod's `current[c]` is read at publish time, so neither the snapshot's nor the freeze-time
value is ever installed) + widen the existing flag+cancel window over the memory restores and the
post-reload recapture (Phase 2) + **observability** probes that never mutate (INV-5 probe, bounded
frozen-id census, class-C log) + **fail-closed** handling of the one known residual shape (INV-7 / R8):
a panic at freeze time, never a post-rewind patch.

### (d) Freeze *everything alive* — *REJECTED*
Including every READY/BLOCKED/SLEEPING task would disable stack rewinds for exactly the tasks that
need isolation (a test that scribbles a sleeping task's stack is repaired today by the rewind + rsp
pair). The A∪B membership keeps that protection and only over-freezes RUNNING / idle / AP-queued
tasks — the ones whose stack bytes can be live at the instant of the rewind.

### (f) Freeze only the registry currents (r3) — *REJECTED by measurement*
23/30 clean on the KVM gate (NEW EVIDENCE); it cannot see a runner the registry does not name (W1-W3).


## INVARIANTS and CONCURRENCY BOUNDARIES

- **INV-SMP-RESTORE-1 (window-consistent freeze; r5 defines the set).** The frozen set is
  **class A ∪ class B** (DESIGN (a)): class A = the per-CPU registry currents; class B = every live
  task that is `RUNNING`-labelled, an idle task, or queued on an AP. The ordering inside
  `snapshot_restore()` is
  binding and adjacent: (0) `arch::IrqGuard` (IF=0) -> (1) canary checks -> **(2)
  `Scheduler::quiesce_enter()` — the FIRST scheduler-touching statement of the function** (it sets
  `sched_quiesced_` and cancels every CPU's arm, i.e. it *is* scheduler state) -> **(3)
  `freeze_remote_currents()` — directly after the cancel-all, source-adjacent** -> (4) the
  pre-existing clear / `drain_zombie_list()` block -> everything else.
  Rationale (r2, [S1]): `cancel_pending_switch_cpu()` touches only the switch atoms
  (`load_rsp_from` / `load_cr3_from` / `load_tls_from` / `next_task_id` / `save_rsp_to` /
  `force_apply` / generation) and never `cpu_ctx(c).current`, so freezing *after* the cancel samples
  exactly the same per-CPU currents **and** guarantees the frozen set describes the world the
  enforced window governs — the frozen set and the window can no longer disagree. Freezing *before*
  the cancel would sample outside the enforced window and is therefore forbidden.
  `is_current_on_any_cpu()` may only be OR-ed **in addition** later (it can add skips).
  Enforcement is source adjacency (the freeze call is the next statement after `quiesce_enter();`
  with a comment naming the adjacency as the invariant), not a runtime check.
  **(r5)** The set is built in one pass over two sources — `current_on_cpu(c)` for class A, and
  `task_at(i)`/`task_count()` filtered by `state == RUNNING || is_idle_task(t) ||
  is_queued_on(t, c >= 1)` for class B — with class A winning on duplicates. Freezing *only* class A
  failed the KVM gate (R13). Class C is **not** a membership rule: it is the post-freeze completion
  detector of INV-9.
- **INV-SMP-RESTORE-2 (no live-frame rewind).** For every task in the frozen set (A and B), for every
  class-C task, and for any task the stack-loop belt names as a current, no write in the restore path
  leaves its kernel-stack bytes in the *baseline* state while its `context.rsp` stays at the
  freeze-time value (or vice versa). Concretely: the stack loop skips A, B, C and the belt; the two
  later TCB-block writers (the `context.rsp` re-init and the frame scan, step 6) skip A, B and C; and
  the context repair of INV-3c restores the freeze-time `TaskContext`/`isr_depth_save` for A and B so
  the skipped stack and the live rsp are always the same triple. A belt- **or** C-only skip (a task
  that became current after the publish) is safe for `context.rsp` because a *running* task's rsp is
  dead — it is overwritten by the save-away before any load can consume it (INV-5 (iii)). **(r6,
  R26) Its `isr_depth_save` cannot be re-applied** — no freeze-time copy exists for a task detected
  after `restore_task_fields()` rewound it — so the bound must be stated: the field is only consumed at
  a committed switch-in rebase (`global_state.cpp:789`) whose single following decrement is the shared
  asm tail dec, and that dec **saturates at 0** (`cpu_context.hpp:104-111`, counting into
  `g_depth_sat`). A rewound (smaller) depth therefore **under-counts nesting, never wraps**, and the
  saturating dec cannot underflow; the worst case is a lower observed nesting on that CPU until the
  task's next save re-publishes the live depth.
- **INV-SMP-RESTORE-3 (coherence / spec 7 "RQ: a current task must never be queued") — class A and
  class C.** Every class-A entry and every class-C task that passes INV-7 validation leaves the
  restore with `state == RUNNING` and `in_ready_queue_ == false && in_edf_queue_ == false`, and is
  consequently not re-enqueued by `rebuild_ready_queue()` (which routes purely on `state == READY`).
  Mirrors the existing local-current fix (1866-1880) and the `cleanup_test_tasks()` spare rule
  (scheduler_lifecycle.cpp:1083). Class C is repaired twice-safely: once at the publish site and, for
  later completions, inline in the belt branch (step 3), and the later `rebuild_ready_queue()` at
  ~1893 cannot re-enqueue it because the repair sets RUNNING.
- **INV-SMP-RESTORE-3b (class B is *scheduling*-state read-only) — r4, reworded in r5.** No class B
  entry has `state`, the queue flags/links, `kernel_stack` or `cpu_affinity` written by the restore;
  class B is normal-dispatch-able (routing on `state == READY` is untouched) and cannot be stranded
  the way forcing `RUNNING` would. **r5 correction (R18):** class B *is* written for its
  `context`/`isr_depth_save` — see INV-3c. The r4 claim that class B was entirely read-only was
  wrong and produced a mixed (live stack / snapshot rsp) state.
- **INV-SMP-RESTORE-3c (context repair covers every frozen entry) — new in r5, the R18 fix.** Every
  frozen entry (A **and** B) has its freeze-time `TaskContext` and `isr_depth_save` re-applied after
  `restore_task_fields()`, under the INV-7 gate. Rationale: `restore_task_fields()` rewinds those
  fields for every task (scheduler_snapshot_fields.cpp:90-106), so a stack-only skip would leave the
  dangerous mixed pair. With 3c, a skipped stack is always accompanied by its matching context, so a
  frozen task resumes on a self-consistent triple whether it is running (rsp dead) or parked (rsp is
  its genuine resume point).
- **INV-SMP-RESTORE-4 (publish order; r5 makes the publish carry the live value).** (1) quiesce+cancel
  -> (2) freeze (A ∪ B) -> (3) `restore_state()` (all_tasks_ + id_table_ + idle_task_ + BSP
  `set_current_index`) -> (4) `restore_task_fields()` -> (5) INV-7-validated **context repair for every
  frozen entry** (INV-3c) + scheduling repair for A -> (6) `rebuild_all_tasks()` -> (7)
  `restore_rqpod()` + `rebuild_ready_queue()` -> (8) **single publish**: build `s_pod` from the
  snapshot pod in the buffer, set `s_pod.current[c] = Scheduler::current_on_cpu(c)` (the **live**
  value, read before the write) for every `c >= 1`, run the class-C detector against the freeze-time
  values, then **one** `restore_percpu(s_pod)` call -> (9) **BSP RSP-match re-identification last**
  (the local truth is the live RSP, not the snapshot). Nothing may publish a per-CPU `current` before
  the task set/id table it is validated against exists; the local current must be published after the
  remote ones; the *snapshot's* AP currents are never installed, not even transiently (R15/W4); and
  the *freeze-time* value is never installed either, so a completion in (freeze, publish] cannot be
  re-staled (R19).
  **Trade stated (R24):** because the pod's atoms also come from the snapshot, an AP arm (or a
  `need_resched` flag) raised in (freeze, publish] is discarded by this write. Safe: `quiesce_enter()`
  already cancelled every pre-freeze arm; `restore_percpu`'s atom write is generation-ordered, so the
  AP's in-flight epilogue either applies its own arm before the write or re-arms on its next tick; and
  a discarded arm can only delay a switch by one quantum, never name a rewound frame. r3's
  capture-then-patch preserved such arms; r5 gives that up deliberately to eliminate the re-stale.
- **INV-SMP-RESTORE-5 (the restore leaves no *restore-sourced* arm) — r2 rewrite.** By
  construction: the snapshot's per-CPU atoms were captured inside the create-time window, so a
  captured arm (if any) was taken by the AP against its **own live** context — never a
  snapshot-sourced one; `restore_percpu()` reinstalls exactly those captured values, and any arm
  observed after the publish was likewise **taken by the AP itself**, naming the AP's own live
  outgoing context (its save target is the live RSP). Stale-vs-live indistinguishability is
  therefore harmless here: neither case can name a rewound frame. Hence a *rewound* frame can never be
  a load target: (i) every atom in play after `restore_percpu()` is either the captured AP-live
  value or a later AP arm — none is snapshot-frame-sourced, (ii) residual arms are AP-live and
  self-consistent, (iii) the deferred-switch epilogue always stores the outgoing live RSP **before**
  any load.
  **Observability only (r2, [S2]):** a CONFIG_DEBUG probe after the publish logs, one-shot,
  `[SMP-RESTORE] arm present on cpu <c> (load=... save=... next=<id>)`. It **never cancels and
  never repairs** — a residual arm may be a legitimate live AP switch and cancelling it would
  destroy state the publish deliberately preserved (audit finding R3).
  Triage of a nonzero observation: a target id inside the frozen set is a live arm and needs no
  action; if the target is not any CPU's current, dump `sched_debug::sched_runq_trace_dump()` and
  re-run with `CONFIG_DEBUG_IPC_SCHED` to see the arm/apply pair. Release builds have no probe and
  rely on the construction argument above (**stated in the spec, R5**).
  **Assumption A1 (r3, explicit):** the baseline snapshot captures **no in-flight AP arm**.
  Justification: at baseline the AP runs the kernel idle loop created by `create_ap_idle()`
  (`ap_idle_main`, scheduler_registry.cpp:653-676); its only dispatch path is `ap_tick()`, which
  returns early while `sched_quiesced_` is set, and that flag is set by the create-time
  `quiesce_enter()` (test_isolate.cpp:543) *before* `capture_percpu()` (:583); an aborted or dropped
  arm leaves `next_task_id == UINT64_MAX` with zeroed load atoms, so "no arm" is the stable resting
  state of an idle AP; and no other path can arm a switch on an AP that is not dispatching.
  If A1 is ever violated, the captured atom names a target that may have switched away since — the
  one shape (ii)/(iii) cannot classify. **The step-7 probe is therefore A1's detector** (log-only);
  a nonzero observation whose target is not any CPU's current is treated as an **A1 violation**
  (harness bug; evidence goes into the TRACKED FOLLOW-UP issue), never as something this plan
  repairs in place.
- **INV-SMP-RESTORE-6 (BSP-only writes; the AP is never waited on; real premise stated) — corrected
  in r6 (R28).** All cross-CPU writes in the window are: the validated `cpu_ctx(c).current` publish
  (the *live* value carried through `restore_percpu`, idempotent by construction), the class-A/C
  scheduling repair and the A/B context repair (TCB fields of a task the AP may be running), the
  pre-existing TPR-shadow restore (own-CPU re-assert only, INV-TPR1 intact) and the quiesce
  flag/cancel atoms. **The BSP's IF=0 orders only the BSP's own accesses — it excludes nothing on the
  AP**, whose task/ISR paths mutate the same TCB fields under `scheduler_lock_`. Safety rests on two
  stated premises instead:
  (1) **the healthy-suite premise** — a frozen task is not blocked, terminated or dispatched during the
  window (the same premise the r3 class-A repair was code-audited against; the test-side
  `SmpQuiesceGuard`/`IrqGuard` discipline at test_smp_sched.cpp:622-623 is the existing example);
  (2) **value-idempotence** — for a running task the repair writes exactly the values that task's own
  switch path writes (`state = RUNNING`, dequeued), and the AP's next save overwrites our re-applied
  `context`/`isr_depth_save` with the live ones before any load can read them (INV-5 (iii)), so a lost
  update is either benign or self-correcting.
  **`scheduler_lock_` was considered and rejected:** taking it would serialize the repairs against the
  AP dispatcher but re-introduces an **AP-dependent wait** — the one thing the design forbids — for a
  critical section whose only concurrent writer is the single task being repaired, while the quiesce
  flag already stops new AP dispatch. No path blocks on AP progress; no lock is held across a
  cross-CPU wait. `capture_percpu()` takes each per-CPU mailbox lock (bounded, no AP-progress wait).
- **INV-SMP-RESTORE-7 (validated mutation; fail-closed) — new in r2.** Every write to a frozen
  task's fields (context/scheduling repair) and every publish of it is gated by
  `t->magic == TCB_MAGIC && Scheduler::find_task(t->id) == t`. On validation failure the task is
  **left byte-exact as `restore_task_fields()` wrote it** (no partial repair), the publish is
  fail-closed to that CPU's idle task (the sanctioned `restore_percpu()` fallback). No pin, panic or
  post-rewind patch is involved at this point: a task that passed the freeze-time membership check
  was in the captured task set, so its TCB block was pinned at capture time
  (`snapshot_create`'s pin loop, test_isolate.cpp:484-490) and cannot have been recycled by the
  rewind. The *unregistered* shape never reaches INV-7 — the freeze panics first (step 8).
- **INV-SMP-RESTORE-8 (freeze-time completeness) — r4, re-scoped honestly in r5 (R19).** At the freeze
  instant, every task that can be physically executing on CPU c is in the frozen set. Proof by cases
  over ANALYSIS: (i) W1 — the incoming is RUNNING-labelled (`switch_to_task` sets `next.state =
  RUNNING` at scheduler_switch.cpp:847, strictly before the IRQ-guarded actionable arm commit at
  :861-933) -> class B; (ii) W2 — same, the runner is RUNNING-labelled -> class B; (iii) W3 — every
  documented drift either *corrects* the registry to the runner (owner-resolution,
  `restore_preempted_current`) or leaves the runner RUNNING-labelled -> class A or B; (iv) the
  outgoing during W1's window is still the registry current -> class A; (v) an idle AP is class B by
  `is_idle_task` even when labelled READY (`create_ap_idle`, scheduler_registry.cpp:667); (vi) the
  BSP's own runner is class A, the local `current`, or covered by the existing live-RSP predicate;
  (vii) a task the AP could dispatch within the loop is class B by `is_queued_on`.
  **(r6, R27) Capacity accounting (the array cannot overflow):** A <= `CONFIG_MAX_CPUS-1` = 7;
  B <= `CONFIG_MAX_TASKS` = 64 (bounded by `task_count()`) minus A-duplicates; C <= `CONFIG_MAX_CPUS-1`
  = 7 (one per AP per publish); total <= 71 < 72 = `CONFIG_MAX_TASKS + CONFIG_MAX_CPUS`. Every append
  site additionally carries a defensive `if (g_frozen_count >= capacity) { one-shot log; break; }`, so
  a future membership change fails loudly instead of overrunning `.bss`.
  **Scope limit, stated (not overclaimed):** a *pre-`:847`* incoming is neither a registry current nor
  RUNNING-labelled — and that is correct, because the arm is not yet actionable (`:728` publishes only
  `load_rsp_from`; the apply requires `save_rsp_to` + a generation match at `:906-918`), so the task
  is not executing at freeze time. It becomes a runner only after a committed arm, which is exactly
  what INV-9 covers. INV-8 therefore claims *freeze-instant* completeness only.
- **INV-SMP-RESTORE-9 (post-freeze completion coverage and its residual) — new in r5, R19.** A task
  that starts executing after the freeze is covered by two mechanisms: (a) the **class-C detector** at
  the publish site, which compares `current_on_cpu(c)` with the freeze-time value and, on divergence,
  applies the class-A scheduling repair + stack skip + one-shot log, and (b) the **live belt**
  (`is_current_on_any_cpu(t)`) evaluated per entry inside the stack loop, which performs the same
  inline scheduling repair for a task that became current after the publish. Because the publish
  carries the live value (INV-4), the belt reads a truthful registry — this is what the r4 re-stale
  defeated. **Residual (documented, not eliminated):** a completion landing inside one entry's
  belt-check -> `memcpy` interval (tens of cycles to a few microseconds for a 64 KiB stack) can still
  be torn. It requires an AP-side wake + dispatch of *that* task in that exact interval; `is_queued_on`
  membership removes the already-dispatchable case, leaving only tasks woken during the window (a
  BSP-side wake is impossible — the BSP is IF=0 and issues no IPC inside the window). **(r6, R29a)
  `is_queued_on` itself walks the per-CPU buckets lock-free, so its read can tear against an AP-side
  splice/enqueue**: over-freeze is safe and under-freeze of a queued-but-not-running task is safe (it
  cannot start inside the window), so a torn read only **microscopically widens** this same residual —
  it adds no new hole and needs no extra guard. Detection: the
  post-restore `[DIAG-SCAN]` frame scan and the AP heartbeat. Elimination needs a real park or the
  production rewind exemption — both owned by the TRACKED FOLLOW-UP issue. This residual is the only
  known hole in the design and must be quoted in the gate report if a run fails without another
  attribution.
- **Concurrency boundaries (unchanged).** The whole of `snapshot_restore()` runs with BSP IF=0
  (`arch::IrqGuard` at 894 plus the `[IRQ-INV]` net). The AP keeps its own IF state and may be
  inside a kernel task, a user task or an ISR at any instant. `MemPool` / `PMM` / kslot restores are
  BSP-only byte operations — covered by the widened window (no AP dispatch) **plus** the
  AP-non-allocating assumption recorded in the risks and in the spec (R6).
- **ResourceTracker:** zero new tracked resources. The containment re-writes existing TCB fields;
  the stack skip replaces a `memcpy` with a no-op; **no pin is taken anywhere in this plan** (r3
  removed the r2 pin scheme), so the containment writes no `MemPool` metadata at all.
- `rebuild_ready_queue()` resets/relinks **every** CPU's queue and is read lock-free by the AP tick
  (issue #197) -> it stays inside the window.

## STEP-BY-STEP CHANGES

All steps are in `src/kernel/test/test_isolate.cpp` unless stated. Line numbers are the current
tree (the TEMP-DIAG revert shifts them; re-anchor by the quoted landmark comments).

### Phase 1 — window-bound containment (the #678 fix; self-contained and revertable alone)

1. **Containment state and helpers (r5: one entry array, two repairs)**, next to the existing
   snapshot globals (~118-150); no allocation, no serial, all in `.bss`:
   - `struct FrozenEntry { uint64_t cpu; uint8_t cls; TaskControlBlock *t; TaskContext ctx; uint16_t isr_depth_save; };`
     `static FrozenEntry g_frozen[CONFIG_MAX_TASKS + CONFIG_MAX_CPUS];` + `static uint64_t g_frozen_count;`
     (72 entries, ~21 KB `.bss` worst case — never on the harness stack; `cls` is A or B and selects
     the *scheduling* treatment only). **Every** entry carries its `TaskContext` + `isr_depth_save`
     (R18: the r4 pointer-only class B was the S1 defect).
   - `static bool frozen_remote_is(const TaskControlBlock *t) noexcept` — pointer scan, early
     `return false` when `g_frozen_count == 0`.
   - `static bool frozen_is_current_class(const TaskControlBlock *t) noexcept` — true when the entry
     is class A (used by the repair to decide the scheduling treatment).
   - `static void freeze_remote_currents() noexcept` — two passes, one array:
     *Pass A (registry currents, r3 semantics):* `for (uint64_t c = 1; c < CONFIG_MAX_CPUS; ++c)`,
     `auto *t = Scheduler::current_on_cpu(c);`; skip null / `t == Scheduler::current_task()` /
     `t->magic != TCB_MAGIC`; verify membership **read-only** against the captured task array
     (`n = *reinterpret_cast<const uint64_t *>(g_snapshot + off_sched_misc())`, scan
     `TaskControlBlock *const *arr = reinterpret_cast<TaskControlBlock *const *>(g_snapshot + off_sched_tasks())`
     for `arr[i] == t`, `i < n`). On a miss run the **step-8 fail-closed terminator** and stop — this
     runs before any restore step, which is why the panic lives here. On a hit append
     `{c, cls = A, t, t->context, t->isr_depth_save}` **after** the capacity guard
     `if (g_frozen_count >= CONFIG_MAX_TASKS + CONFIG_MAX_CPUS) { one-shot
     `[SMP-RESTORE] frozen capacity reached (class A)`; break; }` **(r6, R27)** — it cannot bind
     (A <= 7) but fails loudly if a future membership change breaks the accounting.
     *Pass B (live / idle / AP-dispatchable superset, r5):* `for (uint64_t i = 0; i < Scheduler::task_count(); ++i)`,
     `auto *t = Scheduler::task_at(i);`; skip null / `t->magic != TCB_MAGIC` / already frozen;
     append `{0, cls = B, t, t->context, t->isr_depth_save}` (same capacity guard, one-shot
     `[SMP-RESTORE] frozen capacity reached (class B)`) when
     `t->state == TaskState::RUNNING || Scheduler::is_idle_task(t) ||`
     `(c >= 1 && Scheduler::is_queued_on(*t, c))` for any AP `c`. Stop at the array bound (cannot
     overflow: `task_count() <= CONFIG_MAX_TASKS`). **No membership check and no panic for class B** —
     a non-baseline RUNNING/queued task is a test leftover; freezing it is harmless and aborting the
     suite for it would turn a benign shape into an outage.
     `is_current_on_any_cpu()` is deliberately **not** used here (it reads the registry class A covers).
   - `static void repair_frozen_entries() noexcept` — **(r5: iterates EVERY entry; two repairs, R18)**
     — per entry: first the INV-7 gate
     `entry.t->magic == TCB_MAGIC && Scheduler::find_task(entry.t->id) == entry.t`; on failure mutate
     **nothing** for that entry (no context, no `isr_depth_save`, no state, no queue flags) and emit
     one-shot `[SMP-RESTORE] repair skipped: frozen index=<i> not in restored task set` (the frozen
     index, not the untrusted id — code-audit S3 #2). On success:
     **(1) context repair, both classes (INV-3c):** `t->context = entry.ctx;`
     `t->isr_depth_save = entry.isr_depth_save;`
     **(2) scheduling repair, class A only (INV-3):** `t->state = TaskState::RUNNING;`
     `t->in_ready_queue_ = false; t->in_edf_queue_ = false; t->runq_next_ = nullptr;
     t->runq_prev_ = nullptr; t->edf_next_ = nullptr; t->edf_prev_ = nullptr;` (class B keeps the
     restored scheduling state so it stays normally dispatchable — INV-3b).
   - `static void publish_carry_live(const SchedPerCpuPod &snapshot_pod) noexcept` — **(r5, R19)** —
     `static SchedPerCpuPod s_pod;` (`.bss`, ~2 KB): `s_pod = snapshot_pod;` (copy from the snapshot
     buffer), then for every `c = 1..CONFIG_MAX_CPUS-1`: read `live = Scheduler::current_on_cpu(c)`
     **before** any write and set `s_pod.current[c] = live` (the *live* value — never the snapshot's,
     never the freeze-time one); if `live` differs from the freeze-time class-A entry for `c`, run
     the **class-C detector**: one-shot
     `[SMP-RESTORE] post-freeze switch cpu=<c> old=<id> new=<id>`, **append a class-C entry**
     `{c, cls = C, live, t->context, t->isr_depth_save}` (capacity guard: C <= `CONFIG_MAX_CPUS-1` = 7,
     so <= 71 total; one-shot `[SMP-RESTORE] frozen capacity reached (class C)` + skip the append if it
     ever binds) to `g_frozen[]` so `frozen_remote_is()` covers
     it in the stack loop and in both TCB-block-writer guards (the context repair has already run, so a
     C entry is never re-applied — its `ctx` field is unused), then run the class-A scheduling
     repair on `live` (INV-3, INV-7 gated — if `live->magic != TCB_MAGIC || find_task(live->id) !=
     live`, **mutate nothing**, emit one-shot
     `[SMP-RESTORE] post-freeze switch target not in restored set ptr=0x<p>` (the **pointer**, never the
     untrusted id — R25/code-audit S3 #2), and still append it as class C for the stack skip). Finally
     **one** `Scheduler::restore_percpu(s_pod);` call at the step-5 site. Net effect: the AP's
     registry is left exactly as the AP left it (no re-stale), and the snapshot's/freeze-time values
     are never installed.
   **(r3, R8: the r2 `contain_unregistered_frozen_after_pool_restore()` helper is deleted — there is
   no post-rewind hook in this plan; see step 8 for the replacement and why the pin could not work.)**
2. **Window + freeze binding (r2, [S1]).** In `snapshot_restore()`: **move**
   `Scheduler::quiesce_enter();` from 1534 to immediately after the canary-check block and **before**
   the pre-existing clear / `drain_zombie_list()` block (~975-1000), and **place**
   `freeze_remote_currents();` as the **very next statement**, with the comment: "INV-SMP-RESTORE-1:
   the adjacency of these two calls IS the invariant. `quiesce_enter()` is the first
   scheduler-touching statement (flag + cancel-all); the freeze must sample after the cancel-all and
   before any other scheduler call. `cancel_pending_switch_cpu()` never touches `cpu_ctx(c).current`,
   so the sampled values are unchanged but are now taken inside the enforced window."
   No early `return` may be introduced between the two calls, and the function keeps exactly one
   `quiesce_exit()` on its single straight-line tail (Phase 2 moves it; in Phase 1 the existing exit
   at 1898 stays, which is still after the entry, so the window is strictly wider and balanced).
3. **Stack-loop skip predicate + the belt repair** (1689-1696): keep the two existing clauses, add
   the frozen predicate, and give the belt branch its own repair:
   ```
   bool skip = (t == current) || on_live_stack || frozen_remote_is(t) ||
               Scheduler::is_current_on_any_cpu(t);   // belt
   if (!skip) { ...existing guards, then the memcpy... }
   else if (!frozen_remote_is(t) && t != Scheduler::current_task() &&
            Scheduler::is_current_on_any_cpu(t)) {
       // Belt-only skip: t became current AFTER the publish (INV-9 (b)). Its context.rsp is
       // dead (a running task saves before any load) so skipping the stack is safe, but its
       // restored state may be READY+queued -> class-A scheduling repair. **Gate FIRST
       // (r6, R25): the pointer came from a live cross-CPU registry read; never mutate or
       // splice a possibly-garbage TCB into the runq.**
       if (t->magic != TCB_MAGIC || Scheduler::find_task(t->id) != t) {
           one-shot [SMP-RESTORE] late current not in restored set ptr=0x<p>   // pointer, no id
           // mutate nothing; fall through to the existing per-entry `break` (the belt
           // branch is terminal for this matched task — do NOT `continue` the inner
           // task-search loop, which would leave the outer kstack entry half-handled)
       }
       t->state = TaskState::RUNNING;
       if (t->in_ready_queue_ || t->in_edf_queue_) Scheduler::dequeue_ready(*t); // typed detach
       one-shot [SMP-RESTORE] late current id=<id> (belt repair)
   }
   ```
   **(r5)** The belt is no longer "dead by design": with the carry-live publish (INV-4) it is the
   *second* post-freeze completion detector (INV-9 (b)), and the r4 failure mode — the publish
   re-staling the registry so the belt read a stale value — is gone. It stays **permanently** (one
   compare per task); do not remove it in later cleanups. **(r2, [S3]) documented intent.**
4. **Validated frozen repair (both repairs)** — after `Scheduler::restore_task_fields(task_fields);`
   (1570) and **before** `Scheduler::rebuild_all_tasks();` (1578): `repair_frozen_entries();` with a
   comment naming `restore_task_fields`'s unconditional `t->context = ...`
   (scheduler_snapshot_fields.cpp:101) and `isr_depth_save` (:106) as the reason **the context repair
   must follow it for every frozen entry** (INV-3c), plus the class-A-only scheduling repair (INV-3).
   **Ordering is load-bearing twice:** the context repair must come after the field rewind (else it is
   overwritten) and the scheduling repair before `rebuild_all_tasks()`/`rebuild_ready_queue()`, which
   route only on `state == READY` (scheduler_queue.cpp:676-704).
5. **Single publish carrying the LIVE currents (r5, R19)** — replace r3's
   `Scheduler::restore_percpu(*percpu);` (1598) + immediate republish with **one** call:
   `publish_carry_live(*percpu);` at the same site, before the x86 TPR-shadow block (1601).
   INV-4 comment: the id table was restored in order step (3), therefore visible here; the BSP current
   is still owned by the RSP-match identification below; the snapshot's **and** the freeze-time AP
   currents are never installed (W4 gone, and no re-stale of post-freeze completions); the class-C
   detector runs inside this call. The switch atoms still come from the snapshot pod (INV-5,
   Assumption A1) — **the trade (R24):** an AP arm / `need_resched` raised in (freeze, publish] is
   discarded by this write; safe because pre-freeze arms were already cancelled by `quiesce_enter()`,
   the atom write is generation-ordered, and a discarded arm only defers a switch to the AP's next
   tick (it can never name a rewound frame). r3's capture-then-patch preserved such arms; r5 trades
   that for eliminating the re-stale.
6. **Exclude frozen tasks from the two later TCB-block writers:**
   - "Validate per-task context.rsp" (1787-1825): after `if (t == cur) continue;` add
     `if (frozen_remote_is(t)) continue;` — otherwise a live remote rsp outside
     `[kernel_stack, kernel_stack_top)` would be *reinitialised* to
     `kernel_stack_top - sizeof(TaskContext)`, i.e. an iret frame that was never set up.
   - "Post-restore frame sanity scan" (1827-1864): same guard (prevents false
     `[DIAG-SCAN] ZEROFRAME` rows for live stacks).
   **(r5)** Both guards use `frozen_remote_is(t)` (A ∪ B); class-C tasks are already covered because
   the detector adds them to the frozen array (`g_frozen[]` gains a class-C entry) before the stack
   loop, so a single predicate covers all three classes.
7. **INV-5 probe — CONFIG_DEBUG, log-only, never mutating (r2, [S2]).** At the top of the
   "Refresh snapshot scheduler state" block (~1984, before the recapture reads the pods):
   `#if defined(CONFIG_DEBUG)` `static SchedPerCpuPod s_verify_pod; Scheduler::capture_percpu(s_verify_pod);`
   then for `c = 1..CONFIG_MAX_CPUS-1`, if `load_rsp_from[c] != 0 || save_rsp_to[c] != 0 ||
   next_task_id[c] != UINT64_MAX` emit **one-shot**
   `[SMP-RESTORE] arm present on cpu <c> (load=... save=... next=<id>)` and nothing else. No cancel,
   no `quiesce_enter()/quiesce_exit()`, no repair — see INV-5 for the reason and for the triage
   meaning of a nonzero observation.
   **(r5, R20)** Also one-shot in the same block: counts **and ids**, bounded —
   `[SMP-RESTORE] frozen A=<n> B=<m>` followed by `[SMP-RESTORE] frozen A ids=[i0,i1,...]` and
   `[SMP-RESTORE] frozen B ids=[i0,...]` with at most **16 ids per class** and a `+N more` suffix
   (no unbounded serial, no allocation). This is the observable form of INV-8 **and the input the
   attribution table needs**: the landing rule ("never an unattributed flake") is only executable if
   the gate log carries the frozen ids, because two of the attribution cells compare a panic-dump id
   against frozen membership. **Census naming (R22):** `[SMP-RESTORE] frozen ...` = *our* one-shot
   (frozen ids/counts); `[S582-CENSUS] id=/st=/inrq=` = the **panic dump's** per-task census
   (global_state.cpp:1097-1108). The attribution table names which one each cell uses. The comment
   must say: "release relies on construction (INV-5 i/ii/iii); this probe is observability, not
   enforcement (**R5**)".
   **(r6, R29b) Scope of every one-shot here and in steps 3/5:** the latches are `static bool`, i.e.
   **per boot**. Every `qemu_test.py` run is a fresh boot, so the gate reads each line's first fire; a
   *second* firing inside one boot is suppressed by design and must never be read as "no event" — take
   the gate evidence from whole-run logs, one boot per run.
8. **Fail-closed terminator for the unregistered shape (r3; supersedes the r2 pin scheme, R8).**
   The terminator is invoked from `freeze_remote_currents()` (step 1/step 2), i.e. **before every
   restore step** — the last moment at which the shape can be handled coherently. Behaviour, in
   order: (a) one-shot `Logger::error("[SMP-RESTORE] live AP task id=%lu on cpu %lu absent from the
   restored snapshot set - harness contract violation: AP-affine tasks must join/drain before the
   test returns")`, then (b) `panic("snapshot_restore: live AP task absent from restored
   snapshot set")` and halt.
   **Release behaviour is identical** — no `#if`, no debug-only branch: `snapshot_restore()` has no
   production caller (the runner arms it via `run_filtered`/`run_suite` only), so a production boot
   is untouched while a release test build fails closed exactly like a debug one.
   `panic(const char*)` is already declared by `assert.hpp`, which this TU includes (line 25) —
   call it bare, as `scheduler_smp.cpp` does; no new include and no production API is needed.
   **Why a panic and no containment (the r3 correction).** `MemPool::restore_pool_data()`
   (mempool.cpp:330-340) unconditionally `memcpy`s over every pool block, so by the time any
   post-rewind hook could run the live TCB's bytes are already destroyed; and because a
   test-created task's block was free at capture time, `restore_pool_meta()` (mempool.cpp:272-312)
   puts it back on the free list, where `MemPool::pin_block()` trips
   `ENSURE(!pool.is_block_freed(block_idx))` (mempool.cpp:367-368; ENSURE always panics) instead of
   pinning. There is therefore **no test-only containment available**; the honest choices are (i) a
   production rewind exemption inside `restore_pool_data()` (out of this plan's test-only scope —
   owned by the TRACKED FOLLOW-UP issue) or (ii) declaring the shape a fatal harness-contract
   violation, which is what this step does. Claims this replaces: no pin is taken, there is no
   "leak for the cycle", no ResourceTracker WARN path, and no debug/release behavioural split for
   this shape.
   **What this step deliberately does not do:** keep an AP-offloaded task alive across a boundary.
   That needs the production exemption; until then the contract is "join and drain before
   returning" (`poll_ap_idle`, test_tlb_shootdown.cpp:453), which every AP-affine test in the tree
   already honours.

### Phase 2 — window extension (independently revertable; the entry move is already in Phase 1)

9. **Extend the window tail and the capture side.**
   - `snapshot_restore()`: move `Scheduler::quiesce_exit();` from 1898 to immediately before the
     final `arch::sti();` (2080), so the window also covers the daemon restart and the post-reload
     **recapture** (1984-2048). Delete the now-wrong claim at 1648-1652 ("The AP simply idles
     parked"): `ap_tick()` only skips dispatch, which is exactly why Phase 1's containment exists.
   - `snapshot_create()`: move `Scheduler::quiesce_enter();` from 543 to immediately after the
     snapshot-buffer / guard setup block (i.e. before the "---- PMM ----" capture at 459), keeping
     the allocation-failure early return (440-442) outside the window. Extend the comment at
     539-542: the window must also cover the PMM / MemPool / PD / kstack **captures** (an AP
     allocation during the MemPool byte capture tears the captured pool -> a phantom allocation
     replayed by every restore).
   - Limitation to be written in the code comment **and** the spec (R6): a quiesce window stops AP
     **dispatch**; it does not stop an already-running AP syscall from holding allocator state.
     Pool/PMM/PML4-user byte safety therefore additionally rests on the suite discipline that the
     AP is non-allocating at a test boundary (every AP-affine test joins/drains — the
     `poll_ap_idle` pattern, test_tlb_shootdown.cpp:453). A future AP-allocating test must honour
     that join discipline or it silently voids this property.

### Phase 3 — binding spec parity (documentation)

10. `docs/specs/test-harness.md`:
    - **2.3 "Restore order (binding)"**: insert step 0 as the bound pair
      `quiesce_enter() -> freeze_remote_currents()` ("adjacency is the invariant; the freeze must not
      move above the cancel-all"), extend step 14 to
      `restore_task_fields -> repair_frozen_entries (validated, dual repair) -> rebuild_all_tasks ->
      restore_rqpod -> rebuild_ready_queue -> restore_percpu (live-carry pod) -> RSP-match re-id`, mark
      steps 18/19 as "local current **and** every frozen remote current", state that the window spans
      steps 0..22, and add the R6 sentence verbatim: *"The window stops AP dispatch only.
      Pool/PMM/PML4-user byte safety additionally assumes the AP is non-allocating at the test
      boundary (poll_ap_idle join discipline); an AP-allocating test must join before returning or it
      voids this assumption."*
    - **(r5)** Step 0 of 2.3 must name the set and the two repairs verbatim: *"frozen set = class A
      (per-CPU registry currents) ∪ class B (every live task labelled RUNNING, every idle task, every
      task queued on an AP). EVERY frozen entry gets its freeze-time TaskContext/isr_depth_save
      re-applied (context repair); only class A (and any post-freeze completion, class C) is forced
      RUNNING and dequeued (scheduling repair); class A is additionally fail-closed against the
      snapshot task set."*; step 14's tail becomes `... -> restore_percpu(pod whose current[c] is the
      LIVE registry value, read at publish time) -> RSP-match re-id`, and the spec must state the
      INV-9 residual (a completion landing inside one entry's belt-check->memcpy interval) so a future
      reader does not mistake the design for airtight.
    - **7 invariant table**: add the `SMP-RESTORE` rows (referencing #678, INV-1..8, including
      **INV-3b** class-B scheduling-read-only, **INV-3c** context repair for every entry, **INV-8**
      freeze-time completeness and **INV-9** post-freeze coverage + residual) and three notes:
      *"quiesce != AP parked; dispatch-only skip"*;
      *"INV-SMP-RESTORE-5 is a construction property; its probe is CONFIG_DEBUG-only and log-only —
      release has no enforcement point (R5)"*; and
      *"the frozen set is a SUPERSET of the registry currents: `cpu_ctx(c).current` is not the live
      truth (apply-side RSP swap precedes the publish, isr_stubs.asm:361 vs :423), so a registry-only
      freeze is a defect — see INV-8"*;
      *"every frozen entry is context-repaired (INV-3c): skipping only the stack rewind would leave a
      live stack paired with a snapshot rsp — the r4 defect"*; and
      *"the publish carries the LIVE per-CPU current (never the snapshot's or the freeze-time value);
      class C + the stack-loop belt cover post-freeze completions (INV-9, residual stated)"*.

## TRACKED FOLLOW-UP (must be filed **before** landing; the commit message carries its number)

Templates live in `.github/ISSUE_TEMPLATE/`. The body below is copy-ready.

- **Title:** MemPool rewind exemption for a live AP-current task (snapshot_restore) + structural test
- **Labels:** `bug`, `kernel:scheduler`, `severity:S2`, `sil3-relevant`
- **Body:**
  > **Context.** `snapshot_restore()` (src/kernel/test/test_isolate.cpp) freezes the live
  > remote-current set (class A ∪ class B, plan #678 r5) and repairs it. One shape **cannot be contained in
  > the test harness at all**: a task that is a CPU's current at restore entry but is **absent from
  > the snapshot's task set** (a test dispatched it to the AP and did not join/drain). The restored
  > `all_tasks_` / `id_table_` do not contain it and `MemPool::restore_pool_data()`
  > (mempool.cpp:330-340) unconditionally rewrites every pool block, so the live TCB's bytes are
  > destroyed before any post-rewind hook could run; when the block was free at capture time,
  > `restore_pool_meta()` puts it back on the free list and `MemPool::pin_block()`
  > (mempool.cpp:358-371) trips `ENSURE(!is_block_freed(...))` — a panic, not a pin.
  >
  > **Current handling (r3; unchanged in r4 — the terminator stays class-A-only).** Fail-closed in **both** builds: the freeze loop in
  > `freeze_remote_currents()` one-shot-logs `[SMP-RESTORE] live AP task id=<id> on cpu <c> absent
  > from the restored snapshot set - harness contract violation` and then
  > `panic("snapshot_restore: live AP task absent from restored snapshot set")` **before any restore
  > step**. There is no containment, no pin, and no release/debug split; the harness relies on the
  > join discipline (`poll_ap_idle`) for legitimacy, and panics when it is violated.
  >
  > **Mechanism.** (1) test task T is created with AP affinity and dispatched on CPU1; (2) T does not
  > join/drain before the test returns; (3) `snapshot_restore()` freezes T as a remote current;
  > (4) `restore_state()` reinstalls the baseline task set (T absent); (5) `restore_pool_data()`
  > rewinds the pool bytes, so T's block becomes allocatable again; (6) the AP switches away from T
  > and writes its live RSP into the recycled block.
  >
  > **Evidence.** The #678 hardware data watchpoint on the AP idle ISR return-address slot (the
  > motivating defect), plus the deterministic freeze-time diagnostic above (reproduce by abandoning
  > an AP-affine task across one boundary).
  >
  > **Ask.** (a) Production: a rewind **exemption** — `MemPool::restore_pool_data()` skips a
  > caller-supplied skip-list of live blocks and leaves those blocks off the free list (a
  > `pin_block`-shaped update that does not go through the `ENSURE(!freed)` gate), so a legitimately
  > AP-offloaded task can survive a boundary; (b) QE structural test
  > `smp_restore_remote_current_survives`: abandon an AP-affine task across one boundary and assert
  > (i) the freeze-time diagnostic + panic fire, (ii) after (a) lands, the task survives with intact
  > `context.rsp` and the boundary stays clean; (c) audit the `poll_ap_idle` join discipline for
  > every AP-affine test and encode it in the test-harness spec 1 cookbook.
  >
  > **Out of scope here:** the #678 frame-rewind / TCB-field defect itself (fixed by plan #678 r3,
  > Phase 1). This issue owns only the shape where an AP task must legitimately outlive a boundary.
  >
  > **Note on the pre-existing pins (R9, unchanged by #678).** `snapshot_create()`'s baseline TCB
  > pins are re-captured by the post-reload recapture (`capture_pool_meta`, test_isolate.cpp:2017-2023),
  > so they become permanent baseline state by design; the deliberate test-pin rollback
  > (`restore_pool_meta`, mempool.cpp:284-288) still removes test-added pins. Any exemption added by
  > ask (a) must decide its own persistence rule explicitly.

## CROSS-ARCH IMPACT

- Arch-neutral by construction: `Scheduler::current_on_cpu()` / `find_task()` / `capture_percpu()` /
  `restore_percpu()` are declared arch-independently (scheduler.hpp:1273, 1278, 1543) and the repair
  copies the **whole** `TaskContext` struct rather than using `TASK_STACK_PTR` — no per-arch field
  naming (`rsp` / `sp_el0` / `sp`) appears in new code. The existing `TASK_STACK_PTR` local-current
  fix-up stays untouched.
- `CONFIG_MAX_CPUS == 8` on all three arches (nexios_config.h:64 + the three `hal/percpu.hpp`
  duplicates). On a 1-CPU boot class A is empty (`current_on_cpu(1..7)` are `nullptr`) and class C can
  never fire; class B still fills (the BSP harness, the BSP idle and any RUNNING-labelled task), and
  it is a **behavioural delta, not a no-op** (R23): the BSP idle's (and any other RUNNING-labelled
  task's) kernel stack is now spared from the rewind and its `context`/`isr_depth_save` are kept at
  the freeze-time values. Benign — an idle stack has no consumer, the BSP's own runner was already
  spared by `t == current`/`on_live_stack`, and the pair stays self-consistent (INV-3c) — but it must
  be verified empirically: the TCG `selftest` and `all` classes are the gate for the single-CPU leg.
  Arch-neutrality: pointer comparisons, `state`/`is_idle_task`/`is_queued_on` reads, and the existing
  arch-neutral whole-`TaskContext` copy; no `#if`, no fallback path.
- x86_64: full upside (the failing configuration); the TPR-shadow block is untouched (own-CPU
  re-assert keeps INV-TPR1).
- aarch64 / riscv64: identical code path; `smp_multicpu` is a documented **hole** there (#525,
  test-harness.md 8), so their evidence is build+link green plus their existing `smp` /
  `core_sched` / `selftest` classes at baseline. `create_ap_idle()` (the AP-idle model this fix
  protects) is shared by all three.
- No production kernel file, no asm and no build-system file is touched -> the same C++ compiles on
  all three arches.

## TEST STRATEGY

Stub-first per PROMPT-dev.md; the optional QE test's docstring + assertion skeleton lands first and
the body is QE-owned (`testbed` lane).

- **Control tallies already on record (r4 baseline for comparison):** pre-r3 ~1/3 clean (5-run
  control), r3 23/30 clean across two 15-run batches (A: 11 clean + 2 `scheduler_lock_ unreleased` +
  1 host TIMEOUT + 1 `:419`/`:624`; B: 12 clean + 2 `zombie_count` + 1 `:419`/`:624`). Both batches
  are re-quoted in NEW EVIDENCE; the r4 gate must beat 23/30 and reach 15/15.
- **Post-change gate (r4):** `python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class smp_multicpu`
  on the KVM station, **15 consecutive runs, 15/15 PASS**, TEMP-DIAG reverted, r5 code in tree. Watch
  for `[678STALL]`, `ISR=0xE0`, watchdog TIMEOUT, `[SMP-RESTORE] arm present` (absent or explainable
  per INV-5), `[SMP-RESTORE] live AP current ... absent` (must be absent), the one-shot
  `[SMP-RESTORE] frozen A=<n> B=<m>` counts **and their bounded id lists** (quote both: a large B
  means many mislabelled tasks, and the ids are what the attribution table compares against), and
  `[SMP-RESTORE] post-freeze switch cpu=<c> old=<id> new=<id>` (a class-C event — quote it; it is the
  INV-9 signal and the first thing to look at if a run fails without another attribution).
- **Attribution of the residual signatures (r5, R17/R20).** Two of the three observed failure classes are
  *not* self-evidently the AP wedge, so the gate run must separate them before "fixed" is claimed:
  | Signature | Same wedge (M1) if | Different mechanism if |
  |---|---|---|
  | `:419` AP witness never dispatched / `:624` teardown purge | `arch::per_cpu[1].irq_entry_tsc` stops advancing; `ISR=0xE0` latched; the witness id appears in `[SMP-RESTORE] frozen A ids=[...]` (our census, R20) | heartbeat advances but the witness still never runs -> dispatch/routing defect (queue/affinity), not a rewind |
  | `KERNEL PANIC: sched: scheduler_lock_ unreleased` (`s582_failclosed`, global_state.cpp:1041-1141) | `[S582-FC]` shows `arm=<id>` with `slock_depth=0`, `holder=` an **AP** task, and that id's `[S582-CENSUS] id=/st=/inrq=` row reads `st=RUNNING inrq=0` (the **panic-dump** census, R22) -> the AP died holding/inside the dispatcher (wedge) | `holder=` the **BSP** task or `slock_depth>0` on the panicking CPU -> BSP re-entrancy (different bug); `arm=0` with `is_locked=0` -> park-path latch (issue #582), not this defect |
  | `test_smp_sched.cpp:629` `zombie_count() != 0` (that test asserts a clean list *before* its own experiment, so the zombie is inherited) | the zombie id equals the last `[S582-FC] arm=` id **or** appears in `[SMP-RESTORE] frozen A ids=[...]`, and the AP heartbeat is frozen -> same wedge, one test later | heartbeat advanced across the boundary and `is_current_on_any_cpu(zombie)` is still true -> the AP never left that task (join discipline), **or** a post-freeze completion re-staled the registry -> **INV-9 residual**, which gets its own issue; it is *not* the unregistered-shape exemption the follow-up owns (r5, R24) |
  Every gate run must therefore capture the **full** `[S582-*` dump and the `per_cpu[1].irq_entry_tsc`
  progression; a PASS-labelled panic still counts as a gate failure.
- **AP-liveness forward invariant (already in tree):** class `smp` ->
  `smp_verify_ap_ticks_when_present` (test_smp_verify.cpp:57) samples `arch::per_cpu[1].irq_entry_tsc`
  twice across a TSC wait and fails on a wedged AP; it runs after every `snapshot_restore()` in that
  class.
- **Local (non-KVM) TCG classes, x86_64 debug:** `selftest`, `core_sched`, `scheduler_core`,
  `ipc_core`, `smp`, then `all` once. 0 FAILED; `TIME` within the last-5 `*-testhistory.txt` range
  (Phase 2 widens the window -> TIME drift is the signal; >10 % regression on `ipc_core`/`smp` means
  re-scoping Phase 2, i.e. revert step 9 only).
- **3-arch build/link:** debug **and** release for `x86_64`, `aarch64`, `riscv64`
  (`tools/meson/build.sh`); plus `smp`, `core_sched`, `selftest` on aarch64 and riscv64.
- **Release-build evidence (r3, R10 — paste the output into the audit/issue comment):**
  ```
  # Both build types emit src/kernel-debug.elf, under per-type builddirs
  # (tools/meson/qemu_test.py:902-923: build/meson-<arch> and build/meson-<arch>-release).
  DBG=build/meson-x86_64/src/kernel-debug.elf
  REL=build/meson-x86_64-release/src/kernel-debug.elf

  # 1) INV-5 probe is DEBUG-only: expect 1 for debug, 0 for release
  for e in "$DBG" "$REL"; do printf '%s = ' "$e"; strings "$e" | grep -c 'SMP-RESTORE] arm present'; done
  # expected:  build/meson-x86_64/src/kernel-debug.elf = 1
  #            build/meson-x86_64-release/src/kernel-debug.elf = 0

  # 2) The fail-closed terminator ships in BOTH builds: expect 1 and 1
  for e in "$DBG" "$REL"; do printf '%s = ' "$e"; strings "$e" | grep -c 'absent from restored snapshot set'; done
  # expected:  build/meson-x86_64/src/kernel-debug.elf = 1
  #            build/meson-x86_64-release/src/kernel-debug.elf = 1

  # 3) No post-rewind pin/mitigation helper survives in the TU: expect no output
  grep -n 'contain_unregistered_frozen_after_pool_restore' src/kernel/test/test_isolate.cpp

  # 4) the frozen-id census is DEBUG-only: expect 1 for debug, 0 for release
  for e in "$DBG" "$REL"; do printf '%s = ' "$e"; strings "$e" | grep -c 'frozen A='; done
  # expected:  build/meson-x86_64/src/kernel-debug.elf = 1
  #            build/meson-x86_64-release/src/kernel-debug.elf = 0
  ```
  If the build directories are named differently (e.g. a scratch tree), enumerate with
  `find build -name 'kernel-debug.elf'` and map debug/release by path, then run the same loops.
- **Gates:** `make check-style` (Errors: 0), `graphify update .`, and the follow-up issue exists with
  its number referenced in the commit.
- **Optional QE test (stub-first, `testbed`):** `smp_restore_remote_current_survives` — canary a word
  into the AP idle TCB's `context.rsp` before a guarded no-op boundary and assert it is unchanged
  after; plus the abandon-an-AP-task variant from the follow-up issue.

## ROLLBACK

- **Phase 1** is a single file (`src/kernel/test/test_isolate.cpp`; it contains the quiesce **entry**
  move + A∪B freeze + dual repair + class-C detector + carry-live publish + probe + fail-closed
  terminator):
  `git checkout -- src/kernel/test/test_isolate.cpp` restores exact prior behaviour, and because the
  entry move and the freeze live in the same phase, no ordering half-state can survive a revert
  (INV-1 is either fully satisfied or fully gone).
- **Phase 2** (window tail move + capture-side move) reverts independently: if the tail move is
  reverted alone the window still opens at the top and closes at 1898 — smaller but still correctly
  ordered.
- **The r6 delta alone** reverts by removing the belt gate (back to r5's ungated inline repair), the
  capacity guards and the corrected INV-6/INV-9 text — code-wise it is a no-op except the belt gate,
  which is the one thing r6 added to the executable path; a delta-only revert therefore re-opens R25
  and is **not** acceptable for landing.
- **The r5 delta alone** reverts by restoring the r3 versions of `freeze_remote_currents()` /
  `frozen_remote_is()` / the repair pass / the publish call — i.e. drop classes B and C, the context
  repair and the carry-live publish, going back to the registry-only freeze + capture/patch/restore.
  That is behaviourally the audited r3 build; the 23/30 tally in NEW EVIDENCE is the expected outcome
  and is the acceptance criterion for a delta-only revert.
- **Phase 3** (docs) reverts independently; if it is reverted the follow-up issue must be updated to
  note that the spec texts are missing.
- "Reverted" is accepted as: clean `git status` + one `smp` run reproducing the old counts.
- Nothing in the diff can affect a production boot: `static` helpers only, reachable exclusively from
  `snapshot_restore()` / `run_filtered` / `run_suite`.

## SIL 3 / SAFETY RISKS

- **[S1] Freeze above the cancel-all** (window/frozen-set disagreement — the r1 defect):
  Mitigation — the two calls are source-adjacent with the adjacency named as the invariant, and
  `cancel_pending_switch_cpu()` is documented not to touch `cpu_ctx(c).current`. Audit check: the
  freeze call must be the literal next statement after `quiesce_enter();` with no scheduler call
  between them.
- **[S1] Over-skipping rewinds a genuinely dead task's stack**: Mitigation — frozen only when the
  task is a CPU's *live* per-CPU `current` with valid TCB magic; the same proof obligation as the
  pre-existing `cleanup_test_tasks()` spare rule. A dead task is never any CPU's current.
- **[S1] Mutating a recycled TCB** (magic valid under a different id): Mitigation — INV-7 gate
  (`find_task(id) == t` + magic) on the context/scheduling repair *and* on the class-C repair; on
  failure zero mutations, fail-closed
  to idle; the *unregistered* shape never reaches this path because the freeze-time terminator
  (step 8) fires before any restore step.
- **[S1] Republishing a remote current the restored world does not know**: Mitigation — the
  the freeze-time fail-closed terminator (step 8) fires **before any restore step** for the
  unregistered shape, and the publish is additionally `id_table_find`-validated (fail-closed to that
  CPU's idle) for the registered-but-drifted shape. No release-path gap exists for either case; the
  remaining ask (keeping a legitimately AP-offloaded task alive) is tracked.
- **[S1] A live remote task left queued** (spec 7 "RQ"): Mitigation — INV-3 repair (validated) sets
  `RUNNING` and clears both membership flags *before* `rebuild_ready_queue()`.
- **[S1] A frozen task resuming on a mixed pair** (live stack + snapshot rsp — the r4 defect):
  Mitigation — INV-3c: every frozen entry's `TaskContext`/`isr_depth_save` are re-applied after
  `restore_task_fields()`, so the skipped stack and the rsp are always the same freeze-time triple;
  class A/C additionally never sit queued (INV-3), and the INV-7 gate means a task that cannot be
  validated is mutated *not at all* (neither half), leaving the baseline pair intact.
- **[S1] Over-freezing a class B task hides a test's stack corruption** (isolation weakening):
  Mitigation — class B is exactly {RUNNING, idle, AP-queued}; sleeping/blocked/merely-READY baseline
  tasks keep the full rewind; the over-frozen set keeps a self-consistent triple (INV-3c) so it cannot
  produce a mixed state, only a stale-but-consistent resume point.
- **[S2] The INV-9 residual** (a completion landing inside one entry's belt-check -> memcpy interval):
  Mitigation — `is_queued_on` membership removes the already-dispatchable case; a BSP-side wake is
  impossible (IF=0, no IPC in the window), so only an AP-side wake can race; detection via the
  post-restore frame scan + AP heartbeat; the cure (real park or production rewind exemption) is the
  TRACKED FOLLOW-UP. Stated in the spec so it is not mistaken for airtight.
- **[S2] Frozen array memory** (72 × ~296 B ≈ 21 KB `.bss`): Mitigation — `.bss` only (never the
  harness stack), bounded by `CONFIG_MAX_TASKS + CONFIG_MAX_CPUS`, no allocation at runtime; a size
  regression is a build-time `sizeof` assert (add `static_assert(sizeof(FrozenEntry) <= 320)`).
- **[S2] Single-publish discards an in-window AP arm** (R24): Mitigation — pre-freeze arms were
  cancelled by `quiesce_enter()`; the write is generation-ordered; a dropped arm costs one scheduling
  quantum and is re-published by the AP's next `switch_to_task`; it can never name a rewound frame.
- **[S2] Class B capacity overflow** (`CONFIG_MAX_TASKS + CONFIG_MAX_CPUS`): Mitigation — the bound is
  provable (`task_count() <= CONFIG_MAX_TASKS`), the loop stops at the bound, and a stop is reported
  by the census line (B == capacity is impossible without a registry bug).
- **[S2] Single-publish regression** (the pod is now built from the snapshot instead of re-captured):
  Mitigation — the switch atoms are the same values r3 effectively installed (r3's re-capture read
  back what `restore_percpu` had just written), `restore_percpu` keeps its own
  `id_table_find` fail-closed validation, and the INV-5 probe still observes the result.
- **[S2] Fail-closed panic aborts a suite run on a harness-contract violation** (availability, not
  safety): Mitigation — the diagnostic + id + cpu are logged before the panic, the message names the
  contract, no test in the tree can reach it today (all AP-affine tests join/drain via
  `poll_ap_idle`), and the alternative (silent use-after-free of a live TCB) is strictly worse. A
  legitimate AP-offloaded task is the TRACKED FOLLOW-UP's production-exemption work, not this diff.
- **[S2] Auto-cancelling a live AP arm** (the r1 defect): **removed** — the probe is log-only; a
  residual arm is presumed AP-live and triaged per INV-5.
- **[S2] Widened window starves a BSP wait on AP progress**: Mitigation — the window contains only
  BSP-local work (no step in the binding order waits on the AP; `reload_daemon_tasks` already ran
  inside the old window); gate on `TIME` and revert step 9 alone if it regresses.
- **[S2] Pool-byte safety rests on suite discipline** (quiesce stops dispatch, not in-flight AP
  syscalls): Mitigation — the assumption is written into the code comment and the 2.3/7 spec (R6);
  `poll_ap_idle` join discipline reviewed for AP-affine tests; no test in the tree allocates on the
  AP at a boundary today.
- **[S2] Mailbox overflow with a longer window** (`mailbox_publish` panics at `MAILBOX_SLOTS == 4`):
  Mitigation — the BSP is IF=0 and does no IPC inside the window; AP->BSP publishes drain at the
  BSP's next tick after the window; monitored assumption (the `wake mailbox overflow` panic must not
  appear in the gates).
- **[S2] `static SchedPerCpuPod` in `.bss`** (~2 KB, single writer, BSP-only; IF=0 orders the BSP's own
  writes only — see INV-6/R28 for the AP-side premise): Mitigation —
  written only inside the IF=0 window, scratch content, no cross-CPU reader.
- **[S2] Diagnostic noise**: every new line sits behind a one-shot `static bool` (like the existing
  `[DIAG-FIXUP]` / `[CANARY]` sites) and stays before the `====` terminator so verdict parsing is
  untouched.
- **[S1] Mutating an unvalidated TCB from the belt branch** (splice garbage into the runq): Mitigation
  — r6 gates the branch exactly like the class-C repair (`magic + find_task(id) == t`) and logs the
  pointer, never the id; mutation happens only on a pass (R25).
- **[S2] A belt-/C-only task's rewound `isr_depth_save`** (live frames, guessed depth): Mitigation —
  no freeze-time copy exists for those (detected after the field restore); the bound is the shared tail
  dec's saturation at 0 (`cpu_context.hpp:104-111`), so the depth under-counts and cannot wrap, and the
  AP's next save re-publishes the live depth (R26).
- **[S2] Frozen array overrun** (a future membership change): Mitigation — the accounting is stated
  (<= 71 of 72) and every append site carries a defensive bound check with a one-shot log (R27).
- **[S2] Cross-CPU TCB writes are not excluded by the BSP's IF=0**: Mitigation — INV-6 states the real
  premise (healthy-suite discipline + value-idempotence with the AP's own switch writes), and
  `scheduler_lock_` is explicitly rejected for re-introducing an AP-dependent wait (R28).
- **[S3] `is_queued_on` torn read** (lock-free bucket walk): Mitigation — over-freeze safe,
  under-freeze of a queued-but-not-running task safe; a tear only microscopically widens the INV-9
  residual (R29a).
- **[S3] One-shot suppression inside one boot** (absence is not proof): Mitigation — stated in step 7;
  the gate uses one fresh boot per run and whole-run logs (R29b).
- **[S3] The belt clause (`is_current_on_any_cpu()`)**: **r5 promotes it from "dead by design" to a
  functional detector** — the second post-freeze completion mechanism of INV-9 (b), now with an
  INV-7-gated scheduling repair in the belt branch (step 3, r6/R25). It stays permanent (one compare
  plus one gate per task, both cheap pointer/`find_task` checks).
- **[S3] Cross-arch untested legs** (`smp_multicpu` hole on aarch64/riscv64, #525): mitigated by
  build+link parity, the field-agnostic `TaskContext` copy and the shared AP-idle model.
- **[S3] Phase-debris of a partial revert** (e.g. docs reverted, code landed): the follow-up issue
  and the spec notes cross-reference each other, so a partial revert is visible at review time.

## OPEN QUESTIONS

- **Gates only, not implementation:** the KVM station (`/home/arnold/dev678-rip0`) is confirmed
  available; the open item is whether the r6 gate reaches **15/15 consecutive** or must be reported as
  a tally (e.g. "29/30, all three residuals attributed to X"). A tally is acceptable for *landing*
  only if every non-clean run is attributed with the TEST STRATEGY table **and** the residual is either
  the INV-9 belt/memcpy race, the tracked follow-up's shape, or a newly filed issue — never an
  unattributed flake. The frozen-id census (step 7) exists to make that rule executable.
- **Not a blocker, for the code audit:** if class B turns out to be systematically large in the gate
  logs (`frozen B` >> 3 + AP count), the RUNNING/queue label discipline is worth its own issue; the
  census line exists to make that call from evidence rather than from this plan.
- **Landing contingency unchanged:** the follow-up issue (TRACKED FOLLOW-UP) must exist with its
  number in the commit before landing, as r3-r6 have all required.
- **r6 executable delta is one gate** (the belt branch's INV-7 gate + the class-C pointer log); every
  other r6 change is stated premise/bound and a defensive `count < capacity` check. If the code audit
  prefers, the capacity guards may ship as a `static_assert`-only variant — no behavioural difference.
