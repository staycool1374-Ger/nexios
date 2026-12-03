# PLAN: #515 residual slice — wire-status sign-extension, PD reply echo + fill gate, crash-path restart with tripwire

> **Artifact-path note.** `audits/plan-515.md` already holds the APPROVED landed-cycle plan
> (commit `300aa5ae1`, audit `report-20261202-124115-515-plan2.md`, cited by the 2026-12-02
> hand-off comment) and is left byte-untouched as evidence. This slice is therefore written to
> `audits/plan-515-residuals.md` — the in-tree precedent for a follow-up slice of the same issue
> (`audits/plan-564-stageE.md`, `audits/plan-564-pcid-fix.md`, `audits/plan-565-sync-srv.md`).
> Coordinator: if the plan-audit gate insists on the literal `audits/plan-515.md`, rename only
> after confirming the landed record survives (vault mirror `jarvis:/audits/plan-515.md`).
> Vault mirror of THIS plan: `jarvis:/audits/plan-515-r3.md`.

Source: planner subagent (dev lane, branch `main` @ `5ab9a68f1`), issue #515.
Inputs: QE conviction comment 2026-12-03T00:00:51Z (`qe-batch-10`, station `qe-633`, KVM) and the
work-begun comment 2026-12-03T13:12:58Z. Scope is the three dev-lane residuals; ENFORCE stays 0 and
the OFF default stays byte-identical.

## PROBLEM

Three convicted defects, all in production code, none in the QE test trees.

**R1 — kernel drops the wire-status sign (S2; blocks the live contract).** The PD reply field is
`uint16_t status`, a negated errno in two's complement. Every kernel consumer returns it
zero-extended, so a PD answer of `-2` arrives as `+65534`: `cap_broker_probe_get_policy` on an
unset target returns `+65534` instead of `-2` (TEMP-DIAG-proven 2026-12-01, still present at
`5ab9a68f1`). Read sites: `cap_broker.cpp:432` (`cap_broker_bind_op` into an `int64_t*`
out-param), `:511` (SET), `:538` (GET), `:572` (CLEAR); `cap_broker_probe_bind` and
`cap_broker_probe_loopback` inherit it through `bind_op`. The correct shape already ships in-tree:
`driver/block_srv.cpp:148/166/183` and `:494` sign-extend the identical 16-bit wire status via
`static_cast<int64_t>(static_cast<int16_t>(reply.status))`.

**R2 — no PD echo, so the consult cache never fills (S1 at the flip).** The PD reply never carries
`target_id`/`target_gen` (`cap-broker.c:69-76` preamble sets only op, epoch, owner id/gen and
`status_op`), so `policy_refresh`'s generation gate (`cap_broker.cpp:316`) always fails and no word
is ever published — the issue's "the kernel enforces the cached word" acceptance is unmet (QE b7 pins
the gap as a tripwire). The naive half-fix (echo only) is **worse**: with the echo in place and no status
check, `policy_refresh` would publish `mask = 0` with `valid = 1` for a `-ENOENT` answer, i.e.
turn "the broker has no entry" (absent, FALLBACK-3 semantics) into a *valid deny word* that FALLBACK-4
makes final and that keeps counting `deny++` until an intervening SET. The publish gate must require
`status == 0` **and** a matching target echo, or nothing is published.

**R3 — no crash-path restart (S1, availability turning into authority).** Under
`supervisor::owns_restart()` the supervisor's stale predicate is
`entry.pid != 0 ? !daemon_alive(pid) : entry.restart_count > 0` (`supervisor.cpp:170-183` and
`:280-290`, duplicated). The death funnel clears the PID (`scheduler_terminate.cpp:72` calls
`notify_death`) but never records *that a death happened*, and `restart_count` is 0 for a
never-restarted daemon — so a daemon that **crashes** reads as "never started" and is never restarted,
exactly as QE observed (`cbl_pd_restart_fallback`: `terminate_err(*pd, 0, DeathCause::Fault)` and
still dead after a 2000-tick window). Explicit `daemon::terminate()` (Admin) legitimately does not
restart today (`terminate()` resets `restart_count = 0`, `daemon_mgr.cpp:673`) and that behaviour
must be preserved (#564 `timerfault`/`procfault` precedent). Consequence once ENFORCE flips: a
crashed broker is never replaced, so every delegation consult takes FALLBACK-2 (allow-by-default) for the
rest of the boot, and deleting FALLBACK-2 (#656) without this fix turns the same crash into a permanent
deny-DoS. R3 is therefore an ordering dependency for #656, not a nicety.

Adjacent, recorded but not changed as behaviour: `policy_gate` consults on every ON leg regardless of
`CONFIG_CAP_BROKER_ENFORCE` (only the syscall/VFS *call sites* are ENFORCE-gated) while FALLBACK-1's
wording claims "the consult code does not exist". Disposition = doc-only (P4); gating the gate body
would flip QE's ENFORCE-leg expectations for no safety gain.

## RETRIEVAL (audit check 7 — queries and dispositions)

| # | Query | Disposition |
|---|---|---|
| 1 | graphify `query_graph "cap-broker GET status sign extension uint16_t PD uint8 return value"` (13 nodes) | **used** — located `broker_epoch` (cap_broker.cpp:55), the `status()`/`uint8_t` return-type neighbourhood and the `CapBrokerRpc` community; confirmed no other TU consumes this proxy's `reply.status` (grep-verified). Ignored `untyped_handover`/`SignalFrame`/`sbi_probe` name noise. |
| 2 | graphify `query_graph "cap broker policy serving refresh echo PD RPC loop"` (53 nodes) | **used** — surfaced the `vfs_srv.cpp` `rpc_once`/`fill_identity`/`epoch` reply-shape precedent (reply echoes request identity, validated before use) and confirmed `policy_refresh` is the sole fill path. Ignored `Ipv4Addr`/`IcmpEchoReply`/`statemachine` noise. |
| 3 | graphify `query_graph "CapBrokerRpc proxy bound cap_broker_set_policy"` (73 nodes) | **used** — `CapBrokerRpc` (hpp:50) sits beside `ProcMgrRpc` (proc_wire.hpp:53): the house pattern is bounded proxy call + typed status + identity-echo validation; `proc_mgr_proxy.cpp:50` shows the same zero-extension shape (named as an out-of-scope follow-up, S3). |
| 4 | graphify `query_graph "supervisor restart terminate_err tripwire died"` (101 nodes) | **used** — `supervisor.cpp`/`daemon_mgr.cpp`/`ServerRecord`/`restart_index()` in one community; placed `terminate_err` as the funnel entry and `service_pass` as the only restart decision point. Ignored logger/dmesg internals. |
| 5 | graphify `shortest_path cap_broker.cpp -> vfsd_authorize` | **used** — 3 hops (`cap_broker.cpp -> ipc.md <- syscall_handlers_fs.cpp -> vfsd_authorize()`), same as the landed cycle: confirms this slice touches no VFS code. |
| 6 | obsidian `search_vault(jarvis,"cap-broker")`, `("515")`, `("cap_broker_live")` | **used** — `audits/plan-515.md` (landed plan; I1-I12 and FALLBACK-1..4 to amend), `audits/plan-191-515-supervisor-m5.md` (INV-S1 single restart authority, INV-S6 consult off the client queue), specs `microkernel-transition.md` §7.2/§8.7/§13.3/§14, `driver-pds.md:10`, `privilege-audit.md:105`. Ignored `plan-516` and `plan-564*` bodies (used only as restart precedent). |
| 7 | obsidian `search_vault(jarvis,"supervisor restart")`, `("privilege audit")` | **used** — `plan-564-stageE.md` (procfault => death record => supervisor restart => epoch bump) and `report-20261129-110903-565-plan.md` (`crash_restart` "pins the single kill") = precedence R3 must not break. |
| 8 | Sources read directly | `cap_broker.{hpp,cpp}`, `userspace/cap-broker.c`, `userspace/cap_broker_policy.h`, `daemon/daemon_mgr.{hpp,cpp}`, `daemon/supervisor.cpp`, `task/scheduler_terminate.cpp`, `task/task.cpp:3082`, `task/scheduler_tick.cpp:1194-1211`, `task/taskdefs.cpp:266-282/464-472/714-773`, `driver/block_srv.cpp:130-190`, `nexios_config.h:1761-1792/1862-1890`, testbed `test_cap_broker_live.cpp` (read-only). |
| 9 | GitHub #515 body + 12 comments | **used** — 2026-12-03T00:00:51Z is the conviction record (OFF `cap_broker` 7/7 + `live` 11/11 on three arches; ON `cap_broker` 6/7, `live` 8/11 on three arches, ENFORCE x86 8/11). |

## AFFECTED FILES

- `src/kernel/cap/cap_broker.cpp` — R1 sign-extend `reply.status` at the four consumer sites; R2 publish gate in `policy_refresh` (`status == 0` plus identity echo) before the fill lock.
- `src/kernel/cap/cap_broker.hpp` — contract comments only: `CapBrokerRpc::status` is a 16-bit two's-complement negated errno and every consumer SHALL sign-extend (block-srv precedent); `policy_refresh` publishes only on a validated answer. No type change.
- `userspace/cap-broker.c` — R2 echo `target_id`/`target_gen` in the single shared reply preamble; make the two's-complement intent of the status store explicit; extend `cap_assert_shape()` with a signedness/size probe.
- `src/kernel/nexios_config.h` — R3 new `CONFIG_DAEMON_CRASH_RESTART` knob (default 0) with value check and ON-recipe note; P4 correct the stale `CONFIG_CAP_BROKER` default comment.
- `src/kernel/daemon/daemon_mgr.cpp` — R3 (knob-guarded): restart-wanted bitmask, set in `notify_death`, cleared by `terminate`/`reset_clear_daemons`/`reset_restart_count`/`capture_state`/`restore_state`/restart-OK; `pid == 0` guard in `notify_death`.
- `src/kernel/daemon/daemon_mgr.hpp` — R3 (knob-guarded): declaration of read-only `restart_wanted(uint64_t)`.
- `src/kernel/daemon/supervisor.cpp` — R3 (knob-guarded): one extra disjunct in the `pid == 0` arm of the stale predicate, in **both** copies (`service_pending`, `service_pass`).
- `docs/specs/microkernel-transition.md` — §8.7 restart table (crash-path latch, never-spawned clause, admin-stop clause, knob); §8.7 cap-broker block (status encoding, reply echo, publish gate); §13.3 `cap_broker_live` row plus the crash-restart/fault-drill legs; line 845 "planned" -> landed.
- `docs/specs/driver-pds.md` — cap-broker row: reply echo and status encoding.
- `docs/specs/privilege-audit.md` — line 105 status refresh.
- Vault mirror (`jarvis:specs/*`, `jarvis:audits/plan-515-r3.md`) and `graphify update .`.
- **Not touched (QE-owned, read-only here):** `test_cap_broker_live.cpp`, `test_cap_broker.cpp` (b3/b7), `test_registry.cpp`, `test_expected_counts.hpp`, `tools/test-policy.tsv`, `test_isolate.cpp`.

## INVARIANTS & CONCURRENCY BOUNDARIES

- **I1 OFF identity (the hard constraint).** Every kernel edit sits inside `#if CONFIG_CAP_BROKER` (R1, R2) or `#if CONFIG_DAEMON_CRASH_RESTART` (R3, default 0). No knob default changes, no new unguarded symbol, no `#ifdef CONFIG_DEBUG` control flow. Proof shape per commit `300aa5ae1`: **per-function** `objdump -d --no-show-raw-insn` diff against `5ab9a68f1` (split on `^[0-9a-f]+ <.*>:`; totals mislead), **plus** a data-side check (`nm --print-size` on catalog symbols and `objdump -s -j .rodata` unchanged — this slice adds **no** dmesg/catalog row), **plus** a defined-symbol set diff (zero new kernel symbols). Pass = zero differing functions. The PD ELF is an independent userspace artifact referenced by no OFF boot-table row: its bytes change, the kernel `.text` does not.
- **I2 wire freeze.** No op code, size or layout change: `sizeof(CapBrokerRpc) <= 48` static_assert and `cap_assert_shape()` stay. `status` is a negated errno in 16-bit two's complement; every consumer SHALL sign-extend. A reply becomes identity-bearing (`target_id`/`target_gen`) — a strict superset of today's zeroed fields.
- **I3 fill gate (R2).** The cache publishes **only** when `reply.status == 0` **and** `reply.target_id == target_id` **and** `reply.target_gen == target_gen`, with the existing epoch/sup-epoch stamping under `g_policy_fill_lock`. Any mismatch is `refresh_fail++` and return false with nothing published. FALLBACK-4 preserved exactly: a published deny is final, an unreachable broker is not an answer.
- **I4 INV-S1 single restart authority (unchanged).** The tick tail still does not call `restart_stale_daemons()` while `supervisor::owns_restart()` holds; the new bit only widens the supervisor's `stale` predicate — no new caller of `restart_index()`, no new restart driver.
- **I5 admin stop wins (R3).** `daemon::terminate()` (Admin) clears the restart-wanted bit by index **after** its funnel call. The order is load-bearing and already safe: `terminate_err` -> `publish_task_death` -> `notify_death(id)` (sets the bit, clears the entry PID) -> `terminate()` clears the bit by index; the later cleanup-time `notify_death(this->id)` (`task.cpp:3082`) cannot re-arm because no entry still carries that pid. Explicit terminate therefore stays non-restarting in both regimes (#564 precedent).
- **I6 bounded restart (no new bound).** `MAX_RESTART_COUNT` = 10 per entry plus the #573 consecutive-failure terminal latch remain the only terminal gate; the bit clears **on OK only**, so a transient failure retries inside the existing budget and a systematic failure latches `LIMIT` (log-free re-entry).
- **I7 harness isolation (R3).** `capture_state()` and `restore_state()` zero the bit (exact precedent: `g_restart_suppressed_mask` and `g_restart_fail_streak` are rewound in both), as do `reset_clear_daemons()` and `reset_restart_count()`. A snapshot round-trip can never resurrect a restart request, and `test_isolate.cpp:2129`'s `notify_death(entry.pid, true)` cannot leak a spawn across a test boundary. `reboot_from_table()` reaches `reset_clear_daemons()` (`taskdefs.cpp:769`) with `num_daemons_` cleared, so teardown cannot restart-storm.
- **I8 atomics only (§11.6).** One `uint64_t` word (the TU already asserts `MAX_DAEMONS <= 64`), touched exclusively through `__atomic_fetch_or`/`_fetch_and`/`_load_n` (relaxed). Read from tick context (`service_pending`) and written from funnel/teardown context — never plain, never a lock, never an allocation, no new lock rank.
- **I9 RT bounds.** No new IPC, no new unbounded wait, no new allocation site: the restart body is the existing `elf::load` + `add_task_err` in supervisor task context. `policy_refresh`'s bound is unchanged (one `send_sync_bounded` x `kRpcGuardTicks`) and no lock is held across it (INV-S6/INV-S8 untouched).
- **I10 no new errno/syscall.** No new syscall and no denial-table change: `-EPERM/-ENOENT/-ENOSPC/-EINVAL/-ENOSYS` are reused verbatim; the only semantic change is that `-2` now arrives as `-2`.
- **I11 cross-arch parity.** All three changes are arch-neutral C/C++ (no asm, no arch header, no MMIO): parity = three-arch build+link on every leg plus the arch-visible classes below. No single-arch exemption is claimed.
- **I12 debug/release parity of direction.** The knob is compile-time (same class as `CONFIG_CAP_BROKER`); for a given knob value the restart decision and the publish decision are identical in both builds — no debug-only control flow.

## OPTIONS

### R1 — where the sign extension lives

**R1-A (recommended): bare double-cast at the four consumer sites.**
`static_cast<int64_t>(static_cast<int16_t>(reply.status))` at `cap_broker.cpp:432/511/538/572` plus a
contract comment on the field.
- *Advantages:* exactly the idiom already shipped four times in `block_srv.cpp` — one convention, zero new symbols, four one-line diffs, no header type change, trivially OFF-identical, and greppable for the audit (`reply.status` must appear only sign-extended or inside `== 0`/`!= 0`).
- *Disadvantages:* per-site discipline; a fifth future site could regress (mitigated by the header comment plus the grep gate in the close-out evidence).
- *Audit impact:* low (idiom parity with an approved precedent, nothing to re-derive). *Test impact:* none on tests; flips the three GET-first expectations green. *Reversibility:* trivial (four line reverts, no interface change).

**R1-B: change the field type to `int16_t`** in `CapBrokerRpc` and in the PD's C struct.
- *Advantages:* structurally immune to recurrence — any read is already sign-correct.
- *Disadvantages:* changes a *wire* declaration in two languages whose only cross-check is `sizeof(...) == 48` (no signedness assert); invites "did the wire version move?" (it did not); a one-sided signed/unsigned mismatch becomes silent UB instead of a compile error.
- *Audit impact:* medium (wire-type justification plus cross-language lockstep argument). *Test impact:* none. *Reversibility:* two files, cross-language.

**R1-C: a `wire_errno()` helper** used at every site.
- *Advantages:* one named intent, one place to grep.
- *Disadvantages:* adds an idiom `block_srv` does not have — two conventions for one wire shape, and a new symbol to justify in the OFF-symbol gate.
- *Audit impact:* low-medium ("why here and not in block-srv?"). *Test impact:* none. *Reversibility:* easy.

### R2 — PD echo plus kernel publish gate

**R2-A (recommended): echo in the shared preamble plus a three-conjunct publish gate.**
The PD sets `rep.target_id = req.target_id; rep.target_gen = req.target_gen;` once in the preamble
(`cap-broker.c:69-76`); `policy_refresh` requires `status == 0` and both echo fields to match
before the fill lock.
- *Advantages:* one PD edit covers GET today and any future identity-bearing op; the kernel gate is the *authority* side, so a PD regression cannot publish a wrong word; no wire change; symmetric with the `vfs_srv` reply-identity precedent from retrieval 2.
- *Disadvantages:* BIND/LOOPBACK replies also start echoing (harmless — those requests send zeroed target fields and the kernel ignores them for those ops), which must be stated so it is not read as a behaviour change.
- *Audit impact:* low (two small edits plus a fail-closed gate). *Test impact:* b7 flips red by design; `cbl_consult_on_miss` stays green (empty store still yields exactly one failed refresh). *Reversibility:* easy, both sides independent.

**R2-B: echo only in the `CAP_OP_GET_POLICY` arm.**
- *Advantages:* smallest possible PD diff.
- *Disadvantages:* every other reply stays non-self-describing, so the next identity-bearing op needs the same edit again; the kernel gate would be generation-only (weaker).
- *Audit impact:* low. *Test impact:* same as A. *Reversibility:* easy.

**R2-C: keep the kernel lenient — publish whenever the generation echo matches, even on `status != 0`.**
- *Advantages:* none identified.
- *Disadvantages:* turns "no entry" into a valid `mask = 0` word that FALLBACK-4 makes final, corrupts deny/miss telemetry, and only an intervening SET escapes it.
- *Audit impact:* high (exactly the S2 this slice must avoid). *Rejected.*

### R3 — crash-path restart

**R3-A (recommended): knob `CONFIG_DAEMON_CRASH_RESTART`, default 0, generic per-entry latch.**
A restart-wanted bit set by `notify_death` (any death), cleared by admin `terminate()` / reset /
snapshot / restart-OK; the supervisor's `pid == 0` arm honours it when the knob is 1.
- *Advantages:* the only shape that fixes the defect **and** keeps the OFF default byte-identical; generic (no per-role special case — the direction the codebase keeps moving, "issue #194: no per-PD name ternary"); preserves #564 admin semantics by construction (`terminate()` clears the bit); bounded by the existing budget plus latch, so no new bound; gives QE clean legs (knob off = today, knob on = fixed) and a natural flip milestone alongside the ENFORCE flip.
- *Disadvantages:* one more knob to document and eventually flip; the shipped default still does not restart crashes (same as today, so no regression, but the residual is only *demonstrated* fixed on the ON legs this cycle).
- *Audit impact:* medium (a new knob needs the "why not unconditional" argument (I1) and the "why not per-role" argument — one paragraph each). *Test impact:* knob off changes nothing (the `restart_stale_daemons()`-driven tests in `test_mk_death`/`test_iocd`/`test_cleanup` call the mutator directly); knob on flips `cbl_pd_restart_fallback`'s still-dead leg red by design. *Reversibility:* high — delete one knob block, two guarded disjuncts and the guarded statics; no data structure changed.

**R3-B: no new knob — guard the same latch on `#if CONFIG_CAP_BROKER`.**
- *Advantages:* fewer moving parts for the twin builddirs; OFF identical for free.
- *Disadvantages:* hidden coupling — enabling the broker knob silently rewrites daemon restart policy for **every** daemon including non-broker roles; a textbook audit finding ("policy coupling through an unrelated knob"), and the ON leg then carries an undeclared global behaviour change.
- *Audit impact:* high-ish. *Test impact:* same as R3-A on the ON leg but for every role. *Reversibility:* high.

**R3-C: no code this cycle — document the no-restart contract, keep QE's fail-closed pin, file a follow-up issue.**
- *Advantages:* zero risk, zero OFF-identity work, smallest diff.
- *Disadvantages:* leaves an S1-shaped hole (crash => permanent FALLBACK-2 allow under ENFORCE=1) and blocks #656 on a defect rather than a policy choice; QE already declared the crash path a dev follow-up, so re-deferring burns a cycle.
- *Audit impact:* none (no code). *Test impact:* none. *Reversibility:* n/a.

### P4 — adjacent findings (doc-only, recommended)

- `policy_gate` consults regardless of `CONFIG_CAP_BROKER_ENFORCE` (only the syscall/VFS call sites are gated). **Recommendation:** correct FALLBACK-1's wording (header and §8.7) to "with `ENFORCE=0` no *production* caller reaches the consult (the syscall/VFS helpers compile it away); the gate itself remains callable and consults while the PD is live (diagnostics/tests)". Do **not** gate the gate body — it would silently flip QE's ENFORCE-leg expectations and add an ENFORCE test to a hot path for no safety gain.
- `nexios_config.h:1862-1867` claims `CONFIG_CAP_BROKER` defaults "1 on DEBUG" while line 1869 defines it `0` unconditionally. Doc-only correction (the OFF-identity baseline is "default 0/0").
- The same zero-extension shape as R1 exists in `term_srv.cpp:134`, `log_srv.cpp:134`, `wdog_mon.cpp:142` and `proc_mgr_proxy.cpp:50` (`*out_status = reply.status;` into a wider type). **Out of scope** — file one follow-up issue naming all four; do not fold it in (different subsystems, different gate sets).

## RECOMMENDATION

R1-A + R2-A + R3-A + P4 as doc-only. Ordering inside the cycle: R1 -> R2 -> R3 -> docs, so QE can
re-run the live class after R1+R2 (they are the whole 8/11 red set) while the R3 knob legs are prepared.
R1 and R2 are prerequisites for any ENFORCE evidence; R3 is the prerequisite for #656 and must be
recorded as such on both issues.

Expected flips on the QE legs (announce them in the hand-off; never absorb them): R1 flips `cap_broker`
b3 and `cap_broker_live` `cbl_set_get_roundtrip` / `cbl_clear_roundtrip` / `cbl_owner_gen_mismatch`
green; R2 flips `cap_broker` b7 **red by design** (its premise "refresh never fills" is the defect) and
makes the fill path live; R3 with the knob on flips `cbl_pd_restart_fallback`'s still-dead assertion
**red by design**.

## STEP-BY-STEP CHANGES

**R1 — wire-status sign extension (kernel, `CONFIG_CAP_BROKER`-guarded TU)**

1. `src/kernel/cap/cap_broker.hpp` — comment only on `CapBrokerRpc::status` (line 63): "negated errno in 16-bit two's complement (0 = ok). Every consumer SHALL sign-extend via `static_cast<int64_t>(static_cast<int16_t>(reply.status))` — a zero-extended read turns `-2` into `+65534` (`block_srv.cpp` precedent)." No type change, no layout change.
2. `src/kernel/cap/cap_broker.cpp` —
   - `cap_broker_bind_op` (line ~432): `*status_out = static_cast<int64_t>(static_cast<int16_t>(reply.status));`
   - `cap_broker_probe_set_policy` (line ~511): same cast on the returned status.
   - `cap_broker_probe_get_policy` (line ~538): same cast on the early `reply.status != 0` return **and** on the final return.
   - `cap_broker_probe_clear_policy` (line ~572): same cast on the returned status.
   - Leave every `reply.status == 0` / `!= 0` comparison untouched (comparisons are value-safe).
3. Grep gate (paste into the close-out evidence): `rg -n 'reply\.status' src/kernel/cap/cap_broker.cpp` — every hit is either an `== 0`/`!= 0` comparison or a `static_cast<int64_t>(static_cast<int16_t>(...))`.

**R2 — PD reply echo and kernel publish gate**

4. `userspace/cap-broker.c` — in the single shared reply preamble (after `rep.status_op = (uint16_t)req.op;`, line ~75) add `rep.target_id = req.target_id;` and `rep.target_gen = req.target_gen;` (comment: the kernel publish gate validates this echo; BIND/LOOPBACK send zeroed target fields, so their replies stay zero there). Make the two's-complement intent explicit in the three status stores: `rep.status = (uint16_t)(int16_t)cbp_set(...)` and `(uint16_t)(int16_t)cbp_clear(...)` (the GET arm already converts `got_rc`). Extend `cap_assert_shape()` with `char st[sizeof(((struct CapBrokerRpc *)0)->status) == 2 ? 1 : -1]; (void)st;`.
5. `src/kernel/cap/cap_broker.cpp` `policy_refresh` (lines ~316-319) — replace the generation-only check with the publish gate, before the fill lock: `if (reply.status != 0) { refresh_fail++; return false; }` then `if (reply.target_id != target_id || reply.target_gen != target_gen) { refresh_fail++; return false; }` (comment: FALLBACK-4 — an absent or erroneous answer is not an answer; never publish `mask = 0`). Everything after (tombstone re-check, slot select, epoch stamping, `valid = 1` release) and `refresh_ok++` stay unchanged.
6. `src/kernel/cap/cap_broker.hpp` — extend the `policy_refresh` doc comment with the gate (publishes only on `status == 0` plus a matching target echo, otherwise fails closed with no word published).

**R3 — crash-path restart (knob-gated, default 0)**

7. `src/kernel/nexios_config.h` — after the `CONFIG_SUPERVISOR` value check add `#ifndef CONFIG_DAEMON_CRASH_RESTART` / `#define CONFIG_DAEMON_CRASH_RESTART 0` / `#endif` with a doc comment: "0 = today's shipped predicate (an entry whose PID cell was cleared is restarted only when a prior restart exists, `restart_count > 0`), byte-identical; 1 = a death record arms exactly one restart attempt for that entry, bounded by `MAX_RESTART_COUNT` and the #573 failure latch, while an explicit `daemon::terminate()` (Admin) never restarts. Only meaningful with `CONFIG_SUPERVISOR=1` (with the supervisor off the legacy tick poll drives restarts and already restarts `pid == 0` entries). ON recipe: append `-DCONFIG_DAEMON_CRASH_RESTART=1` to `config_defs`." Plus the value check pair (`!= 0 && != 1` -> `#error`). In the same edit correct the stale `CONFIG_CAP_BROKER` default comment (P4).
8. `src/kernel/daemon/daemon_mgr.hpp` — inside `#if CONFIG_DAEMON_CRASH_RESTART` declare `bool restart_wanted(uint64_t index);` with a doc comment: read-only accessor, false when out of range or when the knob is off (the declaration is guarded too, so the OFF token stream is unchanged); "a death record arms exactly one restart attempt; admin terminate clears it".
9. `src/kernel/daemon/daemon_mgr.cpp` — all edits inside `#if CONFIG_DAEMON_CRASH_RESTART`:
   - new file-static `uint64_t g_restart_wanted_mask = 0;` beside `g_restart_suppressed_mask` (comment: per-entry death-to-restart latch, one word like the busy/suppressed masks, ISR-safe atomics, no lock, no allocation);
   - `notify_death`: as the **first** statement add `if (pid == 0) return;` (a zero pid is not a valid entry key — today the loop wildcard-matches the first never-started entry; with the knob on that would arm an innocent entry, and it also removes the spurious second `[DAEMON] '...' died (PID=0x0)` line that `terminate()` currently provokes after its funnel already cleared the cell);
   - in `notify_death`'s matched-index branch, after the log / `set_pid_fn(0)` / `pid = 0` block and before `return`: `__atomic_fetch_or(&g_restart_wanted_mask, 1ULL << i, __ATOMIC_RELAXED);`
   - `terminate()`: after `clear_restart_failure(i)` (line ~676) add `__atomic_fetch_and(&g_restart_wanted_mask, ~(1ULL << i), __ATOMIC_RELAXED);` (admin stop wins, I5). Do not move the clear above the funnel call;
   - `restart_index()`: on the OK path only, beside `clear_restart_failure(i)` (line ~480), `__atomic_fetch_and(&g_restart_wanted_mask, ~(1ULL << i), __ATOMIC_RELAXED);` (exactly one attempt per death; failures keep the bit so the existing budget retries, I6);
   - `reset_clear_daemons()`, `reset_restart_count()`, `capture_state()`, `restore_state()`: `__atomic_store_n(&g_restart_wanted_mask, 0ULL, __ATOMIC_RELAXED);` next to the existing `g_restart_suppressed_mask` rewind (I7 snapshot symmetry);
   - new definition `bool restart_wanted(uint64_t index)` = range check plus `__atomic_load_n(...)` mask test.
10. `src/kernel/daemon/supervisor.cpp` — in **both** stale-predicate copies (`service_pending()` ~170-183 and `service_pass()` ~280-290), extend the `pid == 0` arm to: `} else if (entry.restart_count > 0` / `#if CONFIG_DAEMON_CRASH_RESTART` / `           || daemon::restart_wanted(i)` / `#endif` / `) { stale = true; }` — one condition, no duplicated statement, knob-off token-equivalent to today. Nothing else changes: INV-S1 stays (the tick tail still has no restart call while the supervisor owns it).

**Docs**

11. `docs/specs/microkernel-transition.md` §8.7 item 3 (restart table, lines 762-786): add clauses — "Crash-path stale (`pid == 0`, a death record armed, `CONFIG_DAEMON_CRASH_RESTART=1`) -> one `restart_index()` attempt, then the existing budget/latch governs"; "Never-spawned entry (`pid == 0`, no death record) -> not stale (unchanged; the boot path owns it)"; "Admin stop (`daemon::terminate`, `DeathCause::Admin`) -> never restarts, in either regime (#564 precedent)". Record the knob, its default, and that its flip rides the ENFORCE flip milestone.
12. `docs/specs/microkernel-transition.md` §8.7 cap-broker block (lines 817-835): add the wire contract — "reply `status` is a 16-bit two's-complement negated errno, sign-extended by every consumer (`block_srv` precedent); a reply echoes `target_id`/`target_gen`; the kernel publishes a cache word only on `status == 0` plus a matching echo (FALLBACK-4: an error answer is never a word)". Amend FALLBACK-1 per P4. Add: "the policy cache is kernel `.bss` and is not snapshot-restored — a test class SHALL `policy_invalidate_all()` at entry". §13.3 row 1128: add the crash-restart and fault-drill legs. Line 845 "planned —" -> landed.
13. `docs/specs/driver-pds.md` cap-broker row (line 10): append the reply-echo and status-encoding contract. `docs/specs/privilege-audit.md:105`: "#240 PD + SDF row landed; #515 policy store + consult/enforce landed behind `CONFIG_CAP_BROKER_ENFORCE=0`; wire status + reply echo fixed; crash-path restart behind `CONFIG_DAEMON_CRASH_RESTART=0` (flip with the authorize flip); authorize flip open".
14. Mirror the doc deltas into the `jarvis` vault (frontmatter and wikilinks preserved; this plan as `audits/plan-515-r3.md`), then `graphify update .`.

**Build/verify recipes (verbatim; never reconfigure the shared gate builddirs)**

- OFF identity: `git worktree add <tmp> 5ab9a68f1` -> build both trees (debug; x86_64/aarch64/riscv64) -> per-function `.text` split-diff, `nm --print-size` plus `objdump -s -j .rodata` (catalog) unchanged, defined-symbol set unchanged. Pass = zero differing functions, zero new symbols.
- ON: `meson setup build/meson-<arch>-cbon --cross-file cross/<arch>-elf.txt -Darch=<arch> -Dconfig_defs=-DCONFIG_CAP_BROKER=1` -> `meson compile -C build/meson-<arch>-cbon` -> `python3 tools/meson/qemu_test.py --arch <arch> --build debug --class <class> --builddir build/meson-<arch>-cbon`.
- ENFORCE leg: `-Dconfig_defs="-DCONFIG_CAP_BROKER=1 -DCONFIG_CAP_BROKER_ENFORCE=1"`, run `cap_broker` only.
- Crash-restart leg: `-Dconfig_defs="-DCONFIG_CAP_BROKER=1 -DCONFIG_DAEMON_CRASH_RESTART=1"`, run `cap_broker` + `supervisor` + `servers`.
- Append one row per class run via `tools/meson/test_history.py "auto:<class>"`, twin builddirs included.

## VERIFICATION MATRIX

Legend: up = green required this cycle; flip = expected to change state; dash = not run, with the reason given.

| Leg / build | x86_64 | aarch64 | riscv64 |
|---|---|---|---|
| **OFF debug** (shared build/meson-<arch>, default 0/0) | `capability`, `cap_broker`, `servers`, `supervisor`, `storage`, `selftest` | `cap_broker`, `supervisor`, `servers` | `cap_broker`, `supervisor`, `servers` |
| **OFF byte-identity** vs `5ab9a68f1` | per-function `.text` + data + symbol set | same | same |
| **ON debug** (`-DCONFIG_CAP_BROKER=1`) | `cap_broker` (`b3` green, `b7` red-by-design), `servers`, `supervisor` | `cap_broker`, `supervisor` | `cap_broker`, `supervisor` |
| **ENFORCE** (`+ENFORCE=1`) | `cap_broker` (delegation semantics are global by design, so the class only) | dash (station-gated; QE matrix) | dash (station-gated; QE matrix) |
| **Crash-restart** (`+CONFIG_DAEMON_CRASH_RESTART=1`) | `cap_broker`, `supervisor`, `servers` | `supervisor` | `supervisor` |
| **Release build+link** | link only | link only | link only |
| **QE-owned (testbed)** | `cap_broker_live` 11 -> 13 | idem | idem |

**2x3 release note (blocked legs cited, not absorbed).** The 2x3 gate is
`bash scripts/run_all_classes.sh {x86_64,aarch64,riscv64} {debug,release}` — six legs, no arch exempt.
This cycle claims **none** of the six as release evidence:
- `{x86_64,aarch64,riscv64} x release`: every changed path is knob-dark in the shipped release default (`CONFIG_CAP_BROKER=0`, `CONFIG_DAEMON_CRASH_RESTART=0`, and `CONFIG_SUPERVISOR=0` on release), so those legs exercise no changed code path beyond link; release evidence is **not** claimed and stays with the release-version gate.
- `{x86_64} x debug`: the OFF sweep above is debug-default evidence, not a 2x3 row.
- `{aarch64,riscv64} x debug`: affected-class sweep only — a full 26-class run is out of scope for a residual slice and would still not be a 2x3 row.
- ON / ENFORCE / crash-restart legs run **debug only** (house policy: ON legs never claim release).
- Off-x86 ON legs beyond the table above are **station-gated** (QE matrix owns the KVM runs); cite them, do not absorb them.

## TEST STRATEGY

**The dev lane writes no tests** (test trees are QE-owned and read-only). Deliverable to QE = the
contract below, the four builddir recipes, and the observable seams (`cap_broker::policy_stats()`,
`policy_stats_reset()`, `policy_allows()`, `cap_broker_epoch()`, `cap_broker_alive()`,
`get_cap_broker_pid()`, `enforce_available()`, `daemon::get_entry(i)`, `supervisor::server_epoch(role)`).

Existing classes to run: OFF leg on all three arches `capability`, `cap_broker`, `servers`,
`supervisor`, `storage`, `selftest`; ON leg `cap_broker`, `servers`, `supervisor`; ENFORCE leg
`cap_broker`; crash-restart leg `cap_broker`, `supervisor`, `servers`. Rationale: `cap_broker`/
`supervisor`/`servers` are the touched surfaces, `capability` and `storage` are the delegation and
VFS neighbours the consult serves, and `selftest` is the aggregate that catches ResourceTracker drift from
any restart.

Timeouts: read `src/kernel/test/cap-testhistory.txt` and `supervisor-testhistory.txt` (prefix = class
name up to the first underscore or dash), last-elapsed x 1.5; no row -> 60 s. Append one
`test_history.py` row per class run, twin builddirs included.

New tests are QE's (stub-first per PROMPT-dev.md); the required legs and their asserts are specified in
QE HANDOFF below.

## QE HANDOFF

**Files QE owns:** `src/kernel/test/test_cap_broker_live.cpp` (11 -> 13 tests),
`src/kernel/test/test_cap_broker.cpp` (b3 expectation, b7 re-baseline), `test_registry.cpp` and
`test_expected_counts.hpp` counts, `tools/test-policy.tsv` rows if a class budget moves.

**1. Re-baselines forced by R1+R2 (announce them in the run comment; they are not regressions).**
- `cap_broker` b3 (GET-first) -> **green** (now `-2`, not `+65534`).
- `cap_broker` b7 (refresh echo-gap tripwire) -> **red by design**: its premise is the defect. Re-pin as: with a live entry (SET on self first) one `policy_gate` yields `refresh_ok == 1` and `policy_allows` true, and the second consult yields `hit == 1` with `refresh_ok` unchanged.
- `cap_broker_live` `cbl_set_get_roundtrip`, `cbl_clear_roundtrip`, `cbl_owner_gen_mismatch` -> **green**.
- `cbl_consult_on_miss` stays valid (an empty store still yields exactly one *failed* refresh) and gains a sibling assertion: after SET, one consult gives `refresh_ok == 1` and the second consult hits the cache.
- Because R2 makes the cache actually hold words and the cache is kernel `.bss` (not snapshot-restored), add `cap_broker::policy_invalidate_all(); cap_broker::policy_stats_reset();` at the **entry** of every live test body so no test inherits a neighbour's word.

**2. `crash_restart` (new; class `cap_broker_live`, after the round-trip tests, before the fault drill).**
The #515-10 evidence pattern, inverted into a positive assertion:
- capture `pid0 = get_cap_broker_pid()` and `epoch0 = cap_broker_epoch()`;
- kill **through the crash funnel**, never the admin helper: `Scheduler::terminate_err(*Scheduler::find_task(pid0), 0, ipc::DeathCause::Fault) == errors::SCHED_ERR_OK`;
- `wait_until_yielding([]{ return cap_broker::cap_broker_alive(); }, 2000)` — the 2000-tick window from the `#515-10` pattern;
- assert `get_cap_broker_pid() != 0` and `!= pid0` (new TCB), `cap_broker_epoch() == epoch0 + 1` (one restart, one bump, monotonic), store empty (`GET` -> `-2`, `CLEAR` -> `0` idempotent), probes live (`bind` -> 0, `loopback` -> 0 with echo);
- **tripwire (single restart, no storm):** a second 2000-tick window shows no further pid change and no second epoch bump, and the captured serial evidence for the window contains **exactly one** `[DAEMON] 'cap-broker' died` line (the `#515-10` single-died-line pattern, here inverted to "restarted exactly once, then stable");
- guard the body `#if CONFIG_CAP_BROKER && CONFIG_DAEMON_CRASH_RESTART` so it is a vacuous pass on OFF and on ON-without-knob legs; on the knob leg it is the conviction;
- tracker note: class-level delta 0 needs the corpse reaped before class end — the 2000-tick window plus `snapshot_restore` should cover it; if it does not, assert delta 0 at class scope and record a STATUS note (QE decision, not a dev change).

**3. `fault_drill` (new; the fail-closed pin that must survive).**
- `daemon::terminate("cap-broker")` (Admin) -> bounded wait: still dead after 2000 ticks, `probe_bind() == -38`, `enforce_available() == false`, a gated op takes FALLBACK-2 (`policy_stats().fallback` +1) with no lock held and no hang;
- then restore the PD for the rest of the class (`daemon::ensure_running("cap-broker")`) or run it last; either way the harness must end with tracker delta 0.
- **#564 reuse:** the same body with the role name swapped (`daemon::terminate("proc-mgr")`) pins "admin stop never restarts", and the `crash_restart` body with `terminate_err(..., DeathCause::Fault)` pins "crash restarts exactly once". Both read the same observables (`daemon::get_entry(i).pid`, `supervisor::server_epoch(role)`, `daemon_alive(pid)`), so #564 can copy both legs verbatim.

**4. What QE must not do:** no `#if 0`, no weakened assert to quiet a red, no knob toggling inside a test body (knob legs are separate builddirs), no edits to `cap_broker.cpp` / `cap-broker.c`.

## SIL 3 / SAFETY RISKS

- **[S1] Crash-path restart gap (R3; the reason this slice exists).** With `ENFORCE=1` a crashed broker is never replaced, so every delegation consult takes FALLBACK-2 (allow-by-default) for the rest of the boot — authority widened by availability loss — and #656's deletion of FALLBACK-2 would convert the same crash into a permanent deny-DoS. *Mitigation:* R3-A latch plus knob, I4/I5/I6 (single authority, admin stop wins, existing bound and latch), the `crash_restart`/`fault_drill` legs, and an explicit note on #656 that the R3 flip must precede the FALLBACK-2 deletion.
- **[S1] Publishing an unvalidated cache word (R2).** Echo-without-status would turn a `-ENOENT` into a final `mask = 0` deny word (FALLBACK-4) and corrupt deny/miss telemetry. *Mitigation:* the I3 three-conjunct gate plus the `cbl_consult_on_miss` sibling assertion.
- **[S1] Restart loop during teardown or snapshot (R3).** A surviving restart request could resurrect a daemon across `snapshot_restore` or during `reboot_from_table`. *Mitigation:* I7 (capture/restore/reset_clear_daemons/reset_restart_count all zero the word; `reboot_from_table` clears `num_daemons_` before the supervisor can see an entry) plus the `selftest`/`supervisor` gates.
- **[S1] Sign extension lost at a future site (R1).** *Mitigation:* header contract comment, the `rg 'reply.status'` grep gate in the close-out evidence, and the live GET-first expectations (a zero-extended `-2` is a 65534-wide mismatch, impossible to miss).
- **[S2] `notify_death(0)` wildcard (pre-existing, exposed by R3).** `terminate()` re-enters `notify_death` with an already-cleared cell, which wildcard-matches the first `pid == 0` entry (spurious `died (PID=0x0)` row and, under R3, an innocent restart request). *Mitigation:* the knob-guarded `if (pid == 0) return;` in step 9; with the knob off the old behaviour persists and is documented below (fixing it unconditionally would break the OFF `.text` identity).
- **[S2] Reply-shape widening (R2).** `target_id`/`target_gen` become non-zero on BIND/LOOPBACK replies when the request carried them, which it never does today. *Mitigation:* those requests zero the fields; the kernel's identity checks apply only in `policy_refresh`; size and layout asserts untouched.
- **[S2] Test-order coupling through the new fill path (R2).** The cache is kernel `.bss` and not snapshot-restored, so a filled word can leak between tests and flip a neighbour. *Mitigation:* QE `policy_invalidate_all()` at test entry (hand-off item 1) plus the §8.7 note.
- **[S2] Restart budget interaction (R3).** A PD that dies immediately now restarts up to `MAX_RESTART_COUNT` = 10 before the latch; the role `denied++`/`DAEMON+16` accounting and the #573 terminal latch must stay log-silent afterwards. *Mitigation:* I6 (clear on OK only, latch untouched) plus `supervisor` green on the knob leg.
- **[S3] Duplicated stale predicate.** `service_pending`/`service_pass` still carry the predicate twice; collapsing them into one helper is the right dedup but is `.text`-changing under the OFF identity rule, so it is deferred and recorded here.
- **[S3] Pre-existing zero-extension family.** `term_srv.cpp:134`, `log_srv.cpp:134`, `wdog_mon.cpp:142`, `proc_mgr_proxy.cpp:50`. Out of scope; file one follow-up issue naming all four.
- **[S3] Doc drift.** FALLBACK-1 wording versus `policy_gate`'s unconditional consult, the stale `CONFIG_CAP_BROKER` default comment, and §8.7 line 845 still calling `cap_broker_live` "planned" — all closed by steps 12-13.

## OPEN QUESTIONS

- **Q1 (blocks steps 7-10 only).** R3 knob: approve `CONFIG_DAEMON_CRASH_RESTART` (default 0, recommended — fixes the defect and keeps the OFF default byte-identical), or prefer R3-B (guard on `CONFIG_CAP_BROKER`, no new knob, hidden policy coupling), or R3-C (defer to its own issue and keep the fail-closed pin)? The coder must not choose: the answer decides `nexios_config.h`, the twin-builddir recipes and the #656 ordering note. If unanswered, implement R1+R2+P4 first — they are independent and are the bulk of the QE reds.
