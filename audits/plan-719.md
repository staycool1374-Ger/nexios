# PLAN: #719 — clear the rewind-orphaned daemon restart claim word in restore_state()

Base: branch `main`, tip `2e5d34d39995e5d392134290c8d56d3ee10c4d73` (read from `.git/refs/heads/main`). Planner only writes this artifact; no production code changed.

## RETRIEVAL ARTIFACTS (mandatory, this session)

| Query | Tool | Disposition |
|---|---|---|
| `daemon restart claim g_restart_busy_mask RestartClaim test isolation snapshot restore daemon_mgr` | graphify `query_graph` | **used** — confirms the claim word/RAII and restore path are confined to `daemon_mgr.cpp`, with callers `restart_stale_daemons()` (tick poll `scheduler_tick.cpp:1254` via `lib/test.cpp:650,974`) and `supervisor.cpp:336`; restore is called only by `test_isolate.cpp:3168`. |
| `obsidian_search_vault "daemon_mgr restart claim snapshot restore 719"` | obsidian (vault `jarvis`) | **used (empty)** — no vault note; authoritative repo docs are `docs/specs/test-harness.md` §2 step 21 / Daemon reconcile (#707) and `docs/specs/liveness.md`. |
| Issue #719 + 5 comments | GitHub `issue_read` | **used** — convicting QE evidence: `mask=0x40` (idx 6) set on first call with no ACQ in the run, task TERMINATED for 81 retry ticks, anycpu=0; RAII claim never releases because snapshot restore rewinds the holder; #707 reconciled PIDs only. |
| Direct source reads | read/grep | **used** — `daemon_mgr.cpp/.hpp`, `test_isolate.cpp:1363-1445,1530-1595,1865-1960,2310-2370,3110-3210`, `scheduler_tick.cpp:1235-1267`, `supervisor.cpp:290-374`, `test_mk_death.cpp:404-482`, `test_daemon_restart_crash.cpp` (whole), `docs/specs/test-harness.md:180-238`, `src/lib/test.cpp:650,974`. |

## SCOPE DECISIONS (a)–(d)

- **(a) Clear in `restore_state()` only; do NOT clear in `capture_state()`.** `capture_state()` (:263-279) currently resets the failure-streak/suppressed/wanted masks because those are **policy latches** whose baseline state must be pristine; the snapshot does not capture them. The busy word is different: it is a **transient mutual-exclusion token owned by an executing call frame** (`RestartClaim`, :123-132). `snapshot_create()` does not discard the current world — after `quiesce_exit()` existing execution resumes (quiesce stops AP dispatch only, `docs/specs/test-harness.md:234`). Zeroing a live claim at capture would break INV-S2 and allow a double-spawn if a tick ISR/AP or suspended caller still holds the bit. `snapshot_restore()`, by contrast, rewinds every task stack/TCB context: a post-snapshot holder's `RestartClaim` destructor can never run, so any bit set at restore is rewind residue that would permanently wedge the entry. Clear it there, before the reconcile.
- **(b) Stay silent in `restore_state()` — no dmesg, no WARN, no serial.** `restore_state()` has a documented hard precondition: lock-free, allocation-free, log-free, in the BSP IF=0 quiesce window (`daemon_mgr.hpp:183-188`, `daemon_mgr.cpp:308-310`); the #707 reconcile deliberately emits no DAEMON row and a dmesg row in the quiesce window risks TEST-SUMMARY splitting/serial starvation. Do not add a field log line here. DEBUG observability is provided by a test-only injection/query seam (below) so QE can prove the clear deterministically; a read-only DEBUG accessor can serve diagnostics without logging.
- **(c) No fail-closed panic anywhere in this change.** `restore_state()` is the recovery path: panicking on a non-zero claim word would convert the #719 daemon no-op into a boot/test kill and could fire on a legitimate AP ISR/suspended-holder claim at the wrong instant. `capture_state()` must not panic either (a live claim is legal while execution continues). Hardening is: (1) clear to zero at restore so the restored world starts claim-free, (2) keep a single-caller precondition documented on `restore_state()`, (3) DEBUG-only test seam, (4) `RestartClaim::~RestartClaim` unchanged (AND-ing an already-cleared bit is harmless).
- **(d) Verification** = station KVM x86_64 debug `servers` repeated runs (the #719 gate; QE observed the leak there), plus `servers_daemon_restart` (the restore/crash test class), cross-arch compile/link (aarch64, riscv64 debug), and `validate_style.py`.

## AFFECTED FILES

- `src/kernel/daemon/daemon_mgr.cpp` — clear `g_restart_busy_mask` with a release atomic store in `restore_state()`'s existing mask-reset block (near :289-300), before the restored-pid reconcile; update comments at :58-66 and :289-300. Add DEBUG-only test seam definitions (injection/query of the claim word) near the other accessors (~:821-853).
- `src/kernel/daemon/daemon_mgr.hpp` — update the `restore_state()` contract comment (:172-189) to state the restart claim word is cleared on rewind (silent, same hard preconditions); add `#if defined(CONFIG_DEBUG)` declarations for the QE-only claim-word seam (no release token stream change).
- `docs/specs/test-harness.md` — amend step 21 (:204-210) and the #707 reconcile note (:222-232) to record the #719 claim-word clear (a claim cannot survive a rewind because its holder frame is discarded; cleared silently, never restored; capture does not clear it).
- `audits/plan-719.md` — this plan (uncommitted artifact).

Explicit non-scope (do not touch): `src/kernel/test/**` (QE-owned, including `test_mk_death.cpp` and the QE-owned `daemon_cell_stale_heal` bound-retry); `src/kernel/test/test_isolate.cpp` (already calls `restore_state()` at :3168; no harness edit needed); `RestartClaim`/INV-S2 acquire/release semantics unchanged; `capture_state()` mask logic unchanged; `reset_clear_daemons()` unchanged (reboot teardown does not rewind stacks, so a held claim there is not provably orphaned); no new globals/config knobs/ResourceTracker counters; no logging.

## INVARIANTS & CONCURRENCY BOUNDARIES

### INV-719-1 (restored world is claim-free; mutual exclusion preserved after the boundary)

`restore_state()` executes only in the BSP IF=0 quiesce window (single caller `snapshot_restore()`, `test_isolate.cpp:3168`; hard preconditions `daemon_mgr.hpp:184-186`: lock-free, allocation-free, log-free, idempotent). It performs `__atomic_store_n(&g_restart_busy_mask, 0ULL, __ATOMIC_RELEASE)` alongside the existing mask zeroing, before the reconcile loop. After it returns, the word is exactly 0. No `RestartClaim` from the discarded (post-snapshot) world can execute its destructor — its stack/TCB context was rewound — so no live holder exists in the restored world; the next `restart_index()` acquires cleanly. Within the restored world, mutual exclusion between the tick poll and the supervisor is unchanged (acquire/release stays as-is in `restart_index()` :336-345, `RestartClaim` :123-132).

### INV-719-2 (restore_state stays allocation-free, lock-free, log-free, idempotent)

The added statement is one atomic store on an existing TU-static word — no lock, no allocation, no Logger/dmesg/serial, no TCB dereference, no loop growth. Repeating `restore_state()` with the same snapshot yields the same state (store 0 is idempotent). The debug-only test seam does not run in `restore_state()`.

### INV-719-3 (capture_state does NOT clear the claim word; policy masks unchanged)

`capture_state()` (:263-279) keeps its current zeroing of `g_restart_fail_streak[]`, `g_restart_suppressed_mask`, `g_restart_wanted_mask` only. It must not clear `g_restart_busy_mask`: capture does not discard executing frames, and a live holder continues after `quiesce_exit()`. This preserves INV-S2 (#191) at the baseline snapshot point.

### INV-719-4 (single word, no new state; release parity)

`g_restart_busy_mask` remains a TU-static `uint64_t` with the existing `static_assert(MAX_DAEMONS <= 64)` (:66). The restore clear is unconditional production code (debug and release). Only the QE test seam is `#if defined(CONFIG_DEBUG)`-guarded, so release binary semantics/token stream are unchanged apart from the one store. No ResourceTracker resource is created/allocated → zero tracker delta by construction.

### INV-719-5 (cross-arch parity)

The fix is architecture-neutral C++ in common `src/kernel/daemon/daemon_mgr.cpp` using existing `__atomic_store_n`; no x86-only code, no arch HAL change. All three arches compile and link the same path; aarch64/riscv64 builds must be verified green.

## STEP-BY-STEP CHANGES

1. `src/kernel/daemon/daemon_mgr.cpp` — in `restore_state()`'s existing mask-reset block (currently :293-300, immediately before the #707 reconcile loop at :311), add:
   ```
   // #719: a restart claim is an in-flight RAII token owned by a call
   // frame.  Snapshot restore rewinds task stacks/TCBs, so any bit set
   // here belongs to a discarded post-snapshot holder whose
   // RestartClaim destructor can never run; clear it silently (the
   // quiesce window is log-free) so an entry can never stay permanently
   // claim-busy.  Mutual exclusion inside the restored world is intact:
   // no holder exists after the rewind.
   __atomic_store_n(&g_restart_busy_mask, 0ULL, __ATOMIC_RELEASE);
   ```
   Place it with the other zeroing stores (after entries copy/clamp, before reconcile); do not touch `capture_state()`.
2. `src/kernel/daemon/daemon_mgr.cpp` — update the comment block at :58-66 (g_restart_busy_mask) to note that the claim is cleared on snapshot rewind (`restore_state`, #719) because the holder frame is discarded; and update the comment at :289-300 from "zero every restart-policy mask FIRST" to distinguish policy masks from the transient claim word (both cleared first; reconcile may arm wanted only).
3. `src/kernel/daemon/daemon_mgr.cpp` — add `#if defined(CONFIG_DEBUG)` QE-only test seam near the accessors (after `restart_wanted()` ~:843 / before `is_managed()`):
   ```
   #if defined(CONFIG_DEBUG)
   /// Test seam (#719, QE-owned): inject/query one claim bit to simulate a
   /// rewind-orphaned RestartClaim.  Never called by production code;
   /// restore_state() clears the injected bit so the test is self-cleaning.
   void restart_claim_inject_for_test(uint64_t index) noexcept {
       if (index >= MAX_DAEMONS) return;
       __atomic_fetch_or(&g_restart_busy_mask, 1ULL << index, __ATOMIC_RELAXED);
   }
   bool restart_claim_busy_for_test(uint64_t index) noexcept {
       if (index >= MAX_DAEMONS) return false;
       return (__atomic_load_n(&g_restart_busy_mask, __ATOMIC_RELAXED) &
               (1ULL << index)) != 0;
   }
   #endif
   ```
   No logging, no allocation, no lock; bounds fail closed (out-of-range returns false / no-op).
4. `src/kernel/daemon/daemon_mgr.hpp` — update `restore_state()` documentation (:172-189): in the paragraph describing the copy/clamp/zero-masks-first sequence, state that the per-entry restart claim word (`g_restart_busy_mask`) is also cleared silently on rewind (#719: a claim cannot legitimately survive a restore because the holder's frame was rewound; the restored world starts claim-free), preserving the lock-free/allocation-free/log-free/idempotent contract; note `capture_state()` deliberately does not clear it. Add the matching `#if defined(CONFIG_DEBUG)` declarations after `restart_fail_streak()` (~:129-137) with the same Doxygen contract (QE-only seam; out-of-range no-op/false; no release declaration).
5. `docs/specs/test-harness.md` — amend restore step 21 (:204-210) and the "Daemon reconcile at step 21" note (:222-232) to mention the #719 claim-word clear: `restore_state()` also stores 0 to the restart claim word before the reconcile (silent, no dmesg/serial, inside the IF=0 quiesce window); rationale: the holder stack/TCB is rewound so its RAII release can never run; `capture_state()` does not clear the claim word (execution continues at capture). Keep the I7 symmetry paragraph accurate.
6. No edits to `test_isolate.cpp` (already calls `daemon::restore_state` at :3168 inside the quiesce window), to `src/kernel/test/**`, or to `reset_clear_daemons()`.

## TEST STRATEGY / VERIFICATION

### New tests (QE lane only — dev must not edit test files)

- **[QE] Stub recommendation (testbed branch, not part of dev diff):** add `daemon_restore_clears_restart_claim` to `src/kernel/test/test_daemon_restart_crash.cpp` (register in `register_daemon_restart_crash_tests`, update expected count `servers_daemon_restart` 20→21 on testbed):
  1. Find a scratch vfsd image path (same pattern as existing `daemon_restore_live_pid_proxy_rederived` :497-528) or use any registered entry index; call `daemon::capture_state(saved, saved_num)`.
  2. Call `daemon::restart_claim_inject_for_test(idx)`; assert `daemon::restart_claim_busy_for_test(idx)` is true (simulates an orphaned claim).
  3. Call `daemon::restore_state(saved, saved_num)`; assert `daemon::restart_claim_busy_for_test(idx)` is false; assert a second restore leaves it false (idempotent).
  4. Probe that the entry is restartable again: `restart_index(idx)` no longer returns `NOT_STALE` due to the claim (e.g., with a bogus path entry expect MISSING_IMAGE rather than busy-skip); do not assert spawn success.
  Keep the test self-cleaning (restore clears the injected bit even if an assertion fails mid-test, because `snapshot_restore` runs after the test). Use `#if defined(CONFIG_DEBUG)` guard around the seam calls; this test runs in debug classes.

### Existing test classes to run (x86_64 debug unless noted)
- `python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class servers_daemon_restart` — exercises `restore_state` reconcile (#707 tests) plus the new seam if landed; must be 0 failures.
- `python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class servers` — aggregate including `daemon_cell_stale_heal` (bound-retry QE version) and daemon restart paths; local baseline first.
- `python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class smp_multicpu` (if 2-CPU runner available; TCG baseline otherwise) — claim-word atomic store in quiesce window with AP activity.
- `python3 tools/meson/qemu_test.py --arch x86_64 --build release --class servers` (and/or `selftest`) — release parity; fix compiled unconditionally, seam omitted.
- Cross-arch link/build parity: `python3 tools/meson/qemu_test.py --arch aarch64 --build debug --class servers_daemon_restart` and `--arch riscv64 --build debug --class servers_daemon_restart` (or build-only where class unsupported by policy) — common-code atomic compiles/links on both.
- `python3 tools/validate_style.py --quiet` → exit 0 (Errors: 0).
- Test-history rows: every class run appends automatically via `qemu_test.py`; never hand-edit.

### KVM acceptance (the actual #719 gate)
- Station KVM x86_64 debug, `-smp 2`, repeated `servers` class (same command as QE evidence): run at least 10 consecutive runs (the leak previously produced failures in 4/9 then 2/12 runs):
  `docker exec -i -w /work/nexios qe-station python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class servers`
  Assert every run is class-PASS with `daemon_cell_stale_heal` green (no `heal stale=12 new=12 restarts=0 d12=0` / no `heal-retry exhausted`); record the tally and log paths as an issue comment. Distinguish any unrelated #647/#716/#iocd failure shape rather than folding it into #719.

### Acceptance mapping
- A1 leak fix: INV-719-1 + [QE] `daemon_restore_clears_restart_claim` stub + KVM repeated `servers`.
- A2 restore contract preserved: lock-free/log-free/allocation-free/idempotent (grep + existing #707 tests green).
- A3 no ResourceTracker delta: no allocator/tracker edit; class runs clean.
- A4 style + 3-arch build/link green.

## ROLLBACK

- Production change is a few lines in `daemon_mgr.cpp/.hpp` plus one doc note: `git checkout -- src/kernel/daemon/daemon_mgr.cpp src/kernel/daemon/daemon_mgr.hpp docs/specs/test-harness.md` (or revert the single commit) returns to baseline `2e5d34d399`. No persistent state, ABI/config/test-count change, or ResourceTracker impact. If KVM evidence stays red for the claim shape, revert and re-form a hypothesis (3-attempt circuit breaker).

## SIL 3 / SAFETY RISKS

- [S1] Clearing the claim word while a real holder is still executing would break INV-S2 mutual exclusion (tick poll + supervisor double-spawn) and could double-allocate/hook a daemon. — Mitigation: clear ONLY inside `restore_state()`, whose single-caller contract (`snapshot_restore`, BSP IF=0 quiesce window) rewinds every task stack/TCB so no holder frame survives the boundary; `capture_state()` deliberately does not clear; `reset_clear_daemons()` unchanged; new debug seam is test-only and self-cleaned by restore.
- [S1] Restore-state must remain safe inside the IF=0 quiesce window: any logging/serial/lock/allocation there can deadlock or split dmesg. — Mitigation: single `__atomic_store_n`; no Logger/dmesg/serial/lock/allocation; preserves documented hard preconditions; existing #707 comment and code path untouched.
- [S2] Panicking on a non-zero claim at restore/capture would turn a recoverable daemon no-op into a boot/test kill (and could false-fire on a legitimate AP ISR/suspended claim at capture). — Mitigation: no panic added anywhere; restore is recovery (clear-to-zero); DEBUG test seam gives deterministic coverage without fail-closed panic.
- [S2] A claim held at snapshot baseline would mean the snapshot captured a task mid-`restart_index()`, whose restored stack resumes holding a RestartClaim while the word is zeroed. — Mitigation/assumption: baseline capture is taken after boot daemon startup; `restart_index` only holds a claim transiently during a restart pass; this is documented as the restore/discard contract (same premise #707 relies on for pid reconciliation). If future evidence shows a mid-restart baseline capture, track separately (out of #719 scope) rather than weakening restore.
- [S3] Observability: silent clear can hide recurrence. — Mitigation: KVM repeated `servers` run tally + [QE] seam test assert the clear; no field-invisible state beyond the existing claim word.
- [S3] Comment/spec drift and cross-arch parity: update `daemon_mgr.cpp/.hpp` comments and `docs/specs/test-harness.md`; arch-neutral C++ atomics; verify aarch64/riscv64 compile/link and `validate_style.py` (initialized locals, fixed-width types, no allocation, no exceptions, conditionals/format style per CODING_STYLE).

## OPEN QUESTIONS

- none blocking. Optional QE decision: whether to also add a direct regression test on KVM for the injected-bit restore path in `servers_daemon_restart` or rely on the existing class run + the new seam test.
