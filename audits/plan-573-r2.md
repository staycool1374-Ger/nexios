# PLAN: #573 F21 close-out — F21 trio verified landed, daemon-restart failure storm bounded at source, verdict path made fragment-proof (3-arch)

**Issue:** #573 (F21, spec §7.2 / §15) · labels kernel:memory, sil3-relevant · lane: developer,
branch `main` · base `ed7f4ef03` · supersedes nothing: `audits/plan-573.md` (increments A+B,
both landed) and `audits/plan-573-closeout.md` (harness recovery, landed `87d1c4cff`) stay as
the immutable record for their rounds. This round owns what QE's 2026-12-01 21:30 comment moved to
Waiting-DEV: the pools1/release **verdict red from post-freeze daemon-restart spam**.

**FINDING THAT SHAPES THIS PLAN (verified on the tip, this session):** all three issue-body items
are LANDED and audited; no code remains for them. The residual is a *different* defect that QE can
not fix in the test tree: under `CONFIG_STATIC_POOLS_ONLY` the post-suite daemon restart loop
(`elf::load` denied by frozen PMM) never consumes its restart budget, so it logs `DAEMON` spam on
every cadence **forever**, splitting `TEST SUMMARY` → `RESULT: QEMU_EXIT/STALL-UNRECOVERED` on
runs whose tests are all green (QE: pools1 static_pools 9/9, release selftest 87/87, both verdict-red).
Both restart callers are affected: the tick poll (`restart_index()`) and the supervisor driver
(`supervisor::service_pass()` :328-338, `supervisor: restart failed` + `DAEMON+16` on every pass),
so the fix must cover both in one commit (S2 of the 2026-12-02 plan audit).

**Retrieval (check-7 artifacts, with dispositions):**
- `graphify query` "daemon restart_stale_daemons / elf::load failure / restart_count budget / Logger
  spam during TEST SUMMARY / verdict recovery" (BFS d=2, 236 nodes) — **used**: daemon_mgr.cpp,
  restart_stale_daemons(), restart_count, Logger.warn/error, ElfLoader/run_load (the load that
  denies), print_dec/raw_write (summary emitter), Scheduler::find_task/dequeue_ready (tick-tail
  context). **Ignored**: scheduler/VMM/timer breadth communities (no edge to the restart budget),
  deadline/test_deadline_recovery noise (name collision on "recovery").
- `graphify path pmm.cpp → mempool` (prior round, re-confirmed as unchanged) — used only to confirm
  the F21 trio is untouched by this diff; not driving any step.
- Vault `obsidian_search_vault` "STATIC_POOLS_ONLY verdict summary daemon restart spam pools1" and
  "restart budget daemon spam verdict summary" — **0 matches** (no vault coverage for this defect;
  the authoritative records are the in-repo #573 comments and `audits/attribution-573-pools1.md`).
  Disposed as a documented zero-hit, not a skipped read.
- Read in full: `audits/plan-563.md` (M4 deny pattern + OQ-1 handoff), `audits/plan-573.md`,
  `audits/plan-573-closeout.md`, `audits/report-20261201-132821-573-closeout-plan.md`,
  `audits/report-20261201-134500-573-code.md` (both APPROVED, S3-only), issue #573 body + all 14
  comments, `prompts/LEARNINGS.md` Active cautions (post-edit grep every site; check-7 artifacts;
  `set -euo pipefail` probes need `|| true`; gate-facing tooling changes are audited).
- Recorded limitation (plan audit `report-20261202-084912-573-r2-plan.md`): the live #573 thread state
  (work-begun comment, 14 comments, QE 21:30 Waiting-DEV) was taken from the work-begun brief, not
  re-fetched, in this planning environment. Re-read issue #573 via MCP `issue_read` at implementation
  time and paste that read as the Phase-0 evidence header before posting any comment.

## AFFECTED FILES

- `src/kernel/daemon/daemon_mgr.cpp` — `restart_index()` gains a **bounded consecutive-failure
  budget** + a terminal suppression latch, so a systematic `elf::load` denial (frozen PMM) emits one
  first-failure line and one terminal `DAEMON+7` row instead of per-cadence spam. Reset hooks in
  `reset_restart_count()` and `capture_state()/restore_state()`.
- `src/kernel/daemon/daemon_mgr.hpp` — contract doc blocks for `restart_index`/`RestartOutcome::LIMIT`
  plus two read-only accessors (`restart_suppressed`, `restart_fail_streak`) for the supervisor caller
  and for QE. **No `DaemonEntry` field added** (see OQ-2).
- `src/kernel/daemon/supervisor.cpp` — `service_pass()` (:280-339) stops re-logging a **latched**
  entry's terminal state (no `supervisor: restart failed` warn, no `DAEMON+16` per pass).
  `restart_index()` stays the only mutator, so this is caller logging only.
- `tools/meson/qemu_test.py` — `recover_summary_from_serial()`: anchor on the last `PLANNED:` (the
  banner is the fragment that breaks), ambiguity-safe key collection, three-relation arithmetic gate.
- `tools/meson/tests/test_verdict_parser.py` — host fixtures for the split banner / interleaved
  key line / contradictory keys / arithmetic-inconsistent block (host tooling lane, not a kernel test).
- `scripts/run_all_classes.sh` — numeric validation of the three summary fields plus a
  harness-`RESULT:`-line fallback, so a polluted field can never write a bogus history row or a
  false PASS into the matrix.
- `docs/specs/microkernel-transition.md` — §7.2 status paragraph + §15 F21 row: record "landed +
  audited" with the report anchors. No SHALL-text edit.
- `docs/specs/configuration.md` — §2.3 pools1-leg expectation: post-freeze restart denials terminate
  in one row, so the leg's verdict is green without a summary-splitting storm.
- **Not touched:** every file under `src/kernel/test/`, `test_expected_counts.hpp`,
  `tools/test-policy.tsv`, `initrd` test config (QE-owned), and `src/lib/test.cpp` (OQ-1). The F21
  production surface itself (`nexios_config.h`, `mempool.cpp/.hpp`, `task.hpp/.cpp`, `pmm.cpp/.hpp`)
  is **verified only, never edited** in this round (INV-573-1).

## INVARIANTS & CONCURRENCY BOUNDARIES

- **INV-573-1 — landed F21 state is frozen.** Phase 0 proves by grep that the dead-macro deletion +
  guard, the single TCB size pin and the 14 deny legs are present; the diff must not touch them.
  `grep -c 'note_frozen_deny();' src/kernel/memory/pmm.cpp` == 14 and
  `grep -rn 'sizeof(TaskControlBlock) <=' src/kernel` == 1 live assert, before and after.
- **INV-573-2 — `restart_index()` stays the single restart mutator and takes no new lock.** The
  failure budget is two TU statics (`g_restart_fail_streak[MAX_DAEMONS]`,
  `g_restart_suppressed_mask`): the *mutations* happen only inside `restart_index()` after the existing
  per-entry `g_restart_busy_mask` claim is armed (`daemon_mgr.cpp:207-215`), so tick-tail and
  supervisor callers are serialised per entry exactly as today. No scheduler lock, no pmm lock, no
  CNode lock.
- **INV-573-2b — every access to those two statics is atomic, relaxed (no new lock).** Mutations inside
  the claim are joined by *cross-task reads* from `supervisor::service_pass()` and by *out-of-claim
  clears* in `reset_restart_count()`/`capture_state()`/`restore_state()`; plain reads mixed with
  plain writes on a shared index would be a data race (CODING_STYLE §11.6, all-or-nothing per index).
  Therefore: increment via `__atomic_fetch_add`, latch via `__atomic_fetch_or`, clear via
  `__atomic_store_n`, read via `__atomic_load_n`, all `__ATOMIC_RELAXED` (the per-entry claim already
  orders the writers; no acquire/release pair is added). The reset/clear paths are documented as
  running in test/quiesced context (snapshot create/restore run inside the harness quiesce window
  under the global snapshot lock; `reset_restart_count()` is a boot/test entry point, never reached
  from the tick tail) — the atomics make that exclusion explicit instead of implicit, and no lock is
  added on any path.
- **INV-573-3 — the suppressed path is pure arithmetic.** While an entry is latched, `restart_index()`
  returns `LIMIT` after a mask test: no `elf::load`, no allocation, no `Logger`, no dmesg push.
  This runs in the tick tail (every 100 ticks, `scheduler_tick.cpp:1179-1211`) — it must stay
  allocation-free and non-blocking (CODING_STYLE §5.1: reachable failure ⇒ typed outcome, no ENSURE).
- **INV-573-4 — exactly one diagnostic per terminal state, across BOTH restart callers.** First
  failure of a streak logs the existing warn (streak == 1 only); the attempt that reaches
  `MAX_RESTART_COUNT` logs one `Logger::error` and pushes one `dmesg` row
  `kDmesgBase_DAEMON + 7` (already catalogued "give-up"); every later entrance is silent — in
  `restart_index()` (tick poll) **and** in `supervisor::service_pass()` (:328-338), which today emits
  `Logger::warn("supervisor: restart failed (outcome=%u)")` + `kDmesgBase_DAEMON + 16` on *every*
  non-`OK` outcome. A latched entry returns `LIMIT` forever, so the supervisor leg must skip both
  emissions once latched (step 7b); the silent `g_slots[role].denied += 1` counter bump stays. No new
  dmesg code, no new `MemPressureReason`, no new `RestartOutcome` value ⇒ zero collision surface.
- **INV-573-5 — per-test isolation of the budget.** `capture_state()`/`restore_state()` zero the
  streak and the mask on both directions (they already copy `entries_` wholesale), and
  `reset_restart_count()` clears the named entry's, so `snapshot_restore()` rewinds restart policy
  exactly like the entries themselves. No new ResourceTracker resource type.
- **INV-573-6 — no fabrication on the host.** A recovered PASS requires: all four keys parsed as
  integers, `EXECUTED > 0`, `PLANNED == EXECUTED`, `PASSED + FAILED == EXECUTED`, `FAILED == 0`, and
  no key appearing twice with different values in the anchored region. Anything else → `None` and
  the original verdict stands. Recovery still runs only when the expect verdict is neither
  `RESULT: PASS…` nor `RESULT: FAIL…`; `classify_verdict()`/`main()` rc + history untouched.
- **INV-573-7 — `run_all_classes.sh` can never turn red into green.** The new field validation and
  `RESULT:` fallback execute **after** the `:186-197` status probes and **before** the abnormal-termination
  branch (`:198`), so the existing precedence (`expected_panic` → `expected_empty` →
  `STALL-UNRECOVERED` → panic signatures → stall signatures, `:186-221`) is preserved verbatim; the
  fallback is additionally gated on all five exclusion probes being negative, and it only re-reads a
  verdict the harness already printed in the same log.
- **INV-573-8 — no lock held across the diagnostic.** `Logger::error` + `dmesg_push_sev` are called
  from the tick tail with no scheduler/zombie/wake lock held (the tail runs lock-free by
  construction, `scheduler_tick.cpp:1213-1216`) — same class as the existing `:241-244` give-up row.
- **Cross-arch boundary.** `daemon_mgr.cpp` and `qemu_test.py` are arch-neutral (one restart cadence,
  one `MAX_RESTART_COUNT = 10`); nothing per-arch is added. What differs per arch is only *whether*
  the load denies (PMM window math, not this diff), so the gate must still be 3-arch: build+link on
  x86_64/aarch64/riscv64, directed `servers_daemon_restart` off-x86, and the pools1 leg on all three.

## STEP-BY-STEP CHANGES

### Phase 0 — verify the landed F21 trio (no code; evidence only)

0.1 Re-confirm at implementation time and paste into the #573 comment:
    | Item | Anchor (tip) | Expected |
    |---|---|---|
    | Dead `CONFIG_MEMPOOL_*` | `nexios_config.h:293-301` deletion note; `:2147-2158` excluded-guard list; `tools/check-config.py:314-320` loops all three names; `docs/specs/configuration.md:73` | `grep -rn 'CONFIG_MEMPOOL_'` = notes/guard/docs/audit records only, 0 `#define`, 0 live use |
    | TCB size pin | `task/task.hpp:1598` `static_assert(sizeof(TaskControlBlock) <= kernel::kMemPoolMaxBlockSize)` (per-arch constant `mempool.hpp:34-39`); table-equality assert `mempool.cpp:47-51`; `task.cpp:1024` comment only | exactly 1 live TCB assert; runtime pin in QE's `test_mempool.cpp:172-179` |
    | `STATIC_POOLS_ONLY` denies | 14 legs: `pmm.cpp:507,742,786,826,868,897,935,971,1015,1297,1338,1374,1415,1454`; `alloc_page_table :1010-1019` (pool fast path + fallback), `alloc_page_table_err :1450` typed `PMM_ERR_FROZEN_DENY` | 14/14, each before lock/budget/bitmap/tracker write |
0.2 `git diff --stat main -- src/kernel/test` must be empty (QE half is merged); record if not.
0.3 Baseline rows (one `test-history` row per run, measured times): x86_64 debug
    `servers_daemon_restart`, `servers`, `memory_static_pools`, `memory_pmm`, `selftest`; aarch64 +
    riscv64 directed `servers_daemon_restart`. Record the pools1 verdict shape verbatim (the defect
    this plan fixes) as the A/B control.

### Phase 1 — bound the restart failure storm at its source (kernel; commit, then code audit)

1. `daemon_mgr.cpp` — next to `g_restart_busy_mask` (:65) add two file-scope statics with a
   provenance comment (issue #573 + frozen-PMM storm): `static uint64_t
   g_restart_fail_streak[MAX_DAEMONS] = {};` and `static uint64_t g_restart_suppressed_mask = 0ull;`,
   plus two file-local helpers: `note_restart_failure(uint64_t index)` (increments the streak; when it
   reaches `MAX_RESTART_COUNT` sets the mask bit and emits exactly one `Logger::error` naming the
   entry + streak + last outcome, and one `dmesg_push_sev(DAEMON, kDmesgBase_DAEMON + 7, ERROR, name,
   streak)`) and `clear_restart_failure(uint64_t index)` (streak = 0, mask bit cleared).
2. `daemon_mgr.cpp:restart_index()` — immediately after the busy-claim is armed (:214) and before the
   stale-PID/liveness block (:217): `if (g_restart_suppressed_mask & (1ull << i)) return
   RestartOutcome::LIMIT;` with a one-line comment "terminal latch: budget exhausted, one row already
   emitted (INV-573-3/4)". No logging on this path.
3. `restart_index()` failure legs — convert the four early returns to budget-consuming:
   `MISSING_IMAGE` (:263-272), `BAD_ELF` (:274-282), `LOAD_FAILED` (:284-292) and
   `ADMISSION_DENIED` (:332-339). Each keeps its existing `Logger::warn`/`DAEMON+8` emission **only
   when the streak is still 0** (first failure of a streak), then calls `note_restart_failure(i)` and
   returns the same outcome. Do **not** touch `entries_[i].restart_count` on these paths — it keeps
   its documented meaning ("automatic restarts performed"); the streak is the new, separate budget.
4. `restart_index()` LIMIT branch (:236-245) — guard it so the give-up warn + `DAEMON+7` row are
   emitted once: if the entry is not yet latched, emit as today and arm the latch
   (`note_restart_failure` edge or a direct mask set with the streak pinned at `MAX_RESTART_COUNT`);
   if it is latched, return `LIMIT` silently (the step-2 early return already covers the common
   path; this keeps the branch total).
5. `restart_index()` OK path (:341-368) — call `clear_restart_failure(i)` before `return OK` so a
   genuine recovery re-arms the full budget (INV-573-5); leave the `[DAEMON]` debug line and the
   `DAEMON+2` INFO row untouched.
6. `capture_state()`/`restore_state()` (:181-196) — zero both statics in **both** directions with
   `__atomic_store_n(..., __ATOMIC_RELAXED)`, and comment that the budget is per-test-isolation policy
   state like `entries_` (mirrors the snapshot-safety pattern used for `g_pmm_frozen`/`g_handover_*`)
   **and** that this runs in the harness quiesce window under the global snapshot lock, so the
   out-of-claim clear is race-free against a concurrent relaxed read by the supervisor (INV-573-2b).
   `reset_restart_count()` (:577-590) — also clear the named entry's streak + mask bit the same way
   (same loop, before the `Logger::info`); add the one-line doc note that it is a boot/test entry
   point and is never reached from the tick tail.
7. `daemon_mgr.hpp` — extend the `restart_index` doc block (:105) and `RestartOutcome::LIMIT` (:58)
   with: consecutive-failure budget (`MAX_RESTART_COUNT` = 10), terminal latch semantics, exactly one
   diagnostic per terminal state, the three clear points (successful restart, `reset_restart_count`,
   snapshot restore), and the explicit caller rule "do not re-log a latched `LIMIT`". Add two
   read-only bounds-checked accessors (false / 0 out of range), declared + defined next to
   `get_entry`, no `DaemonEntry` change:
   - `bool restart_suppressed(uint64_t index)` — the latch bit (relaxed load); queried by the
     supervisor caller in step 7b.
   - `uint64_t restart_fail_streak(uint64_t index)` — the consecutive-failure counter, for QE pins.
7b. `supervisor.cpp:service_pass()` (:280-339) — in the `else` branch of the `outcome == OK` test
   (:328-338): when `outcome == daemon::RestartOutcome::LIMIT` **and** `daemon::restart_suppressed(i)`
   is true, skip the `Logger::warn("supervisor: restart failed (outcome=%u)")` and the
   `kDmesgBase_DAEMON + 16` push; keep the `g_slots[role].denied += 1` bump (counter only — no serial,
   no dmesg). Every other non-`OK` outcome keeps today's warn/+16 verbatim (a first failure or a
   genuine refusal must stay visible). One-line comment naming INV-573-4 and issue #573. This lands
   **in the same commit as steps 1-7**; the single-mutator rule is untouched (`restart_index()`
   remains the only writer of daemon state — this is caller logging). `service_pending()` (:153-184)
   needs no change: it emits only the one-shot `DEATH_WAKE_PULSE` poke and the `+21`
   "supervisor dead" one-shot, never a per-pass restart diagnostic. `ensure_running()` (:392-508) is
   dispositioned in OQ-4 (test-path only, zero production call sites ⇒ cannot be cadence-driven); its
   doc block gains one line stating it bypasses the restart budget by design because every call is
   explicit. **Steps 8-15 keep their numbering** (this step is 7b, not a renumber) so the plan audit's
   step references stay valid.

Phase-1 gate: 3-arch build+link; `servers_daemon_restart` 11/11 and `servers` 83/83 on x86_64
(default leg — proof that healthy restarts are unchanged); pools1 leg on x86_64 re-run:
`memory_static_pools` 9/9 **and** the verdict line now clean (no split summary), plus (a) a tail scan
showing a bounded number of `[DAEMON]` lines and (b) the **supervisor-leg** evidence, since the pools1
class runs with `owns_restart()` true: `grep -c 'supervisor: restart failed' serial.log` must be 0 after
the terminal row, and `count_dmesg(DAEMON, kDmesgBase_DAEMON + 16)` must not grow across the post-suite
ticks. Then `git diff main -- src/kernel/daemon > audits/pending_patch.diff` → auditor.

### Phase 2 — make the verdict path fragment-proof (host tooling; commit, then code audit)

8. `qemu_test.py:recover_summary_from_serial()` (:652-690) — change the anchor from
   `text.rfind(" TEST SUMMARY")` to `text.rfind("PLANNED:")` (the banner token is what the spam
   splits: ` TE[spam]ST SUMMARY`; `PLANNED:` is the first field and survives a split banner).
   Rewind to the start of that line, scan forward to EOF. Doc-block: why the banner is not the anchor,
   and that the region is still a single-serial-log single-boot scan.
9. `qemu_test.py` — `_SUMMARY_LINE` (:648-649) becomes
   `r"^\s*(PLANNED|EXECUTED|TIME_ELAPSED_MS|PASSED|FAILED):[^\d\n]*(\d+)\s*$"`: the count must be the
   **first digit run after the colon** and the line must end with it, so a trailing digit payload after
   the true count can never be read as the count, and the landed `:\s*(\d+)` contract remains the clean
   case. `[^\d\n]*` tolerates a **digit-free** interleave prefix only (the documented `[DAEMON]`
   shape); any digit-bearing fragment (`[DAEMON] pid=9`, a split number) fails to match ⇒ key missing ⇒
   `None` (fail-closed, never a guess). No open `.*?` window. Drop the
   `^=+\s*$` break (banner-independent). Collect per key into a dict of *sets*: a key seen twice with
   different values ⇒ `return None` (contradiction, no last-wins); a key seen with one distinct value
   ⇒ that value. Then the PASS gate becomes: all four keys present, `EXECUTED > 0`,
   `PLANNED == EXECUTED`, `PASSED + FAILED == EXECUTED`, `FAILED == 0`; else build the existing
   `RESULT: FAIL (planned=… executed=… failed=…)` string from the parsed triple. Keep the
   `[serial-recovered]` suffix and the exact PASS/FAIL text shape (byte-identical to `run-test.exp:52,55`).
10. `scripts/run_all_classes.sh:176-178` — keep the raw capture where it is (each probe with
    `|| true`; LEARNINGS: a bare best-effort probe under `set -euo pipefail` aborts its caller), but put
    **validation and fallback AFTER the `:186-197` status probes**, never at `:176`, so the
    `expected_panic → expected_empty → STALL-UNRECOVERED → panic → stall` precedence of `:186-221` is
    literally unchanged. Concretely, between the status probes and the existing
    `-z "${npass:-}"` abnormal branch (:198): validate the three values
    (`case "$v" in ''|*[!0-9]*) v="" ;; esac`) and, **only when all five exclusion probes are
    negative** — `expected_panic_pass -eq 0`, `expected_empty_pass -eq 0`,
    `! grep -q 'STALL-UNRECOVERED'`, `! grep -qiE 'kernel panic|page fault|triple fault|#PF|PANIC:'`,
    `! grep -qiE 'RESULT: TIMEOUT|Terminated: 15|\[STALL\]|watchdog'` — fill `npass`/`nfail` from the
    harness verdict line the log already carries: `RESULT: PASS \(([0-9]+) tests` →
    `npass=\1, nfail=0`; `RESULT: FAIL \(planned=[0-9]+ executed=([0-9]+) failed=([0-9]+)\)` →
    `npass=executed-failed, nfail=failed`; `nms` keeps `wall_ms` when non-numeric. **Precedence guard
    (explicit):** a log carrying any panic, stall, expected-panic or expected-empty signature can never
    take the `OK` arm through the fallback, because the fallback is unreachable in those cases. If the
    fallback also yields nothing, the **unchanged** abnormal-termination branch (:198 onward) runs
    (INV-573-7).
11. `tools/meson/tests/test_verdict_parser.py` — add nine fixtures (each asserting the exact returned
    string or `None`): (a) split banner with all fields intact → PASS `[serial-recovered]`;
    (b) digit-free `[DAEMON]`-prefix interleave before the count → parsed, PASS only when the
    arithmetic relations hold; (c) digit-bearing prefix (`  FAILED:   [DAEMON] pid=9 0`) → key does not
    match → `None`; (d) same-line trailing digit payload after a clean count (`  FAILED: 0 7`) → the
    trailing 7 is never taken as the count → `None`; (e) `PLANNED` duplicated with two different
    values → `None`; (f) `PASSED+FAILED != EXECUTED` → `None`; (g) real failure triple → FAIL (never
    PASS); (h) truncated after `PASSED` → `None`; (i) missing file / empty → `None`. Keep all 10
    existing `classify_verdict` cases and the 9 recovery fixtures; update the total-count arithmetic in
    the fixture driver (10 + 9 + 9 = 28).

Phase-2 gate: host suite green (`meson test --suite host` or the direct parser run) with the case
count update; `bash -n scripts/run_all_classes.sh`; one x86_64 pools1 `memory_static_pools` run
end-to-end through `run_all_classes.sh`-style parsing to prove the history row and verdict agree.
Then hand the three-file diff (`tools/meson/qemu_test.py`,
`tools/meson/tests/test_verdict_parser.py`, `scripts/run_all_classes.sh`) to the auditor.

### Phase 3 — docs, evidence, hand-off (no production behaviour)

12. `docs/specs/microkernel-transition.md` — §7.2 status paragraph and the §15 F21 row state
    "landed + audited" with the anchors (`a004f9753`/`e51347e0d`/`87d1c4cff` and the three report
    filenames). INV-MK-1's GAP cell already reads closed — leave it. **No SHALL-text edit.**
13. `docs/specs/configuration.md` §2.3 — one line on the pools1 expectation: post-freeze daemon
    restarts terminate in a single `DAEMON+7` row on both drivers (tick poll and supervisor — the
    per-pass `DAEMON+16` stops once latched), so the leg's verdict is green and the matrix row reflects
    the tests rather than the trailer.
14. Post the #573 evidence comment: Phase 0 table (three items, anchors, greps verbatim), Phase 1/2
    gate table (per-class PASSED/FAILED/TIME + the pools1 verdict line before/after), the plan +
    report paths, and the QE ask (full 2×3 matrix + off-x86 pools1 + `servers_daemon_restart` counts).
    Set the issue to Waiting-QE; **close only** on QE counts with `state_reason: completed`.
15. Optional QE item (b), one-shot, no commit: copy `nexios_config.h` to a scratch path, append
    `#define CONFIG_MEMPOOL_BLOCK_SIZES 16`, run `python3 tools/check-config.py --nexios_config
    <scratch>`, record the error text + rc verbatim in the same comment; delete the scratch file.

## TEST STRATEGY

**New kernel tests (QE, `testbed` only — this lane's diff carries zero `src/kernel/test/` edits; sketch):**
- `daemon_restart_failure_budget_terminates` (`servers_daemon_restart`): register a scratch entry whose
  `initrd_path` does not resolve (existing `mk_death::scratch_*` pattern), call `restart_index()`
  `MAX_RESTART_COUNT + 3` times; assert the first call logs (one `DAEMON+8` record), the
  `MAX_RESTART_COUNT`-th emits exactly one `DAEMON+7`, `restart_fail_streak(i) == MAX_RESTART_COUNT`,
  and the remaining calls add **no** dmesg record and return `LIMIT`. Counters via
  `count_dmesg(DAEMON, kDmesgBase_DAEMON + 7/8)`, never by scanning the serial log.
- `daemon_restart_fail_streak_resets_on_success`: after a real respawn (`vfsd` path), streak == 0 and
  a subsequent failure starts a fresh streak (first-failure line re-emitted).
- `daemon_restart_budget_snapshot_isolated`: drive a streak to 3, `snapshot_create()/snapshot_restore()`,
  assert streak == 0 and `restart_index()` attempts again; ResourceTracker delta 0.
- `daemon_restart_suppressed_under_frozen_pmm` (pools1 leg): with the flag and frozen PMM, after the
  budget the terminal row appears once and `restart_fail_streak` is pinned; the class must not
  depend on serial text.
- `daemon_restart_supervisor_silent_when_latched` (`servers_daemon_restart`; step 7b): drive a scratch
  entry to the latched state via `restart_index()`, then call the public
  `supervisor::service_pass(self, 0)` (`supervisor.hpp:90`) `MAX_RESTART_COUNT + 2` times; assert
  `count_dmesg(DAEMON, kDmesgBase_DAEMON + 16)` and the `+7` count are both unchanged by those calls,
  `restart_suppressed(i)` stays true, and a non-latched refusal (e.g. an `ADMISSION_DENIED`-shaped
  scratch entry) **still** emits its warn/`+16` once — the silence must be latch-specific, not a
  blanket mute.
**New host tests (dev lane, `tools/meson/tests/test_verdict_parser.py`):** the nine fixtures of step 11.

**Existing classes (dev lane, one boot per class, one history row each):**
| Class | Why | Last row (source) | Timeout |
|---|---|---|---|
| `servers_daemon_restart` | the changed mutator | 11/0, 1007ms (2026-11-29) | policy `expect_timeout` 120s; wrapper ≥ 60s (1.5×1.0s floor) |
| `servers` | aggregate regression (83/0, 2026-12-02) | 83/0, 7898ms | 120s policy; wrapper 60s |
| `memory_static_pools` (default + pools1) | deny legs + the verdict fix | 7/0 585ms; pools1 9/0 21ms | 60s each |
| `memory_pmm` | F21 deny/overlay untouched proof | 31/0 11.6s x86; 27.0s aa64; 30.3s rv64 | 20s / 45s / 46s |
| `memory_mempool` | TCB/pool pin | 9/0 185ms | 60s |
| `core_memory` | pmm/static-pools/handover groups | 158/0 57.7s | 87s |
| `selftest` | CI gate | 165/0 15.5s | 24s |
- aarch64 + riscv64 directed: `servers_daemon_restart` + `memory_static_pools` (pools1) + builds.
  Never substitute the x86 list for the per-arch lists (LEARNINGS #407/#417 trap).
- Discipline: derive timeouts from the last recorded row ×1.5, one history row per run with the
  measured time, and a zero-S-line TIMEOUT is an identical-binary retry, never a green
  (`tools/test-policy.tsv` is the authoritative outer backstop: default 120/600, heavy 250, rv64 400/1200).
- `run_all_classes.sh` 2×3 is the **release-version** gate: QE owns it. Note the pre-existing
  blockers it will hit and does not belong to this plan: #643 (release link break), #651 (hal),
  #652 (deadline), #653 (bench), smp_multicpu/smp stalls, `proc_elf` H2 flake.

## SIL 3 / SAFETY RISKS

- [S1] **A suppression latch could strand a genuinely recoverable daemon.** A transient load failure
  (pre-freeze OOM, admission table churn) must not permanently disable restarts. — Mitigation: the
  budget counts *consecutive* failures only; any successful restart clears streak and latch; 
  `reset_restart_count()` and `capture_state/restore_state` clear it; the terminal state is an
  explicit ERROR row, never silence. Step 4 keeps the existing give-up semantics for the
  `restart_count` path.
- [S1] **New statics in the tick tail could add cost or a lock.** — Mitigation: mask test + integer
  increments only, no allocation, no `Logger` on the latched path, mutated inside the existing
  per-entry busy claim and touched by relaxed atomics on every path (INV-573-2/2b/3);
  `servers_daemon_restart` + `servers` + `selftest` re-run.
- [S2] **Silencing the supervisor leg could hide a genuine second failure mode** (the same entry,
  a different cause, e.g. admission denial after a budget reset). — Mitigation: the skip is gated on
  `outcome == LIMIT` **and** `restart_suppressed(i)`; no other outcome loses its warn/`+16`; a success
  clears the latch so the next failure is loud again; QE's
  `daemon_restart_supervisor_silent_when_latched` asserts the non-latched refusal still logs, and
  `servers_daemon_restart` (11 tests, incl. the give-up/LIMIT rows) runs before the audit hand-off.
- [S1] **A host recovery change could fabricate a PASS and mask a real regression** on the gate every
  other class depends on. — Mitigation: INV-573-6 three-relation gate + contradiction ⇒ `None` +
  skip-on-PASS/FAIL + nine new fixtures, including "real failure never becomes PASS".
- [S2] **`run_all_classes.sh` fallback could flip a red run green.** — Mitigation: the fallback only
  re-reads the harness `RESULT:` line the same log already produced, and the panic/stall branches keep
  their existing precedence (step 10, INV-573-7); `bash -n` + a live pools1 run.
- [S2] **Restart-budget semantics could regress the 11 `servers_daemon_restart` tests** (they assert
  `restart_count`, exactly-one `DAEMON+1`/`+2` records and the give-up row). — Mitigation: streak is
  a separate counter; first-failure logging is preserved; run the class (and `servers`) before
  handing the diff to audit; QE owns any count/message expectation updates.
- [S2] **`src/lib/test.cpp` remains the root-cause-adjacent file** (15 separate `raw_write` calls,
  `:997-1030`) and is test-only scope this lane does not own. — Mitigation: Phase 1 removes the
  storm at the source, which is what makes the summary contiguous again; if a gate still shows a
  split summary the atomic single-write becomes a QE stub request (OQ-1), never a dev edit.
- [S3] Reusing `kDmesgBase_DAEMON + 7` for the terminal row (no new catalog code) — verified by
  `grep 'kDmesgBase_DAEMON + 7'` before landing; `+8` stops being emitted per cadence.
- [S3] `servers_daemon_restart` history holds two pre-existing red rows (2026-11-29 9/2 and 10/1,
  7.7s/7.0s) — record the new rows; treat as red until a green identical-binary run proves otherwise,
  and file an issue if the 2026-11-29 shape reproduces.
- [S3] The pools1 leg's 8 by-design `memory_pmm` fails (allocating `pmm_alloc*` tests under a frozen
  PMM) stay out of scope; the close comment must state that shape explicitly so it is not read as a
  regression from this diff.
- [S3] `qemu_test.py` recovery cannot repair every interleave shape under the narrowed parse: a
  *field split mid-number* or a digit-bearing prefix (`[DAEMON] pid=9`) makes the line not match and the
  function returns `None` — acceptable fail-closed direction (red verdict, never a fabricated count).
  This is why Phase 1 is the primary fix and Phase 2 only the defence in depth; the close comment must
  record the direction so a future auditor does not read `None` as a regression.

## OPEN QUESTIONS

- **OQ-1 (blocks the `src/lib/test.cpp` stub request only — not steps 1-10, and not the step-11 host
  fixtures, which are dev-lane tooling and proceed regardless).** Who owns the atomic single-write
  `TEST SUMMARY` in `src/lib/test.cpp`? `audits/plan-573-closeout.md` step 6 assigns it QE
  (test-only scope);
  QE's 2026-12-01 21:30 comment assigns it to the dev lane. This plan assumes **dev does not edit it**
  and closes the defect at the restart-storm source instead; if the post-Phase-1 gates still show a
  split summary, the atomic write is issued to QE as a stub request. Confirm.
- **OQ-2 (storage choice, already decided here so the coder is not blocked).** Failure budget as TU
  statics (chosen: no `DaemonEntry` change, snapshot offsets in `test_isolate.cpp:206-213` are
  `sizeof`-derived but the buffer chain is QE-owned) versus a new `DaemonEntry` field (cleaner
  diagnostics, touches every offset and the QE layout). Confirm the TU-static choice, or hand the
  struct variant to QE with the layout delta. Either way the storage carries the atomicity rule of
  INV-573-2b (relaxed `__atomic_*` on every read/write, no new lock) — that S3 is cured in the plan,
  not deferred to the coder.
- **OQ-3 (close gate).** Is a green pools1 verdict (recovery path) plus the full 2×3 matrix QE-owned
  evidence sufficient to close #573, given the release legs are blocked pre-existing by #643? This
  plan assumes yes with #643 cited in the close comment; if the release matrix is mandatory first,
  #573 stays open behind #643.
- **OQ-4 (supervisor path — corrected site).** The emitter is `supervisor::service_pass()`
  (`supervisor.cpp:280-339`: `Logger::warn("supervisor: restart failed (outcome=%u)")` +
  `kDmesgBase_DAEMON + 16` on every non-`OK` outcome), **not** `service_pending()` (`:153-184`, which
  emits only the one-shot `DEATH_WAKE_PULSE` poke and the `+21` one-shot). Step 7b covers
  `service_pass()` in the same commit. Remaining open item: **`daemon::ensure_running()`**
  (`daemon_mgr.cpp:392-508`) runs its own `elf::load` and its own warns, bypassing `restart_index()`.
  This plan **fences it as test/boot-path only** on call-site evidence: `grep -rn 'ensure_running('
  src/` = 8 call sites, all under `src/kernel/test/` (`test_mk_death.cpp:323,376,719`;
  `test_daemon_restart_crash.cpp:105,108,147,175,233`) plus comment-only mentions in
  `test_ss_deadline.cpp`/`scheduler_snapshot_fields.cpp` — **zero production callers**, so it cannot be
  cadence-driven into a storm; step 7b adds one doc line recording that it bypasses the budget by
  design (every call is explicit). If the owner prefers belt-and-braces, route its `elf::load` denial
  through `note_restart_failure()` as well — then step 7b grows one line and the fence note becomes a
  budget note. Confirm the fence (default) or the route.
