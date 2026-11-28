# PLAN-546-ATTRIB: attribute the two deterministic `core_sync` park-test failures

**Issue:** #546 (parent; children #628–#631 landed and CLOSED). **Phase:** attribution only — NO code changes, no test edits, no worktree/main mutations.
**Branch:** `main`. **Failing artifact:** TIP-`d3aab014c` + QE-`c435d366d` (KVM qe-station), `core_sync` 103/105.
**Status:** DRAFT — pending plan audit.

## Failing pins (re-derive from artifact tree before naming, PIN-1)

- T1 `lock_park_taken_under_contention` (`src/kernel/test/test_park_lock.cpp`, reported `:183`): the `d0==0` leg asserts `lock_spin_fallback_count()==0` (park>=1). Corroborate with `[PARK-TEST] contention entry depth=` — must read `0`; if `1`, the real failing assert is `:185`/`:186`/`:188` (shifted tree).
- T2 `lock_park_at0_contention` (reported `:715`): non-`arm_failed` leg asserts `lock_park_exhausted_count()==exh0`. Exhaustion counter moved.
- Both deterministic ×3 identical-binary runs — not a load flake. Pre-merge KVM evidence ABSENT (prior greens Mac TCG only).

## Suspect (code read, not changed)

- `src/kernel/sync/park_lock.cpp`: `note_denied()` L43-46, `park_window()` L113-154, guard ctor park loop L490-613, exhaustion L565-567, `note_rearm_budget()` L451-467, post-546-B `probe_latch_fire`/`note_contend_probe`/`spin_contended_hook` L683-763. Only writer of `g_spin_fallback_count`, `g_park_exhausted_count`, `g_park_denied_reason`, `g_park_count`.
- `src/kernel/sync/spinlock.hpp`: 546-B `lock()` L61-88 (1024 `CONFIG_LOCK_CONTEND_ROUNDS` + hook), `lock_irq_atomic()` L94-117 (hook-free). Hook is the only non-park caller reaching park mutators.
- `src/kernel/sync/spinlock_hook.{hpp,cpp}`, `src/kernel/nexios_config.h` L1230-1320 (`SPIN_ROUNDS=1024`, `CONTEND_ROUNDS=1024`, `PARK_TICKS=2`, `MAX_ATTEMPTS=8`, `REARM_BUDGET=64`).
- `src/kernel/test/test_park_lock.cpp` READ-ONLY to dev lane. T2's leg selector (`:709-711`) reads global `lock_park_denied_reason`, a last-writer-wins scalar the hook also writes — a foreign write can flip T2 into the strict leg.
- Commit `eb1ece3522cc6` (546-B) touched exactly these counter paths.

## Key invariants (discriminator basis)

- PIN-2: post-B, `g_spin_fallback_count` has five writers, three hook-reachable from unrelated contended `SpinLock::lock()` — counter exclusivity no longer holds.
- PIN-4: exhaustion needs 8 consecutive contended windows × 2 ms = 16 ms vs 10 ms holder hold ⇒ ~6 ms slack an environment can flip.
- PIN-5: `g_park_count` has one writer (guard ctor L532), hook never touches it.
- PIN-6: `spin_contended_hook` fires only after 1024 contended pause rounds; fire-frequency scales with `arch::pause()` cost ⇒ hardware-dependent (KVM `-cpu host` vs TCG `-cpu max`). A post-B-only fault can be deterministic on one accelerator and absent on the other.

## Evidence protocol (cheapest first)

1. **Assert-identity recovery (no build).** Print T1 L170-192 / T2 L705-720 in the artifact tree; capture harness `record_failure` lines + all `[PARK-TEST]` / `[PARK]` / `lock: contended-spin denied` lines (last two shapes exist only post-B) from the three station logs. Build tuple `(d0, parkΔ, fbΔ, exhΔ, escΔ, forΔ, clobΔ, probe-line?, exhaust-line?, holder state)`.
2. **Classify** per discriminator: post-B TCG green (observed 105/0) is given. `exhΔ>0` + holder `BLOCKED/h_sleep=1` ⇒ timing class (PIN-4 margin); `exhΔ>0` + holder `RUNNING∧in_rq` or unknown ⇒ real liveness (a). `contended-spin denied` present ⇒ hook fired in-run. T1 fail at `d0==1` ⇒ waiver mis-scope check (#578).
3. **TCG-side pin (local, 1 build, 3 runs):** `python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class core_sync` ×3, budget 12 s wall (1.5×7773 ms; harness cap 250 s). Expect 105/0 + history rows. Local red ⇒ drop (c), adjudicate (a)/(b) from tuple.
4. **Station margin probe (QE, 1 build, 2 runs):** rebuild current tip with `-DCONFIG_LOCK_PARK_MAX_ATTEMPTS=32` (`#ifndef`-guarded, no source edit), `core_sync` ×2. Green ⇒ 6 ms window/hold margin (timing); red ⇒ margin-independent (hook/counter channel or genuine liveness).
5. **KVM stash-control (QE, definitive (a) vs (c)):** same station/harness, interleaved identical-binary: pre-B tree at `44bba28d6` (546-A tip) vs post-B `origin/main`, `core_sync` ×3 each, rows tagged `STATUS: KVM-CONTROL preB|postB`. preB green ∧ postB red ⇒ (a); both red ⇒ (c); both green ⇒ re-scope (artifact-vs-main delta, not B).

## Verdict + route (no code this phase)

- **(a) 546-B regression** → dev production fix on `main`, full plan→implement→audit chain. Target invariant: park diagnostics are park-local — hook decisions get dedicated counters and never overwrite the guard's deny reason; hook-internal arm/window failures must not move the guard's fallback counter. Scope `sync/park_lock.{hpp,cpp}` + `spinlock.hpp` doc contract; parity evidenced by `arch_aarch64` + `arch_riscv64` + `core_sync` ×3 x86_64.
- **(b) stale expectations** → hand back to QE with the exact post-B pin update (fb/exh now include hook writers; `arm_failed` must be park-site-scoped). No dev test edits.
- **(c) KVM-env** → document KVM baseline (station row + policy/docs note, no gate weakening without audit); 6 ms margin becomes its own tracked issue, not a #546 blocker.
- Post attribution evidence + history rows on #546 so the parent closes on a documented basis.

## Tests / timeouts

- This phase: none new. Classes: `core_sync` (105) 3× TCG + station matrix; `synchronization_spinlock` (10) hook semantics; `core_sched`/`arch_*` only if a fix lands.
- Every run appends one `test-history.txt` row. Local budget 12 s; station 34 s (observed 22.7 s); cap 250 s (`heavy`).

## Risks

- [S1] Wrong-branch attribution masks a real post-B park/liveness defect → step 5 interleaved control mandatory before any verdict.
- [S1] `(c)` verdict on a real liveness regression → step 1 must read the `[PARK] exhausted … holder_*` block, not just the assert line.
- [S2] QE `file:line` may be from a shifted tree → step 1 re-derives lines + requires the `depth=` corroboration. OPEN: QE tip `c435d366d` may exist only in the QE worktree — QE must supply `git show <tip>:src/kernel/test/test_park_lock.cpp | sed -n '170,195p;705,725p'` + serial logs.
- [S3] Doc-block contracts still describe pre-B counter semantics; whichever verdict lands, a one-line note is owed to `docs/specs/irq-preemption-contract.md`. Vault gap recorded: no note covers post-B counter scope.

## Retrieval (check-7)

- `graphify query "bounded spin park hook lock park fallback AT0 contention"` → park_lock.cpp / spinlock_guard.hpp / scheduler.md / test_sched_helpers.hpp (USED: subsystem orientation).
- `obsidian_search_vault "546"` → `audits/plan-546.md` + `audits/report-20261126-546B-plan-r2.md` (USED).
- `obsidian_search_vault "546 park bounded spin AT0"` → 0 hits; `"park_lock spinlock"` → 0; `"spinlock"` → pre-546 audits only (IGNORED as stale).

## Non-goals / stop

No code, test edits, worktree/main mutations, release legs, other classes, full-suite, gate changes, ROADMAP/BUGS edits. Max 3 analysis iterations (logs → local TCG → margin probe; stash-control is the decision step, uncounted), then Rule-D GDB batch surveillance (`gdb_run.py debug-test … --class core_sync`) with watchpoints on `g_spin_fallback_count` / `g_park_exhausted_count` / `g_park_denied_reason` — output is cause-attribution only, never pass/fail evidence.
