# PLAN: #556 F3 residual close-out — reply token / REPLY_RECV / direct switch are already live; close the five open audit S3 findings, sync docs/status, prove the 3-arch gate

> Cycle: dev lane, branch `main` @ `300aa5ae1`, issue #556 (F3/Q2, M3).
> File naming: `audits/plan-556.md` (11-25) and `audits/plan-556-hardening.md`
> (11-29) are cited by their audit reports and stay immutable; this cycle's plan
> is a new file (same convention as the 11-29 cycle), not an overwrite.

## AFFECTED FILES
- `src/kernel/ipc/ipc.cpp` — audit F5: the two mint-time wait-tag arms
  (`send_sync_err` ~:917, `send_sync_bounded_err` ~:1229) read
  `early_dest->generation` plainly while the deliver rule reads the same field
  atomically (`:592`); both become
  `__atomic_load_n(&early_dest->generation, __ATOMIC_ACQUIRE)`. No control-flow
  change, no new lock, no new IRQ window.
- `src/kernel/task/scheduler_switch.cpp` — audit F4: comment-only rewrite of the
  `ds_unexpected_unmarked_` tripwire block (~:1219-1226) recording its
  park-window scope and the structural proof that the direct-seam waiver cannot
  fire for an unmarked TCB. Zero code change (diff hunk must be all comments).
- `docs/specs/ipc-baseline.md` — audit F1: §4.1 names `waived_delta` and "both
  engagement deltas > 0", but the enforced gate is `armed_delta > 0` +
  `unmarked_delta == 0` (`bench_mk_ipc_baseline.cpp:408-410`); correct the
  sentence and fill the §4.1 measured table (the section's own promise: "to be
  filled on the first green post-M3 run") from this cycle's three bench runs.
- `docs/specs/microkernel-transition.md` — audit F2: §5.6 enforcement sentence
  (armed + waived -> armed + unmarked); Appendix A row `#556 F3 M3 hardening`
  still reads `uncommitted` although it landed as `edbb38450`; §15 F3 row gets
  the #641/S3 close-out note.
- `docs/specs/test-harness.md` — audit F4 (doc half): §5.2 bullet recording the
  tripwire scope and the structural (not observational) direct-seam guarantee.
- `src/kernel/test/bench_mk_ipc_baseline.cpp` — audit F3 (stale relay comment
  ~:142-144) is a **test file**: the dev lane does not edit it. Handed to QE
  with exact replacement text (QE contract sketch below).
- `src/kernel/test/bench-testhistory.txt` — audit F6 already resolved: the
  malformed `2026-11-29 15:09:47` row is gone (file keeps the last 5 rows per
  class; tail is `2026-11-30 19:01:24 bench 39/39`). No action, evidence noted.
- `audits/plan-556-residual.md` (this file), `audits/pending_patch.diff`,
  `audits/report-<ts>-556-residual-code.md` — plan/audit artifacts.
- `prompts/STATE.md` — one Active-Summary line for the close-out (repo
  convention, no behavioural content).

## INVARIANTS & CONCURRENCY BOUNDARIES
- INV-DS-1..9 (single definition: `audits/plan-556-hardening.md:20`) unchanged:
  this plan touches no arm, apply, waiver or counter *logic*. INV-DS-4
  (counters post-decision, DEBUG-only, never read by a gate) and INV-DS-5
  (release inert) hold trivially — the only production-code delta is two
  acquire loads in `ipc.cpp`.
- INV-MK-5 (switch applied only at an ISR epilogue, depth 1 or nested depth 2),
  INV-APPLY-1 (both lock-depth conjuncts before any ISR apply), INV-PARK-2 (no
  `scheduler_lock_` owner enters a park): untouched — no asm, no epilogue, no
  arm publication, no park latch, no new lock, no new IRQ-off window, no new
  BLOCKED transition.
- §11.1/§11.2 — the two edited sites run in task context before `send()`, hold
  no spinlock, and are not blocking paths (`Scheduler::find_task` is the
  documented lock-free id-table read, #581 pattern).
- §11.6 (atomics all-or-nothing per index) — `generation` is a plain `uint32_t`
  already read atomically at `ipc.cpp:592`; the change converges both mint sites
  on that discipline. Plain `generation` reads elsewhere (debug/cap registries)
  are out of scope and are recorded as a residual, never claimed as fixed.
- §12.2 generation-tagged pairing — unchanged; the acquire load only strengthens
  ordering on the recorded wait tag `reply_wait_dest_gen`.
- §6 debug/release parity — `__atomic_load_n` compiles identically in both
  builds; no `#ifdef CONFIG_DEBUG` is added anywhere.
- OFF/ON-neutral, no knob: two ordering-only loads plus docs/comments. A config
  key would be unjustified (no alternate behaviour to gate).

## STEP-BY-STEP CHANGES

0. **Phase-0 delta proof (no code; already posted as #556 comment
   7346337243, restate in the audit submission).** Retrieval artifacts:
   graphify `query_graph` "reply token REPLY_RECV direct switch Call" (used:
   `send_sync`/`reply_recv_err`/`try_direct_switch`/`mint_reply_token` edges;
   ignored: syscall/task breadth) + `get_neighbors(try_direct_switch)` +
   vault `specs/ipc.md` §2 (reply-token/REPLY_RECV bullets) and
   `specs/microkernel-transition.md` §1/§5.6/§15. Verified in tree at
   `300aa5ae1` — **SHIPPED (do not rebuild):** `reply_ticket` field
   (`task.hpp:1152-1159`), `mint_reply_token()` (`ipc.cpp:518`), deliver rule
   `deliver_with_reply_rule()` (`ipc.cpp:563-600`), syscall 97
   (`syscall.hpp:140`, table `:617`, `sys_reply_recv`
   `syscall_handlers_ipc.cpp:545`), `IPC::reply_recv_err`
   (`ipc.cpp:1447`), typed errors `REPLY_STALE/NO_TOKEN/BAD_ARGS`
   (`ipc_errors.hpp:41-43`), libc stubs (`syscall.h:302/354`),
   `Scheduler::try_direct_switch` (`scheduler_switch.cpp:1169`) with all three
   call sites (`ipc.cpp:1176/1412/1570`), arch trigger
   (`arch/hal/sched_trigger.hpp:51`), oracles + seam + bench gate, QE tests
   (`test_ipc_reply.cpp`, `test_ipc_inv4b.cpp`), code audit APPROVED
   (`audits/report-20261129T162743Z-556-code.md`), rv64 gate closed by #641
   (`8a6401231`; QE re-gate: rv64 bench 39/39, slope 50, armed 1984).
   **REMAINING = audit S3 F1/F2/F3/F4/F5 only** (F6 aged out).
1. `src/kernel/ipc/ipc.cpp` `send_sync_err`: replace the plain
   `early_dest->generation` argument at ~:917 with
   `__atomic_load_n(&early_dest->generation, __ATOMIC_ACQUIRE)`; keep the
   surrounding `__atomic_store_n(..., __ATOMIC_RELEASE)` unchanged.
2. `src/kernel/ipc/ipc.cpp` `send_sync_bounded_err`: identical change at ~:1229.
3. `src/kernel/task/scheduler_switch.cpp`: replace the tripwire comment block
   (~:1219-1226) with exactly this text (no code change):
   `// Issue #556 (F4, audit S3): this tripwire is PARK-window-scoped by`
   `// design (#578 OQ3 mirror) — it counts only while a park window is open`
   `// on this CPU, so it is inert in a direct-seam-only flow (the bench arms`
   `// DirectSeamScope without ParkSeamScope). The direct-seam equivalent`
   `// needs no counter: direct_switch_ctx_waivable() requires`
   `// tcb.park_test_member (park_seam.hpp), so an unmarked caller can never`
   `// take the waiver — "waived by an unmarked task" is structurally`
   `// impossible, not merely unobserved. The bench bar`
   `// unmarked_total_delta == 0 therefore reads: no arm was taken while a`
   `// park window was open by an unmarked task, and (by the predicate) no`
   `// waiver was carried by one.`
4. `docs/specs/test-harness.md` §5.2: append one bullet stating the same scope
   rule in spec voice, citing `park_ctx_window_open()` (park-scoped counter) and
   the `tcb.park_test_member` conjunct (`park_seam.hpp`) as the structural
   guarantee, and that the bench bar is read accordingly.
5. `docs/specs/ipc-baseline.md` §4.1: replace "plus `armed_delta` (fast-path
   engagements) and `waived_delta` (seam-carried engagements)" with
   "`armed_delta` (fast-path engagements) and `unmarked_delta` (arms taken by an
   unmarked task under an open park window; must be 0 — the seam-carried
   engagement proof; the `waived` branch is defense-in-depth and structurally
   inert in this depth-0 flow, see `test-harness.md` §5.2)", and replace
   "`slope_x100 < 100` with both engagement deltas > 0" with
   "`slope_x100 < 100` with `armed_delta > 0` and `unmarked_delta == 0`".
6. `docs/specs/ipc-baseline.md` §4.1: append one measured row per arch from this
   cycle's `bench` runs, copying the `[MK-BASELINE] latency depth=...`,
   `[MK-BASELINE] direct_switch armed_delta=... unmarked_delta=...` and
   `[MK-BASELINE] slope_ticks_per_hop_x100=...` values verbatim and recording the
   serial-log path. An arch without a run this cycle gets the literal cell
   "not measured this cycle" — never an estimate (evidence rule §0.2).
7. `docs/specs/microkernel-transition.md` §5.6: replace "the `bench` FAIL gate
   on `slope_x100 < 100` with armed + waived engagement asserts" with "the
   `bench` FAIL gate on `slope_x100 < 100` with `armed_delta > 0` and
   `unmarked_delta == 0` (arms by an unmarked task under an open park window
   must be 0 — the seam-carried engagement proof; the `waived` branch is
   defence-in-depth and structurally inert in the depth-0 bench flow,
   `test-harness.md` §5.2)".
8. `docs/specs/microkernel-transition.md` Appendix A: change the `uncommitted`
   cell of the `#556 F3 M3 hardening` row to `edbb38450` and append
   "— S3 doc residuals (F1/F2/F4) closed in the #556 close-out; F3 bench
   comment QE-owned".
9. `docs/specs/microkernel-transition.md` §15 F3 row: append " (#641 rv64 gate
   closed; S3 doc residuals closed in the close-out)".
10. Self-check the diff shape: `git diff` for `scheduler_switch.cpp` shows only
    `//` lines added/removed; `ipc.cpp` shows exactly two changed expressions
    and no other hunk. Any other delta is a scope violation — revert it before
    generating the patch.
11. `git add -A`; generate `audits/pending_patch.diff`
    (`git diff main -- <files> > audits/pending_patch.diff`) and submit it to
    `sil3_auditor` (no code pasted). Apply `audits/rejected_patch.diff` verbatim
    on REJECTED, re-verify, re-submit until APPROVED.
12. Gates (3-arch, debug; timeouts = last measured x 1.5, read the per-prefix
    history rows first as mandated):
    - x86_64: `ipc` (25 s), `ipc_core` (12 s), `ipc_blocking` (10 s floor),
      `capability` (33 s), `servers` (13 s), `scheduler_core` (19 s),
      `core_sync` (13 s), `bench` (10 s).
    - aarch64: `ipc`, `capability`, `servers`, `scheduler_core`, `bench`.
    - riscv64: same five; `bench` must show `hop_latency` PASS with
      `armed_delta > 0` (post-#641 the fast path arms; if it refuses again,
      HALT — that is an S1-scope regression, not a doc cycle).
    - Build/link: `tools/meson/build.sh` for all three arches (debug) +
      x86_64 release link (the two acquire loads are release-live).
    - `make check-style` -> Errors 0; `make build` rc 0.
    - Append one history row per class run via
      `python3 tools/meson/test_history.py "auto:<class>" "<row>"` (mandatory,
      measured TIME only).
13. If `bench` fails on x86_64 for a test other than `mk_baseline_hop_latency`
    (QE saw `peer_crossing`/`pingpong_p99`/`path_trace` red on a 12-01 testbed
    tip, tracked under the #573 matrix), record the exact signature and the
    identical-binary rerun result in the issue comment; do not silently pass
    over it. If `mk_baseline_hop_latency` itself is red, HALT and report — that
    test is #556's own acceptance gate.
14. Post the evidence comment on #556: delta finding, files, audit report path +
    `DECISION`, per-arch class counts, `bench` counter values, residuals
    (project-wide `generation` reads; F3 QE hand-off), and set the status to
    `Waiting-QE` (dev work done — QE verification / owner close pending).
    Then hand QE-1 (+ optional QE-2) in the same comment; the dev lane makes no
    edits under `src/kernel/test/`.
15. `prompts/STATE.md`: one Active-Summary line (issue, delta, gates, audit
    path). `graphify update .` (CLI-only) to keep the graph current.

## TEST STRATEGY
- **New tests: none in this cycle.** F5 is an ordering-only change to an
  existing expression (no new observable behaviour); F4's claim is already
  enforced structurally by the `tcb.park_test_member` conjunct in
  `direct_switch_ctx_waivable()` and is read by the existing bench bar; F1/F2/F4
  are documentation. Stub-first does not apply (no new behaviour to pin).
- **QE contract sketch (QE-owned files; dev posts, never edits):**
  - QE-1 (F3, comment only, no behaviour): in
    `src/kernel/test/bench_mk_ipc_baseline.cpp:142-144` replace "The final
    reply_recv parks for a request that never comes; teardown_chain()
    terminates the parked relay (standard BLOCKED-teardown path)." with "The
    final trip plain-sends the reply and returns, so the relay terminates on
    its own (run_chain waits for termination); a trailing reply_recv would park
    forever. Every earlier trip rides the reply_recv return path and so
    exercises the direct-switch fast path."
  - QE-2 (optional, recommended — pins the F4 structural claim; negative leg
    only so no seam-depth premise is needed): `direct_seam_waiver_requires_marked`
    in `src/kernel/test/test_park_seam.cpp` — inside an armed `DirectSeamScope`,
    assert `direct_switch_ctx_waivable(tcb)` is `false` for a valid, non-idle
    TCB with `park_test_member == false`; after the scope's destructor assert
    `direct_seam_active() == false` and the same call still `false`. Count
    impact: +1 in the hosting park-seam class.
- **Existing classes to run (rationale):**
  - `ipc` — reply token/REPLY_RECV/token-one-shot/forgery/fuzz and the
    `ipc_reply_*` family are the primary surface of the edited TU (x86 111).
  - `ipc_core` — queue/send_sync invariants around the mint sites (x86 41).
  - `ipc_blocking` — blocking-path regression guard for the same TU (5).
  - `capability` — §12.2 generation-tag discipline and the token/waiver-adjacent
    cap paths (x86 205).
  - `servers` — vfsd/iocd send_sync callers (the real consumers of the mint
    sites) plus the death-funnel reply-waiter wake (83).
  - `scheduler_core` — `try_direct_switch` / deferred-switch / ready-queue
    invariants (43).
  - `core_sync` — §11 lock/IRQ contract, INV-C1, park/direct seams (105).
  - `bench` — the M3 structural gate itself (`mk_baseline_hop_latency`, 39).

## SIL 3 / SAFETY RISKS
- [S1] **None identified — and that is a claim the auditor must verify.** No
  control flow, lock, IRQ window, ready-queue, TCB lifecycle or arm/apply logic
  changes; the only production delta is two acquire loads on a field already
  read atomically in the same TU. Mitigation: if the audit finds any behavioural
  delta in the patch, it is out of this plan's scope by definition — revert it.
- [S2] Doc drift re-introduced by hand-editing F1/F2 (a spec sentence that again
  misstates the enforced gate). Mitigation: quote the counter names and the
  comparison operators verbatim from `bench_mk_ipc_baseline.cpp:408-410`; the
  auditor cross-checks each doc claim against that code.
- [S2] Fabricated measurement in the §4.1 table (violates the evidence rule).
  Mitigation: values copied from this cycle's serial `[MK-BASELINE]` lines with
  the log path recorded; absent arch = "not measured this cycle".
- [S2] F4 resolved as documentation while the audit also offered a counter
  re-key. Re-keying on a new `direct_ctx_window_open()` was rejected: it would
  count *legitimate* unmarked production arms (a daemon doing `send_sync` while
  the seam is armed) and turn a green bench red for a non-violation — the
  waiver is per-TCB by construction, so there is no "waived by unmarked" state
  to count. Mitigation: the choice is recorded here and in the code comment; the
  audit explicitly allows documenting the tautology.
- [S3] A comment-only hunk misread as a behaviour change. Mitigation: step 10
  diff-shape check before the patch is generated.
- [S3] Test sanctity: F3 is deliberately deferred to QE; the dev lane makes zero
  edits under `src/kernel/test/` (no repeat of the 11-29 OQ-1 exception without
  a fresh owner grant).
- [S3] Style gate: new comment lines <= 80 columns, no trailing whitespace, no
  new checker hits (no new identifiers, no allocation, no const-cast).
- [S3] Cross-arch (INV-MK-10): no asm touched, but gates still run all three
  arches and the `bench` engagement counters are read per arch, not compared
  across arches (`ipc-baseline.md` §6 threats to validity).

## OPEN QUESTIONS
- OQ-1 (owner, blocks close-out completeness only — implementation proceeds):
  audit F3 (bench comment reword) — QE lane (default taken here, per
  test-read-only) or dev lane under the 11-29 OQ-1 precedent? If the owner wants
  it in this cycle, the dev edits one comment block in
  `bench_mk_ipc_baseline.cpp` and the code audit covers it; otherwise it rides
  the QE hand-off.
