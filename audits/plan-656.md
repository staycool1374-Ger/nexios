# PLAN: #656 — delete FALLBACK-2 (cap-broker kernel fallback); the consult becomes deny-closed on unreachability

Source: planner subagent (dev lane, branch `main`, tree clean), issue #656 (feature, sil3-relevant,
kernel:ipc, milestone "v0.6.1 Transition to full Microkernel").

**PRE-PLAN ONLY.** No code is written in this phase. Every step below is gated on the ENTRY GATE
(E1–E3) holding; until then this document is the artifact the plan audit reads and nothing else changes.

Verified baseline facts (read on `main`, no edits): `policy_gate()` = `src/kernel/cap/cap_broker.cpp:211-260`
with the self-skip half at `:223-227` and the unreachable fallback half at `:232-241`; the shared deny
tail at `:248-259` (delegation deny + rate-limited `DAEMON+24` + VFS advisory `return true` at `:256-258`);
`g_fallback_count` `:72`, `g_self_skip_count` `:73`, rate limiter `:76-79`, `PolicyStats`
`cap_broker.hpp:101-111`, `policy_stats()` `:262-278`, `policy_stats_reset()` `:280-289`;
`policy_refresh()` `:291-375` (single fill path, publish gate already three-conjunct, `DAEMON+22` at
`:309-313`); `enforce_available()` `:377-383`; catalog rows `dmesg_catalog.hpp:84-89` (+22/+23/+24);
`CONFIG_CAP_BROKER_ENFORCE` default **0** (`nexios_config.h:1793-1795`), `CONFIG_CAP_BROKER` default **0**
(`:1881-1889`), `CONFIG_DAEMON_CRASH_RESTART` default **0** (`:1781-1783`), validator pair `:1803-1811`
(ENFORCE requires CAP_BROKER); spec §8.7 block `docs/specs/microkernel-transition.md:827-852`, M5 row
`:1182`, `cap_broker_live` row `:1158`, §14 gate clause `:1170-1173`, M16 deletion row `:1193`; the two
production call sites are `syscall_handlers_cap.cpp:47-67` (inlined `broker_allows_self`) and
`syscall_handlers_fs.cpp:41-59` (inlined `broker_allows_vfs`). The broker PD (`userspace/cap-broker.c`)
executes only `getpid`, `ipc_send`, `ipc_recv` — no cap syscall, no file op (relevant to the self-consult
half, step 5).

## RETRIEVAL ARTIFACTS (audit check 7 — query + disposition, per this change)

- graphify `query_graph("cap broker FALLBACK-2 kernel fallback policy_gate consult deny unreachable")`
  → **USED** (568 nodes; surfaced `cap_broker.cpp`, `docs/specs/ipc.md`, `syscall_handlers_fs`,
  `vfsd_authorize()`, `nexios_config.h`, `current_task`/`find_task`). The scheduler/timer/VMM/PCI tail of
  the BFS is **IGNORED** (no behavioural surface in this deletion).
- graphify `shortest_path(cap_broker.cpp → vfsd_authorize)` → **USED**, 3 hops
  (`cap_broker.cpp --imports--> ipc.md <--imports-- syscall_handlers_fs.cpp --contains--> vfsd_authorize()`):
  confirms the VFS advisory leg is reached through the fs syscall handler only, so the deletion touches no
  VFS code (precedent: `audits/plan-515-residuals.md` retrieval row 5).
- vault `search_vault(jarvis, "FALLBACK-2 authorize flip")` → **0 matches, IGNORED**: the vault carries no
  flip record; the code and `docs/specs/microkernel-transition.md` are the sources.
- vault `search_vault(jarvis, "656")` → **USED**: `audits/plan-515-r3.md:55-56,164,177,310,324` (R3
  crash-path restart is the ordering prerequisite for #656; the S1 "crash ⇒ permanent deny-DoS" gap; Q1
  knob `CONFIG_DAEMON_CRASH_RESTART`) and the `plan-646` cross-link (crosswalk precedent, not load-bearing).
- vault `search_vault(jarvis, "cap-broker")` → **USED**: `audits/plan-191-515-supervisor-m5.md` (INV-S1
  single restart authority, INV-S6 consult off the client queue), `audits/plan-515.md` (FALLBACK-1..4
  origin, I5 self-RPC refusal), `audits/plan-515-residuals.md` (R1–R3, P4).
- In-tree prior art read directly: `audits/plan-515.md`, `audits/plan-515-residuals.md` (= vault
  `plan-515-r3.md`), `audits/report-20261202-123727-515-plan.md` (S2-1 → this issue),
  `audits/report-20261203-132752-515-plan.md`, `audits/report-20261202-130426-515-code.md` (S3: the
  VFS-allow leg fires on explicit deny too — the gate returns a bool), `audits/report-20261203-153000-515-code.md`,
  issue #656 body + its sole comment (2026-12-05T17:16:11Z, no flip decision on record), #515 thread
  (14 comments, no flip decision).
- `prompts/LEARNINGS.md` "Active cautions" → **USED** (byte-identity via per-function diff and totals
  misleading; catalog code collisions checked before picking `+N`; `JARVIS_TEST_PASS()` does not return;
  per-prefix history rows are evidence and never hand-filled; audit check 7 needs per-change artifacts).

## AFFECTED FILES

- `src/kernel/cap/cap_broker.cpp` — delete the unreachable-allow half (`:232-241`) and its `DAEMON+23`
  push site; restructure `policy_gate` so unreachability falls into the existing deny tail; rename
  `g_fallback_count` → `g_unreachable_deny_count`; rename the `PolicyStats` field; keep the self-skip
  half (re-labelled SELF-1) and the VFS advisory line untouched. `policy_refresh` / fill path: **no code
  change** (it already fails closed; the only requirement is that the unreachable check stays *before* it —
  see I4).
- `src/kernel/cap/cap_broker.hpp` — `PolicyStats.fallback` → `unreachable_deny` (same slot position);
  `policy_gate` doc comment rewritten (no fallback, deny on unreachability, SELF-1 exemption); the
  FALLBACK-1..4 block (`:169-187`) rewritten: FALLBACK-2 retired → **DENY-1** + **SELF-1**; FALLBACK-1,
  -3, -4 kept (F4 restated: "unreachability is not an answer"); the `#656` citation replaced by the
  retirement record.
- `src/kernel/log/dmesg_catalog.hpp` — delete the `DAEMON+23` row (`:86-87`, "Cap-broker: policy consult
  fallback"). `+22` and `+24` stay. `catalog_table_valid` unaffected (uniqueness/range only; no test
  asserts the DAEMON table size — grep-verified).
- `src/kernel/nexios_config.h` — **no default value change** (the flip owns E1). Comment block at
  `:1785-1795` extended with the retirement record and the restart-guarantee dependency; the
  `#if CONFIG_CAP_BROKER_ENFORCE && !CONFIG_CAP_BROKER` validator (`:1809-1811`) is the mechanical reason
  the flip must set **both** defaults to 1 (recorded in E1).
- `docs/specs/microkernel-transition.md` — §8.7 (`:827-852`): replace the FALLBACK-2 sentence with DENY-1
  + SELF-1 + the `#656` retirement record; §13.3 `cap_broker_live` row (`:1158`): swap "PD-restart
  fallback" for the unreachable-deny drill (cold + hot cache) and name the new legs; §14 M5/M16 rows
  (`:1182`/`:1193`): record the deletion against M16 and the §14 2×3 discharge (TEST STRATEGY).
- `docs/specs/privilege-audit.md` — `:105-109` status line: "FALLBACK-2 deleted (#656); consult deny-closed
  on unreachability".
- `docs/specs/driver-pds.md` — `:10` cap-broker row note: deny-closed on unreachability.
- Vault mirror (`jarvis:audits/plan-656.md`, `jarvis:specs/microkernel-transition.md`,
  `jarvis:specs/privilege-audit.md`, `jarvis:specs/driver-pds.md`) + `graphify update .`.
- **Tests — QE-owned on `testbed`; the dev lane touches no `src/kernel/test/` file.** Fallout to hand
  over: `test_cap_broker_live.cpp` (13 → 16 tests; `.fallback` reads must become `.unreachable_deny`),
  `test_cap_broker.cpp` b1/b3/b6 re-baseline (post-flip the PD is live and ENFORCE is 1 by default — they
  were pinned to the pre-PD OFF contract), `test_expected_counts.hpp` (live-class count),
  `tools/test-policy.tsv` only if a class budget moves.

## INVARIANTS & CONCURRENCY BOUNDARIES

### ENTRY GATE (blocking — steps 1–10 do not start until E1 ∧ E2 ∧ E3 hold, each recorded as a comment on #656)

- **E1 — authorize flip executed.** `CONFIG_CAP_BROKER_ENFORCE` default is `1` **and**
  `CONFIG_CAP_BROKER` default is `1` (the validator pair at `nexios_config.h:1809-1811` makes ENFORCE=1
  with CAP_BROKER=0 a compile error, so the flip necessarily sets both). Check:
  `grep -nE '^#define CONFIG_(CAP_BROKER|CAP_BROKER_ENFORCE) [01]' src/kernel/nexios_config.h` → both 1;
  `git log -1 --format='%H %s' -- src/kernel/nexios_config.h` names the flip commit, and that commit/issue
  carries the recorded 2×3 matrix evidence (6 legs, 0 failures) plus the flip decision.
  **Builddir provenance (new check, do not skip):** `meson configure build/meson-<arch> | grep config_defs`
  must show no stale `-DCONFIG_CAP_BROKER_ENFORCE=0` / `-DCONFIG_CAP_BROKER=0` override — a stale builddir
  would test pre-flip semantics and silently invalidate every gate row.
- **E2 — one full milestone elapsed after the flip.**
  `gh api "repos/staycool1374-Ger/nexios/milestones?state=closed&per_page=100" --jq '.[] | [.title,.closed_at] | @tsv'`
  → at least one milestone whose `closed_at` is strictly later than the flip milestone's `closed_at`.
  Record both titles + timestamps on #656. Spec basis: `microkernel-transition.md:1182` (M5 row) +
  `:828`/`:834`/`:842`; #656 blocks closing the flip milestone.
- **E3 — R3 crash-path restart resolved, with the guarantee named.** One of: (a)
  `CONFIG_DAEMON_CRASH_RESTART` default **1** (`nexios_config.h:1781-1783`) with the ENFORCE+knob
  `crash_restart` leg green (fault-killed broker replaced inside the 2000-tick window, exactly one restart,
  one epoch bump); or (b) the M12 full supervisor restart (§8.7 item 3, `:794-815`) is landed and its row
  records the crash path. The chosen guarantee is **O1** and must be recorded on #656 before step 1 —
  deleting FALLBACK-2 without it turns a broker crash into a permanent deny-DoS (vault
  `plan-515-r3.md:55-56`, `:310`).

### OPTION ANALYSIS — the self-consult half (`:224-227`): what does a broker self-consult return post-deletion?

Evidence that bounds the choice: (i) the gate is never consulted by the policy probes themselves
(`cap_broker_probe_set/get/clear_policy` RPC directly), so "deny would wedge the broker's own policy ops"
is **false** as stated; (ii) the broker PD (`userspace/cap-broker.c`) issues only `getpid`, `ipc_send`,
`ipc_recv` — no cap syscall and no file op, so **today** a self-deny is behaviourally inert; (iii) an entry
for the broker's own id cannot be created by the broker (a self-SET probe would RPC to its own queue and
deadlock) but *can* be created by the supervisor (`policy_admin_allowed` allows supervisor-for-any-target),
and boot-policy seeding is deferred to M12 (#515 O2).

- **SELF-A — delete the branch outright (self-consult denies).** Strictly deny-closed: `policy_gate` then
  contains no unconditional allow at all, which is the cleanest thing to defend to an auditor.
  *Advantages:* smallest contract, no exemption to explain, strongest reading of "no ambient allow".
  *Disadvantages:* the broker becomes subject to a policy it cannot seed for itself — a **latent** wedge
  that activates the moment the PD grows a delegation or VFS syscall (log-srv audit write, config read),
  and it makes the broker's own authority depend on an M12 seeding mechanism that does not exist yet.
  *Audit impact:* low on prose, medium on "how does the authority do its own I/O?" *Test impact:* live legs
  must not assume the broker can drive a gated op.
- **SELF-B — keep it, renamed SELF-1 (an authority exemption, not an availability fallback). RECOMMENDED.**
  *Advantages:* zero behavioural delta for the half that is **not** an availability fallback; the deletion
  stays scoped to the defect #656 names (allow-on-unreachability); one identity predicate
  (`broker_pid != 0 && cur->id == broker_pid`), counted separately, evaluated before the cache; the
  standard TCB self-exemption shape (same family as the existing `!cur->is_user_` bypass in
  `vfsd_authorize`).
  *Disadvantages:* `policy_gate` still contains one unconditional `return true`; it must be defended as
  "authority is exempt from its own policy", and the self-RPC-deadlock rationale must stay in the comment
  or the next reader will delete it again.
  *Audit impact:* medium (one paragraph of justification, already drafted in step 3).
  *Test impact:* none (`self_rpc_skip` stays in `PolicyStats`); leg 4 pins that no other task is
  misclassified.
- **SELF-C — move the exemption to the two call sites** (`broker_allows_self`, `broker_allows_vfs`),
  leaving `policy_gate` with no self-knowledge.
  *Advantages:* `policy_gate` becomes a pure policy function (attractive to the auditor's "no allow inside
  the gate" reading); the exemption sits next to the kernel-task bypass where such exemptions already live.
  *Disadvantages:* two copies of one predicate (drift risk), the gate is still directly callable by tests
  and diagnostics where the exemption would silently not apply, and it widens the diff into two more TUs.
  *Reversibility:* high (mechanical move of the same predicate).

**Recommendation: SELF-B.** Contingency (bounded, no new decision): if the plan audit refuses any allow
inside `policy_gate`, apply SELF-C — move the identical predicate into the two `always_inline` helpers,
leaving steps 1–10 otherwise untouched; do **not** fall back to SELF-A without an M12 seeding decision.

### DECISION — counter / log retirement vs repurpose

- `PolicyStats.fallback` **repurposed, not retired**: renamed `unreachable_deny` in the same struct slot. It
  is the only operator-visible signal for the S1 condition this issue creates (broker down ⇒ denying), so
  retiring it outright would leave a silent deny-DoS. Semantics change from "allowed anyway" to "denied
  because unreachable"; the allow meaning is gone from both the name and the counter.
- `g_fallback_count` **deleted as a symbol** (renamed to `g_unreachable_deny_count`, same position, same
  atomic discipline). No new counter and no new ResourceTracker counter.
- `DAEMON+23` WARN **retired** (row and push site). It is removed rather than re-texted because its purpose
  was "we allowed without an answer" — a category that must no longer exist; the deny outcome already has
  `DAEMON+24`, and two rate-limited codes for one event would double the log budget. The `+23` number is
  left as a documented hole (never reused).
- `policy_stats_reset()` **retained unchanged in shape**, zeroing the repurposed counter. Test-isolation
  consequence: the stats/cache are kernel `.bss` and are not snapshot-restored, so a test that forgets
  `policy_stats_reset()` at entry inherits its neighbour's count — the rename must therefore land in the same
  hunk as the reset line (I8), and QE's `cbl_pd_restart_fallback` `.fallback` read becomes a compile error
  by design (the tripwire). Deleting the field entirely would have silently removed that tripwire and the
  reset line with it.

### Invariants

- **I1 baseline & guards.** All kernel edits stay inside `#if CONFIG_CAP_BROKER` (the cap_broker TU is
  wholly guarded; the two call-site helpers are guarded by
  `#if CONFIG_CAP_BROKER && CONFIG_CAP_BROKER_ENFORCE`). Post-flip the old "OFF build is byte-identical to
  pre-#240" rule is superseded by construction: the identity reference becomes **the flip commit**, and the
  proof shape is (a) the diff touches only the listed guarded regions, (b)
  `rg -n 'fallback|FALLBACK-2' src/kernel/cap src/kernel/syscall` shows no residue, (c) three-arch build +
  link. Byte-for-byte equality with the pre-flip tree is **not** claimed and must not be asserted.
- **I2 deny is final, and unreachability is not an answer.** After the deletion the gate has exactly three
  allow sources: (i) a valid cache hit (epoch/gen-matched), (ii) a freshly filled word, (iii) the SELF-1
  authority exemption (`broker_pid != 0 && cur->id == broker_pid`) and the FALLBACK-3 VFS advisory line.
  Everything else denies. No path may return true because the broker is *absent*.
- **I3 INV-S6 / INV-S8 unchanged.** The gate stays lock-free and non-blocking on the fast path; the consult
  still runs only at the syscall face in task context with no cap/scheduler/spinlock held;
  `policy_refresh` resolves + RPCs before taking `g_policy_fill_lock` (Leaf) and never holds it across IPC.
  `Scheduler::find_task` is a lock-free id-table probe (`scheduler_id_table.cpp:36` → `id_table_find`), so
  `cap_broker_alive()` inside the gate takes no lock (pre-existing, unchanged).
- **I4 deny path stays RPC-free and allocation-free.** The unreachable short-circuit is evaluated **once,
  before** `policy_refresh`, so a dead broker costs one hash probe, no `kRpcGuardTicks` wait and no
  `DAEMON+22` storm (the surviving `+24` is 1-in-64 rate-limited). Reordering this would convert a
  deny-DoS into a stall-DoS: this is the load-bearing shape of the change.
- **I5 single evaluation (no telemetry TOCTOU).** `broker_unreachable` is computed once into a local and
  reused for both the control decision and the counter — two `cap_broker_alive()` calls could disagree
  across a concurrent restart and make the counter a lie (precedent: the `pid != 0` conjunct lesson,
  `plan-515.md` I5).
- **I6 SELF-1 is an exemption, not a fallback.** It is reached only for the single bound broker task,
  before any cache lookup, counted separately (`self_rpc_skip`), and never amortises an unreachable broker
  (the `pid != 0` conjunct is load-bearing: with the broker unbound, id 0 must take the deny path).
- **I7 counters are all-or-nothing atomics (§11.6).** `g_unreachable_deny_count` is touched only via
  `__atomic_*` (relaxed) on both sides; no plain reads, no lock, no new lock rank.
- **I8 test-isolation seam.** The policy cache and the consult counters are kernel `.bss` and are **not**
  snapshot-restored (`test_isolate.cpp` has no cap_broker hook — grep-verified).
  `policy_invalidate_all()` + `policy_stats_reset()` at test entry remain the only isolation seam; the
  field rename must keep `policy_stats_reset()` zeroing it, or the seam silently stops resetting the new
  counter.
- **I9 no new wire/syscall/errno.** `CapBrokerRpc` layout, `sizeof <= 48`, the 16-bit two's-complement
  status, the probe API and `enforce_available()` are untouched; existing error codes are reused
  (`-EPERM`, `-ENOENT`, `-ENOSPC`, `-EINVAL`, `-ENOSYS`).
- **I10 cross-arch parity.** Arch-neutral C/C++ only (no asm, no arch header, no MMIO): parity = three-arch
  build+link on every leg plus the arch-visible classes named in TEST STRATEGY. No single-arch exemption.
- **I11 debug/release parity of direction.** No `#ifdef CONFIG_DEBUG` control flow: the deny decision is
  identical in both builds (logging may differ only in volume, §6).

## STEP-BY-STEP CHANGES

1. **`src/kernel/cap/cap_broker.hpp` — `PolicyStats` (`:101-111`).** Rename the field
   `uint64_t fallback` → `uint64_t unreachable_deny` **in the same position** (no reorder of the surviving
   fields). Keep the other seven fields and `self_rpc_skip`. Update the `policy_stats_reset()` doc line
   (`:114-116`) to name the new counter.
2. **`src/kernel/cap/cap_broker.hpp` — `policy_gate` contract (`:127-136`).** Rewrite to: "three-state
   consult: hit → enforce the cached word; absent + broker live → deny for delegation bits, allow for the
   VFS bit (FALLBACK-3 advisory); **unreachable → deny** (DENY-1), counted `unreachable_deny` + rate-limited
   `DAEMON+24`; caller == bound broker → SELF-1 authority exemption, counted `self_rpc_skip`". Keep the
   task-context / no-lock / ≤ `kRpcGuardTicks` clauses verbatim. Remove every "fallback" wording.
3. **`src/kernel/cap/cap_broker.hpp` — FALLBACK block (`:169-187`).** Replace the FALLBACK-2 bullet with
   two bullets: **DENY-1** ("ENFORCE=1 and the broker unreachable — pid 0, TCB missing/TERMINATED/REAPED,
   RPC timeout or reply identity/epoch mismatch — denies; `unreachable_deny++` and rate-limited
   `DAEMON+24`. The allow this replaces was deleted by issue #656, one milestone after the flip") and
   **SELF-1** ("caller == the bound broker (`broker_pid != 0 && cur->id == broker_pid`) allows without IPC —
   the authority is exempt from its own policy and a self-RPC would deadlock on its own queue;
   `self_rpc_skip++` only"). Keep FALLBACK-1 and FALLBACK-3 text; restate FALLBACK-4 as "a valid cached word
   that denies is final, and unreachability is not an answer — neither is ever overridden".
4. **`src/kernel/cap/cap_broker.cpp` — counter rename (`:72`).** `uint64_t g_fallback_count = 0;` →
   `uint64_t g_unreachable_deny_count = 0;` (same position in the anonymous namespace). Leave
   `g_self_skip_count` (`:73`) and the rate limiter (`:76-79`) as they are.
5. **`src/kernel/cap/cap_broker.cpp` — `policy_gate` (`:211-260`) restructure, in this order:**
   (a) `consult++` and the bit-bound deny (`:213-217`) unchanged;
   (b) resolve `cur` / nullptr deny unchanged (`:218-222`);
   (c) **SELF-1** block (`:223-227`) behaviour unchanged — comment rewritten to "SELF-1 authority exemption
   (was the FALLBACK-2 self-skip): the policy authority is exempt from its own policy because a self-RPC
   would deadlock on its own queue. Exempting is the fail-safe direction; it never amortises an unreachable
   broker (pid 0 falls through)";
   (d) cache hit (`:228-231`) unchanged;
   (e) **replace** `:232-241` with one local and no allow: `const bool broker_unreachable = !cap_broker_alive();`
   then `if (!broker_unreachable && policy_refresh(target_id, target_gen)) { ... }` with the existing
   post-refresh hit block (`:242-247`) moved inside that guard unchanged;
   (f) the shared deny tail (`:248-259`): keep `miss++`, `deny++`, add
   `if (broker_unreachable) unreachable_deny++;` **before** the rate-limited `DAEMON+24` push, then the VFS
   advisory `if (bit == kCapBrokerAllowVfs) return true;` and `return false;` — both unchanged. Add the
   comment "I4: unreachable is evaluated once and short-circuits the refresh, so a dead broker costs no RPC
   and no bound".
   **Net effect:** the only behavioural delta is `return true` → `return false` for delegation bits when the
   broker is unreachable; nothing else in the function moves.
6. **`src/kernel/cap/cap_broker.cpp` — counters and the `+23` push site.** The `DAEMON+23` block disappears
   with step 5(e). `policy_stats()` (`:262-278`) and `policy_stats_reset()` (`:280-289`) read/store
   `g_unreachable_deny_count` under the renamed field. `policy_refresh` (`:291-375`) and
   `enforce_available()` (`:377-383`) are **not edited** — confirm that the only hunks in the file are the
   ones named here.
7. **`src/kernel/log/dmesg_catalog.hpp` — remove the retired row.** Delete
   `{ErrorSubsystem::DAEMON, kDmesgBase_DAEMON + 23, LogSeverity::WARN, "Cap-broker: policy consult fallback"}`
   (`:86-87`). Leave `+22` (refresh failed, fail-closed) and `+24` (consult deny/timeout). The numbering hole
   is intentional and harmless (`catalog_table_valid` checks uniqueness and the `[7000,19000)` range only);
   record it in the commit message so the next author does not reuse `+23`.
8. **`src/kernel/nexios_config.h` — comment-only.** Extend the ENFORCE block (`:1785-1795`) with:
   "FALLBACK-2 (allow-by-default when the broker was unreachable) is retired (#656): an unreachable broker
   now denies. This is safe only with a restart guarantee — `CONFIG_DAEMON_CRASH_RESTART=1` or the M12 full
   supervisor restart (§8.7 item 3)." No default edit, no new knob, no new `#error` (E3/O1 owns the choice; a
   cross-knob validator would hard-code O1 into the kernel and is deliberately not added).
9. **Grep gates for the close-out evidence** (run and paste): (i)
   `rg -n 'fallback|FALLBACK' src/kernel/cap src/kernel/syscall` → hits only inside FALLBACK-1/-3/-4 text and
   DENY-1's historical sentence; (ii) `rg -n 'DAEMON \+ 2[234]' src/kernel` → `+22` and `+24` only;
   (iii) `rg -n 'policy_gate' src/` → the definition, the header, and exactly the two call sites
   (`syscall_handlers_cap.cpp:60`, `syscall_handlers_fs.cpp:51`); (iv) `rg -n 'g_fallback_count|\.fallback' src/`
   → **zero** hits in production code.
10. **Docs + tail.** `docs/specs/microkernel-transition.md` §8.7 (`:827-852`): replace the FALLBACK-2
    sentence with DENY-1 + SELF-1 + "retired by #656 one milestone after the flip; an unreachable broker
    denies, it never allows", keep FALLBACK-1/-3/-4 and the composed-bound sentence; §13.3 (`:1158`): replace
    "PD-restart fallback" with "unreachable-deny drill (cold and hot cache)" and list the new legs of TEST
    STRATEGY; §14 (`:1182` M5 row, `:1193` M16 row): record the cap-broker FALLBACK-2 deletion and the §14
    2×3 discharge note. `docs/specs/privilege-audit.md:105-109` and `docs/specs/driver-pds.md:10` per
    AFFECTED FILES. Then mirror into the `jarvis` vault (frontmatter and `[[wikilinks]]` preserved; this plan
    as `audits/plan-656.md`) and run `graphify update .`.

**Build recipes (verbatim; the flip makes them default-configured)**
- Three-arch build+link: `tools/meson/build.sh --arch x86_64`, then `aarch64`, then `riscv64`.
- Default (post-flip) test runs:
  `python3 tools/meson/qemu_test.py --arch <arch> --build debug --class <class>`.
- Only if O1 = knob and E3(a) is not yet the default: twin builddir
  `meson setup build/meson-<arch>-cr1 --cross-file cross/<arch>-elf.txt -Darch=<arch> -Dconfig_defs=-DCONFIG_DAEMON_CRASH_RESTART=1`
  → `meson compile -C build/meson-<arch>-cr1` → `qemu_test.py ... --builddir build/meson-<arch>-cr1`.
  Never reconfigure the shared gate builddirs.
- `tools/meson/test_history.py "auto:<class>" "<row>"` after every class run (twin builddirs included).

## TEST STRATEGY

**The dev lane writes no tests** (`src/kernel/test/` is QE-owned and read-only here). Deliverable to QE =
the legs and asserts below, the builddir recipes, and the observable seams (`policy_stats()`,
`policy_stats_reset()`, `policy_invalidate_all()`, `policy_allows()`, `cap_broker_alive()`,
`get_cap_broker_pid()`, `enforce_available()`, `cap_broker_epoch()`, `daemon::get_entry(i)`,
`supervisor::server_epoch(role)`).

**New QE stubs (testbed, stub-first `JARVIS_TEST_PASS()` then asserts; class `cap_broker_live`,
13 → 16 tests, guarded so every leg is a vacuous pass where the precondition is absent):**

1. `cbl_unreachable_denies_cold` — the acceptance leg. `policy_invalidate_all(); policy_stats_reset();`
   then `daemon::terminate("cap-broker")` (Admin) or the fault funnel per the E3 guarantee, bounded
   2000-tick wait. Assert: a gated delegation op **denies**; `policy_stats().unreachable_deny` == +1 and
   `.deny` == +1; `.refresh_fail` **unchanged** (I4: no RPC attempted); no lock held, no hang; tracker
   delta 0; then restore the PD (`daemon::ensure_running`) for later tests or run this leg last.
2. `cbl_unreachable_denies_hot_cache` — pins the *documented* stale-answer window. Warm a cached allow word
   for self (SET allow → one consult → `refresh_ok == 1`), kill the broker **without** a restart, and assert
   the next consult still **allows from the cache** (the word predates the death and the epoch did not
   move); then `cap_broker_bump_epoch()` and assert the next consult **denies** with `.unreachable_deny` +1.
   This leg exists because "denies on unreachability" is only observable with a cold or epoch-bumped cache;
   without it a future editor would believe the cache is irrelevant.
3. `cbl_unreachable_no_bound` — with the broker dead, 100 consecutive consults finish far inside one tick
   budget and `.refresh_fail` stays flat; fails if the deny path starts burning `kRpcGuardTicks` (I4).
4. `cbl_self_authority` — SELF-1 pin. The harness cannot *become* the broker, so this stays a documented
   stub (`JARVIS_TEST_PASS()` plus the comment "SELF-1 is not drivable from the harness; pinned by review and
   by `self_rpc_skip` == 0 on every other leg"), and every other leg asserts `policy_stats().self_rpc_skip`
   stays 0 (no task is misclassified as the broker).
5. `cbl_vfs_advisory_dead_broker` — the FALLBACK-3 VFS leg under death: broker dead, cold cache, assert the
   VFS bit's outcome matches **O2** (advisory allow today via `cap_broker.cpp:256-258`, or deny if the owner
   flips it). The assert is written only after O2 is answered; until then the body is a stub.
6. `cbl_delegation_absent_denies` — FALLBACK-3 delegation leg re-verified unchanged: live broker, no entry
   for the target → the delegation op denies (this is what makes SET_POLICY meaningful and is the behaviour
   the deletion must not disturb in either direction).

**Existing-test fallout QE must re-baseline (announce it; these are not regressions):**
- `test_cap_broker.cpp` b1 (`!enforce_available()`), b3 and b6 (`-ENOSYS` on the probes) were pinned to the
  pre-PD / OFF contract. Post-flip the broker is live and ENFORCE is 1 by default → all three flip red by
  design and need live-PD expectations (this is the #515 ON-leg re-baseline, made unconditional by the flip).
  b2 (consult deny on an empty cache) and b4 (invalidate/epoch) stay green.
- `test_cap_broker_live.cpp` `cbl_pd_restart_fallback`: its `fallback + 1` assert becomes
  `unreachable_deny + 1`; the resulting compile failure is the intended tripwire for the rename.
- `test_expected_counts.hpp` + `test_registry.cpp`: live-class count 13 → 16.

**Classes the dev lane runs (named classes only; no `all`, no `run_all_classes.sh` in this cycle):**

| Leg | x86_64 | aarch64 | riscv64 |
|---|---|---|---|
| 3-arch build+link | ✓ | ✓ | ✓ |
| debug default (post-flip ENFORCE=1) | `capability`, `cap_broker`, `cap_broker_live`, `servers`, `supervisor`, `vfs`, `storage` | `cap_broker`, `cap_broker_live`, `servers`, `supervisor` | `cap_broker`, `cap_broker_live`, `servers`, `supervisor` |
| O1 knob twin (`-DCONFIG_DAEMON_CRASH_RESTART=1`) | `cap_broker_live`, `supervisor`, `servers` | `supervisor` | `supervisor` |

Rationale: `cap_broker` / `cap_broker_live` / `servers` / `supervisor` are the issue's own acceptance set;
`capability` is the 205-test delegation oracle the consult now gates on every path; `vfs` and `storage` are
the FALLBACK-3 VFS-advisory neighbours (with ENFORCE live, every user file op passes through
`vfsd_authorize` → the consult); `storage` also catches ResourceTracker drift across the kill drill. The
broker-killed fault drill lives **inside** `cap_broker_live` (legs 1–3), so "broker killed → denies" is one
class run, not a bespoke scenario.

**Cross-arch parity statement.** The change is arch-neutral C++ in one guarded TU plus header/catalog/docs
edits; parity is discharged by the three-arch build+link row plus `cap_broker_live` / `servers` /
`supervisor` on all three arches (exactly the trio the issue acceptance names). No arch is exempt and none
is deferred.

**Timeouts (per-prefix history; last-elapsed × 1.5, no row → 60 s, never below the policy table):**
`src/kernel/test/cap-testhistory.txt` (`cap_broker` last green 186 ms, ON-red row 500 ms at 2026-12-03
16:29:29 → ~1 s; `cap_broker_live` has **no row on `main`** → 60 s default, re-derive from the testbed file),
`supervisor-testhistory.txt` (112 ms → ~1 s), `servers-testhistory.txt` (3844 ms → ~6 s),
`capability-testhistory.txt` (14938 ms → the table row `expect_timeout` 400 / `outer_timeout` 900 already
governs, `tools/test-policy.tsv:52-53`), `storage-testhistory.txt` (last green 13289 ms; worst measured
50623 ms × 1.5 = 76 s < the 120 s default), `vfs-testhistory.txt` (last row at run time).
`tools/meson/test_history.py "auto:<class>"` after every class run, twin builddirs included.

**Spec §14 conflict, resolved explicitly.** `microkernel-transition.md:1170-1173` says "the 2×3 matrix runs
before every flip **and before every kernel deletion**", while this cycle is scoped to named classes (the
targeted-class rule, and the owner's instruction for the deletion cycle). Resolution: the deletion cycle
runs the table above and the §14 matrix obligation is discharged by the **release-version gate that follows
the merge** (`bash scripts/run_all_classes.sh {x86_64,aarch64,riscv64} {debug,release}`, 6 legs, 0 failures),
whose result is posted on #656 before the issue closes. If the plan audit instead requires the matrix to
*precede* the deletion, sequence the merge immediately before the next release gate — no code change, only
ordering (OPEN QUESTIONS O3).

## SIL 3 / SAFETY RISKS

- **[S1] Deny-DoS on broker crash (the R3 gap).** Deleting the allow converts "broker down" from ambient
  allow into permanent deny for every delegation bit. — *Mitigation:* ENTRY GATE E3 (a named restart
  guarantee: knob=1 or M12), the `crash_restart` leg still green on the O1 twin, and the guarantee recorded
  on #656 before step 1. This is the single blocking risk of the issue.
- **[S1] Stall-DoS by reordering.** If the unreachable check were removed or moved after `policy_refresh`,
  a consult against a dead broker would reach the RPC path; today's `pid == 0 || !alive` early return keeps
  it cheap, but any future weakening (retry, blocking send) turns deny-DoS into a `kRpcGuardTicks` stall per
  syscall. — *Mitigation:* I4 + leg 3 (`cbl_unreachable_no_bound`), which fails if a bound is burned.
- **[S1] SELF-1 wedge.** Deleting the self-skip outright would subject the broker to a policy it can never
  satisfy (it cannot seed an entry for itself — a self-SET probe RPCs to its own queue and deadlocks —
  and boot seeding is deferred to M12, #515 O2), a guaranteed self-deny for any future gated syscall. — *Mitigation:* SELF-1 retained as an *authority* exemption (not an availability
  fallback), counted, `pid != 0`-guarded, evaluated before the cache, documented in the header and §8.7.
  Residual: one unconditional allow for one task id — accepted, named, and bounded by the single-bound-broker
  predicate.
- **[S1] Hot-cache answer surviving broker death** (killed broker, no restart, epoch unmoved → a cached
  allow keeps deciding). Semantically it is a broker answer, not an ambient allow, but it *looks* like a
  fallback and the next auditor will read it as one. — *Mitigation:* leg 2 pins both directions (allow while
  the word is valid, deny after the epoch bump) and §8.7 states it in one sentence.
- **[S2] VFS advisory regression.** With the flip live, every user file operation passes through the
  consult, and the tail's `bit == kCapBrokerAllowVfs → return true` fires on explicit deny as well as on
  absent (§515 code-audit S3). The deletion leaves it intact by design (O2), but a mis-edit could brick all
  user I/O or silently re-open a deny path. — *Mitigation:* the line is explicitly listed as **unchanged** in
  step 5(f); `servers` (`servers_vfsd_auth`, 27 tests), `vfs` and `storage` (167) run on all three arches;
  leg 5 asserts the chosen outcome.
- **[S2] Counter-seam leak in test isolation.** Stats and cache are kernel `.bss`, not snapshot-restored; a
  renamed field whose `policy_stats_reset()` line is missed leaks a counter across the class, and testbed
  code reading `.fallback` breaks the live class. — *Mitigation:* I8 (rename in the same position, reset line
  in the same hunk), `policy_stats_reset()` at every test entry, and the deliberate compile tripwire handed
  to QE.
- **[S2] Invalid gate evidence from a stale builddir.** Post-flip an un-reconfigured
  `build/meson-<arch>` would still compile ENFORCE=0 via an old `config_defs` override, making every green
  row meaningless. — *Mitigation:* E1's `meson configure … | grep config_defs` provenance check, pasted into
  the close-out evidence.
- **[S3] Catalog numbering hole at `DAEMON+23`.** — *Mitigation:* record it in the commit message and in
  §8.7; `catalog_table_valid` is unaffected (uniqueness/range only).
- **[S3] Doc drift across five surfaces** (header F1–F4, §8.7, `privilege-audit.md:105`,
  `driver-pds.md:10`, vault mirror). — *Mitigation:* one verbatim DENY-1/SELF-1 block referenced from all of
  them; step 9's greps gate the code side and step 10 lands the prose in the same commit.

## OPEN QUESTIONS

- **O1 (BLOCKS implementation).** Which restart guarantee does the deletion rely on: (a)
  `CONFIG_DAEMON_CRASH_RESTART=1` as the shipped default (flipped with/after the authorize flip), (b) the M12
  full supervisor restart (§8.7 item 3, `:794-815`) landing first, or (c) another operator-chosen
  mechanism. This decides E3's check, whether the O1 twin row in TEST STRATEGY exists, and whether step 8's
  comment names the knob or M12. The coder must not choose.
- **O2 (BLOCKS leg 5 only).** Post-flip authority of the VFS bit with an unreachable broker: keep the
  FALLBACK-3 advisory (`return true` — the VFS authority stays vfsd, the broker may only restrict) or make
  the VFS bit deny-closed like the delegation bits. Advisory is the smaller change and keeps user I/O alive
  through a broker outage; deny-closed is the stricter reading of "consult becomes deny-closed on
  unreachability". Owner call; one `if` either way.
- **O3 (BLOCKS the close-out, not the code).** Ownership of the ENFORCE-leg matrix and of the §14 "2×3
  matrix before every kernel deletion" clause: does the dev lane post the 6-leg matrix itself, does QE own
  the off-x86 legs on the testbed station, or does the release-version gate discharge it after the merge (the
  TEST STRATEGY resolution)? This decides the evidence the issue closes on.
