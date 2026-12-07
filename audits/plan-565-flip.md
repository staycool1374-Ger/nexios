# PLAN: F12 sync-srv PD flip-gate (#565 commit 4) — `CONFIG_SYNC_SRV` debug 1 / release 0

**Retrieval (check-7):** graphify BFS `sync-srv PD EVENT_SET EVENT_WAIT proxy funnel tombstone` → 71/168 nodes (`sync_srv.cpp`, `sync-srv.c`, `proc_mgr_proxy.cpp`, `srv-pd-parity.py`, `plan-565-sync-srv.md`, death-funnel report) — USED for proxy/PD/precedent neighbourhood; Obsidian vault `jarvis` "sync server EVENT_SET EVENT_WAIT" → 0 matches — disposition: `docs/specs/sync-srv.md` + `audits/plan-565-sync-srv.md` + code audit `report-20261129-115748-565-code.md` are the written precautions (read in full). Files re-read as-is: `sync_srv.cpp` (536), `sync-srv.c` (288), `syscall_handlers_sync.cpp`, `nexios_config.h:670-742,1643-1663`, `taskdefs.cpp:505-564`, `shell.cpp:373-406,2588-2602`, `task.cpp:3085-3090`.

## AFFECTED FILES

- `src/kernel/sync/sync_srv.cpp` — (a) self-RPC refusal branch in `rpc_once`; (c) two comment corrections (`g_bind_status` doc, `ensure_bound` doc). No logic change beyond the one branch.
- `userspace/sync-srv.c` — (b) token-checked `WAIT_CANCEL` disarm (one comparison); (g) drop `<stdio.h>`, drop five write-only counters + increments, correct `SYNC_MAX_GROUPS` pin comment.
- `src/services/shell.cpp` + `src/services/shell.hpp` — (d) new `cmd_syncfault` (verbatim `timerfault` shape, double-guarded `#if CONFIG_SYNC_SRV_FAULT_INJECT && CONFIG_SYNC_SRV`) + registration.
- `src/kernel/nexios_config.h` — flip: `CONFIG_SYNC_SRV` default `#if defined(CONFIG_DEBUG)` 1 / else 0; doc + validator text; pre-flip: `-syncfault` builddir recipe comment.
- `docs/specs/sync-srv.md`, `docs/specs/microkernel-transition.md:1272`, `src/kernel/task/taskdefs.cpp:527-528` — status text only.

## INVARIANTS & CONCURRENCY BOUNDARIES

- **I1 — flip is default-only.** Flip commit has NO executable change; pre-flip has ALL code. Pre-flip ON-leg gates == post-flip default gates in counts; any delta = defect.
- **I2 — no runtime knob branch.** `#if`-only; grep-proof at review.
- **I3 — release OFF leg untouched.** Post-flip release kernel link has zero `sync::sync_srv::*` symbols; pre/post-flip release symbol-set hash equal. (Initrd `bin/sync-srv.c.elf` predates the flip via packaging glob — identity claims are kernel-link vs current main.)
- **I4 — park discipline untouched.** (a) returns before arm/wait stores; (b) userspace-only; (c) comments. Lap body, mismatch counter, hold slot, fail-path CANCEL send, `clear_wait_state()` byte-verbatim. No new IrqGuard/lock/order change.
- **I5 — wire unchanged.** `kSyncSrvWireVersion` 1, `SYNC_WIRE_VERSION` 1, `sizeof(SyncRpc)` ≤ 48.
- **I6 — static bounds unchanged.** 64 = 64 pins stay; no allocation, no new table.
- **I7 — ResourceTracker / daemon-ceiling unchanged.** 17 SDF rows, static_asserts, watch quota unchanged; test deltas 0.
- **I8 — dev never edits test trees.** `src/kernel/test/**`, counts, history rows QE-owned; `srv_sync` exists only on testbed. Dev acceptance uses existing classes.
- **I9 — ordering.** Pre-flip fixes → knob-1 3-arch build/link → knob-1 gates → OFF-leg identity → flip (separate) → post-flip gates → audit. Flip never bundled; single-revertable.

## STEP-BY-STEP CHANGES

**Commit A — pre-flip fixes (production; separate).**
1. `sync_srv.cpp rpc_once`: self-RPC refusal `if (cur->id == pid) return false;` after pid/alive guards (covers BIND/SET/WAIT_ARM; restores F3/F14 claim).
2. `sync-srv.c` WAIT_CANCEL arm: token-checked disarm `if (idx >= 0 && armed && token == arg0-low32) armed = 0;` + header line.
3. `sync_srv.cpp` comments: `g_bind_status` + `ensure_bound` doc corrections.
4. `sync-srv.c` nits: delete stdio include, `g_my_id` + assignment, 4 counters + increments; rationale in header; rewrite SYNC_MAX_GROUPS pin comment.
5. `shell.cpp`/`shell.hpp`: `cmd_syncfault` (timerfault shape, double guard) + registration with "Terminate sync-srv PD (fault drill)". Dev-owned (QE cannot edit src/services/).
6. `nexios_config.h`: FAULT_INJECT doc + exact `-syncfault` builddir recipe (never reconfigure `build/meson-<arch>`).
7. `sync-srv.md`: CANCEL token rule, forged-wire note, counter rationale, syncfault row.

**Build/link gate (3 arch).**
8. Style gate + ON-leg link all arches (`-Dconfig_defs=-DCONFIG_SYNC_SRV=1`, `build/meson-<arch>-sync`): `bin/sync-srv.c.elf` staged, static_asserts pass, no new warnings, proxy symbols only in ON builddirs.
9. x86_64 `-syncfault` builddir: `syncfault` in help + nm; default builddirs must NOT contain it.

**Gates (knob-1 ON builddir; OFF-leg identity).**
10. Per arch ON debug: core_sync, ipc, core_sched, servers, deadline, capability, proc_elf, storage, selftest; then x86_64 `all`, aa64/rv64 `run_all_classes.sh debug`. History row per run.
11. OFF-leg identity: nm symbol-set hash equal pre/post-fix on release ELFs (3 arch); release `all` 84/84 unchanged.

**Commit B — the flip (one line of behaviour, separate).**
12. `nexios_config.h`: default `#if defined(CONFIG_DEBUG)` 1 / else 0; doc "debug 1 / release 0 (commit 4; release leg pending Q6)"; validator text.
13. Status text: `sync-srv.md`, `microkernel-transition.md:1272`, `taskdefs.cpp:527-528`.
14. Post-flip default rebuild (3 arch) + step-10 list (`all` too), counts == step 10 exactly; release rebuild + step 11 identity. Retire `-sync` dirs after match.
15. Evidence block on #565; full diff to auditor; report + DECISION comment.

## TEST STRATEGY

- New dev tests: none. `srv_sync` + remove_waiter stay QE-owned on testbed.
- Dev acceptance: knob-1 ON → listed classes + `all`; post-flip default → same, counts must match; release → `all` 84/84 + symbol identity; arch_aarch64/riscv64 ride the matrix.
- Count-drift rule: any expected-count shift at knob-1 halts dev → report to QE (row edit is testbed lane).
- QE-owned at flip: srv_sync 10/10 at flipped default (testbed rebased), core_sync 109/109, core_sched sane load, Q6: (i) syncfault drill (kill → typed wake → restart → rebind epoch+1, tracker 0) + parity re-probe; (ii) soak/concurrency (interleave, noisy-inbox per S3-R1, table saturation); (iii) perf ceiling (RPC vs OFF-leg, release-leg input).
- History: one row per run via test_history.py; no duplicate-timestamp rows.

## SIL 3 / SAFETY RISKS

- [S1] Stale-cancel disarm race → token check (step 2), proven by QE stale_wake_token + crash_restart stubs.
- [S1] Flip makes knob-1 the debug default → all code gated pre-flip in identical-code ON builddir; flip is one-line default, isolated-revertible; release stays 0.
- [S2] Self-RPC budget burn → step-1 refusal before any arm/wait.
- [S2] shell.cpp shared-file touch → verbatim timerfault shape, double guard, 3-arch knob-0/1 builds.
- [S2] PD counter removal → typed -EAGAIN end-to-end + epoch rule + kernel SYNC+21/+22 rows; rationale in spec.
- [S3] Doc/status drift → single commit, 4 sites, grep-verified (`rg 'debug 0 / release 0'` → 0).
- [S3] OFF-leg wording — kernel-link symbol identity vs current main (step 11), stated in issue comment.
- [S3] S3-R3(f) tombstone RELAXED → deferred to owning issue; dev files kernel:sync follow-up before flip lands.
- [S3] Evidence sloppiness → test_history.py rows (5-row trim + visual diff in step 15).

## OPEN QUESTIONS

- Q6 ownership split: `syncfault` in shell.cpp → dev-owned (this plan); drill driver (tools/sync-srv-fault*.py, .exp, fault-inject ISO) proposed QE-owned — confirm QE may edit tools/, or dev writes driver + QE runs/reports.
- Release-leg enablement: #565 closes on debug flip with release pinned 0 (release 1 deferred) — plan carries no second flip.
- `srv_sync` landing: QE rebases testbed onto flip commit, runs 10 stubs at default knob 1.
- Count-drift ownership: QE-edits row on testbed; flip waits.

## OPTIONS

1. Option A (recommended): flip now with (a)+(b)+(c)+(g) + syncfault (d-dev). Fail-fast refusal + token compare; knob-1 green on stubs; Q6 proceeds on flipped default. Smallest diff, one-line revert.
2. Option B: wait for all S3-R3 incl. (e)+(f). Buys nothing for debug flip; delays F12. Only if enabling release leg same cycle.
3. Option C: no-flip (0/0). Keeps proxy unexercised in default. Rejected.

## CROSS-ARCH

- Proxy + PD shared C++/C, no arch conditional (audit check: no `#if defined(__x86_64__)` in either commit).
- Gates x86_64/aarch64/riscv64 for pre-flip ON + post-flip default; `run_all_classes.sh <arch> {debug,release}` per arch; arch_aarch64/riscv64 in post-flip matrix.
- Per-arch `-Dconfig_defs` builddirs via cross files; never reconfigure `build/meson-<arch>`.
- `tools/srv-pd-parity.py` x86_64-only by design (documented exception); aa64/rv64 via class matrix + testbed stubs.

## RETRIEVAL (check-7)

- graphify "sync-srv PD EVENT_SET EVENT_WAIT proxy funnel tombstone" BFS → 71/168 nodes (sync_srv.cpp, sync-srv.c, proc_mgr_proxy.cpp, srv-pd-parity.py, plan-565, death-funnel report) — USED for proxy/PD/precedent.
- Obsidian vault `jarvis` "sync server EVENT_SET EVENT_WAIT" → 0 — disposition: specs + plan + audit are the written precautions.
