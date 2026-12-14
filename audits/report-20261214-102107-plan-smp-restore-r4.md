# AUDIT REPORT 20261214-102107-plan-smp-restore-r4
PATCH: (plan audit — no code diff; artifact reviewed: audits/plan-678-smp-restore.md REVISION r4)
FILES: src/kernel/test/test_isolate.cpp, docs/specs/test-harness.md

## FINDINGS
- [S1] plan DESIGN (a) + INV-3b (lines 199-210, 292-296) — the "pair" proof is false: class B skips the stack rewind but nothing skips or repairs the unconditional TCB field rewind, so re-dispatched class-B tasks resume with snapshot context.rsp on a live stack
  WHY: `Scheduler::restore_task_fields()` rewrites `context`/`isr_depth_save`/`state`/queue flags for every restored task (scheduler_snapshot_fields.cpp:90-106) and the r4 repair stays class-A-only (step 4), so a registered B-only task whose snapshot says READY+queued is re-enqueued by `rebuild_ready_queue()` (scheduler_queue.cpp:676-704) and later dispatched into the plan's own defined-dangerous mixed state (rewound rsp + live stack); the "resumes at its own un-rewound context.rsp" sentence and the "parked tasks harmless" dismissal are incorrect for the same reason.
- [S2] plan INV-8 + "Not windows" (lines 164-173, 352-363) — the completeness proof misses switches in flight across the freeze: a pre-`:847` incoming is neither registry current nor RUNNING-labelled, and the single publish then deterministically re-installs the stale value over any completion in (freeze, step-5]
  WHY: RUNNING is committed at scheduler_switch.cpp:847, after the actionable arm commit (:861-933, IRQ-guarded; the :728 load alone is not actionable), and selection does not set RUNNING — so an incoming between function entry and :847 is invisible to class A and class B; when it completes post-freeze, step 5 overwrites the AP's live re-publish with the frozen/stale value (same as r3's capture+patch), and the stack-loop belt then reads stale, so the rewind it was built to prevent still fires.
- [S2] plan TEST STRATEGY attribution table (lines 659-661) — two cells compare against per-id frozen membership that the specified census never logs
  WHY: "the frozen class-A id equals the witness" and "a class-A frozen id" require a frozen-id list, but step 7 specifies only counts (`frozen A=<n> B=<m>`); the per-id `[S582-CENSUS] id=/st=/inrq=` rows live in the S582 dump (global_state.cpp:1097-1108), not the frozen census — log frozen ids one-shot or rework the cells to available observables, else a non-clean gate run cannot be attributed and the landing rule ("never an unattributed flake") cannot be executed.
- [S3] plan lines 494, 677/684/695, 183 — three r3 findings carried over unfixed: `kernel::panic(...)` is still specified although panic is `extern "C"` global (assert.hpp:29; the plan's own line 500 says bare), the release evidence still loops over the non-emitted `src/kernel-release.elf` (both build types emit `src/kernel-debug.elf` under per-type builddirs), and AFFECTED FILES still reads "this artifact (r2)"
  WHY: Mechanical leftovers; the code audit already enforced bare `panic` and the wrong glob makes the release half of R10 checks vacuous.
- [S3] plan line 660 — "the census row for that id" is ambiguous between two censuses
  WHY: The `[S582-CENSUS]` rows (global_state.cpp:1097-1108, per-id with st/inrq) and the new frozen A/B counts are different observables; name which one each attribution cell uses.
- [S3] plan CROSS-ARCH (lines 625-628) — "single-CPU behaviour identical by construction" overstates: class B newly spares the BSP idle (and any RUNNING-labelled) stack from the rewind on single-CPU too
  WHY: Benign (an idle stack has no consumer; TCG `selftest`/`all` gates will confirm empirically) but it is a behavioural delta, not a no-op — state it as such.
- [S3] plan R15/step 5 — single-publish deterministically discards AP arms and need_resched flags raised during (freeze, step-5], where r3's capture-then-patch preserved them
  WHY: Misuse-only exposure (a healthy AP idle never arms; quiesce already cancelled pre-freeze arms), but the trade for eliminating the W4 transient must be stated, not silent.
- [S3] plan attribution zombie-row — "the republish re-installed a stale current" is misrouted to the follow-up issue
  WHY: r4 has no republish (single publish with frozen patch); a stale-frozen current is an r4-mechanism residual (the S2 above), not the unregistered-shape exemption the follow-up owns — reword or file separately.

## PATCH
No machine patch applies: this is a plan-artifact audit (no code diff under review). The S1/S2 items above are the required planner corrections (minimum coherent core: capture ctx/isr_depth_save in Pass B with a gated re-apply leaving state/queue untouched — safe for parked tasks since freeze-time ctx equals parked ctx — plus a freeze-visible in-flight class such as READY+dequeued+noncurrent and a publish that does not re-stale post-freeze completions); S3 items are exactness notes. No src/ or plan file was modified by this audit.

## VERIFICATION (r4 claims checked against the tree)
- R14/W1 mechanism — VERIFIED. `isr_stubs.asm:315` saves outgoing RSP, `:361` loads the incoming stack, `:423` publishes via `scheduler_on_context_switch`; `next.state = RUNNING` at scheduler_switch.cpp:847 strictly precedes the IRQ-guarded arm commit (:861-933) and the epilogue, and the :728 load alone is not actionable (apply requires `save_rsp_to` + generation, :906-918) — a post-commit incoming is RUNNING-labelled, so class B covers W1/W2 as claimed.
- R15/W4 transient — VERIFIED as specified: building the pod from the snapshot buffer and patching before the single `restore_percpu()` means snapshot AP currents are never installed; `restore_percpu` keeps its `id_table_find` fail-closed validation, mailbox clearing, and TPR ordering (TPR block untouched after the publish site).
- R13/R16/R17 structure — present: two-class freeze with read-only B (INV-3b), stated isolation cost, delta map, attribution table, A/B census, 15/15 gate with 23/30 + control tallies as the baseline to beat. Delta map is consistent with the code-audited r3 tree (struct/array renames, repair-skip index logging adopts code-audit S3 #2, terminator unchanged and class-A-only).
- Code-audit S3 #1 (one-shot vacuous on the panic path) — r4 keeps one-shot logging before panic; cosmetic, accepted as before.
- Prior REPORT scope notes (quiesce-first adjacency, INV-7 gating, INV-5 log-only probe + A1, pin deletion, R5-R7/R9-R12 doc notes) — all still satisfied in r4 text; no regressions found in carried-over sections.
- Bounds/persistence — `CONFIG_MAX_TASKS=64` (nexios_config.h:58) bounds the 72-pointer B array (~0.6 KB) as claimed; no new pins, locks, allocations, or cross-CPU waits; single file + docs scope unchanged.

DECISION: REJECTED
