# PLAN: #573 F21 residuals — Branch-B atomic-summary hand-off, release 19/23 triage, x86 bench family attribution (host-tooling cycle, zero production delta)

Worktree `/Users/arnold/jarvis`, branch `main` @ `a31dde3f8` (F21 close-out = `5c444a51f` Phase-1 kernel + `1b92b6d34` Phase-2 host tooling, both APPROVED). Read-only planning pass; this file is the only artifact.

## PROBLEM

QE's F21 round (issue #573, comment 2026-12-03T00:00:51Z, station `qe-633`, qe-batch-10) is green on every QE-new failure-budget test (`servers_daemon_restart` 16/16, `servers` 88/88 ×3 arches, `deadline` 149/149, pools1 `STATIC_POOLS_ONLY` link) but declares **NOT closeable** with three dev/harness-owned residuals. The preceding round (comment 2026-12-01T21:30:49Z) is the only place the four release reds are named — that comment is the evidence basis for residual 2 (no repo artifact carries per-class release verdicts; the per-class testhistory rows do not encode build type).

| # | Residual | Owner | Class (four-way split) | Verdict this plan must produce |
|---|---|---|---|---|
| R1 | Branch-B atomic summary — trailer spam splits the `TEST SUMMARY` block, `recover_summary_from_serial` cannot anchor | harness = dev (`tools/`); root cause = **test-only, QE-owned** (`src/lib/test.cpp`) | (b) harness/parse artifact + a test-scope root fix | Root fix spec'd for QE; defence-in-depth tolerance landed by dev |
| R2 | release 19/23 | dev (`tools/`, `scripts/`, `docs/specs`) | (b) parse artifact ×2 + (c)/(d) TIMEOUT ×2 | 2 parse reds re-verified as already cured; 2 TIMEOUTs triaged by a pre-registered decision table |
| R3 | x86 bench 36/3 — `{peer_crossing, pingpong_p99, path_trace}` systematic family | dev = attribution only; fix = QE/testbed (#653 O1) | (c) load-flake family, pre-existing (#653) | Attribution with two controls + explicit non-absorption |

Hard distinctions applied throughout: **(a)** genuine kernel defect → fix in `src/` (none indicated, see E4); **(b)** harness/parse artifact → `tools/`/`scripts/` with byte-identical guest behaviour proof; **(c)** load flake → identical-binary rerun-green conviction with load numbers, never "fixed"; **(d)** pre-existing blocked legs → #657 (off-x86 release link) and #653 (bench) cited, not absorbed.

## RETRIEVAL (audit check 7)

Graph (MCP `graphify`, project `/Users/arnold/jarvis`, 19579 nodes / 32993 edges / 1750 communities):

- `query_graph "STATIC_POOLS_ONLY alloc_user_page daemon restart failure budget"` → 102 nodes. **USED**: memory community (`alloc_user_page` `pmm.hpp:117`, `note_frozen_deny` `pmm.cpp:50`, `run_oom_handler_locked`, `is_over_budget`), daemon community (`restart_index()` `daemon_mgr.cpp:301`, `DaemonEntry`, `terminate()`), plan node `audits/plan-573.md`. **IGNORED**: `Logger::info/warn/error`, `print_dec/print_hex`, `string.hpp` leaf nodes (no decision depends on them).
- `query_graph "release gate link failure FAT32 reaping family"` → 143 nodes. **USED**: `gate.py`/`cmd_check_commit` (commit-gate precedent for gate-facing tooling changes); vfs/fat32 community only to confirm the release reds are not vfs-shaped. **IGNORED**: `DirEntry`/`add_dir_entry`/`remove_dir_entry` cluster (out of scope).
- `query_graph "bench peer_crossing pingpong p99 path_trace latency budget"` → 90 nodes. **USED**: `path_validate/path_step/path_expected` (`core/path_tracer.hpp`), `bench_mk_ipc_baseline.cpp`, scheduler/IPC community (`send_sync`, `dequeue_ready`, `note_block_transition`) — recognises the rendezvous/bound shape of the three reds. **IGNORED**: `irq_guard.hpp`, `cpu_context.hpp`, `test_sched_helpers.hpp` boilerplate.
- `shortest_path daemon_mgr.cpp → scheduler.cpp` → 2 hops, both through `scheduler.md` (doc-mediated, no direct code edge). Disposition: daemon↔scheduler coupling is documentation/contract-level, so R1's spam source had to be read from files (staleness doctrine).

Vault (`obsidian_search_vault`, vault `jarvis`):

- `STATIC_POOLS_ONLY` → `audits/attribution-573-pools1.md`, `audits/design-193-memmgr.md`. **USED** (attribution precedent: latent-bug vs hoist).
- `failure budget` → `audits/plan-573-r2.md`, `audits/report-20261202-090338-573-code.md`. **USED** (INV-573-2/2b atomicity pattern; the exact F21 kernel delta this plan must not disturb).
- `daemon restart` → `audits/plan-573-closeout.md`, `audits/plan-515-r3.md`. **USED** (close-out shape: harness-over-kernel rationale). **IGNORED**: `plan-564-stageE.md` (superseded).
- `#655` → `audits/plan-655.md`, `audits/plan-627-fix.md`. **USED** (shape-A hoist precedent + "test TUs enter the release link unconditionally").

Local context read: `prompts/PROMPT-planning.md`; `prompts/LEARNINGS.md` Active cautions (#322 stall-retry semantics — recovered only on a final PASS, matrix requires `nfail==0`; #372 per-checkout path namespacing; "release 0/0 rows are link-boot, not coverage"; "timeout tiers sized from measured walls"; "rendezvous tests must wake on message arrivals, never third-party timing"); `prompts/AGENTS.md` scope rule (test-only = `src/kernel/test/**` + `src/lib/test.hpp|test.cpp` ⇒ **dev may not edit `src/lib/test.cpp`**).

## EVIDENCE (mechanism verdict, file:line on this tree)

- **E1 — the summary is 14 separate writes.** `src/lib/test.cpp:991-1030`: `[TEST_END]` (:991-995), banner (:997-1000), then per-field `raw_write(label); write_num(n); raw_write("\n")` at :1012 (PLANNED), :1013 (EXECUTED), :1014 (TIME_ELAPSED_MS), :1018 (BOOT_TIME_MS, conditional), :1020 (PASSED), :1021 (FAILED), :1022 (closing `====`), :1029-1030 (TSC_CYCLES, deliberately after the closing bar per #359). A preempting writer can land between a label and its digits, or inside either.
- **E2 — a single `raw_write` is not byte-atomic, and locking it is forbidden.** `Logger::raw_write` → `Logger::puts` (`src/lib/logger.cpp:285-287, 69-87`) → per-arch `Serial::puts`; x86 serial is explicitly *not* locked ("concurrent CPUs can interleave bytes on the wire (cosmetic only)"; a spinlock there would wedge panic/ISR paths — `src/kernel/arch/x86_64/serial.cpp:56-64`, issue #386 item 2). Consequence: the root fix removes label/field/digit splits and shrinks the window ~14×, but byte-level interleave stays theoretically possible ⇒ harness recovery must remain as defence in depth.
- **E3 — expect matches the block contiguously.** `tools/run-test.exp:50` requires banner + six fields back-to-back with `[\r\n]+` separators; any foreign line inside the block turns a green guest run into `RESULT: QEMU_EXIT`, which is a stall signature (`tools/test-policy.tsv:18`) and burns the identical-binary retry (`:17`).
- **E4 — F21's kernel delta cannot perturb default/release timing.** All 14 deny legs sit inside `#if CONFIG_STATIC_POOLS_ONLY` (`src/kernel/memory/pmm.cpp:505, 740, 784, 824, 866, 895, 933, 969, 1010, 1295, 1336, 1372, 1413, 1450`); `note_frozen_deny` is defined only under the same guard (:49-50); `g_pmm_frozen` is otherwise read only by `freeze_pools` (:560) and the accessor (:676), documented as also gating handover accounting (:90-93). The TCB pin is a namespace-scope `static_assert` (`task/task.hpp:1595-1599`). ⇒ **zero codegen delta in debug/release non-pools1 builds**; bench and release reds cannot be F21-caused at the instruction level.
- **E5 — R1 tolerance covers prefix + whole-line cases only.** `tools/meson/qemu_test.py:648-716`: `_SUMMARY_LINE = r"^\s*(PLANNED|EXECUTED|TIME_ELAPSED_MS|PASSED|FAILED):[^\d\n]*(\d+)\s*$"` — a digit-free *prefix* is tolerated, but the line must **end** at the digits; anchor is the last `PLANNED:` (:682); the region must satisfy `PLANNED==EXECUTED`, `PASSED+FAILED==EXECUTED`, `FAILED==0` for PASS (:702-706) and a coherent triple for FAIL (:707-713). Not tolerated today: a digit-free *suffix* after the count (`  PASSED:          12[DAEMON] 'vfsd' restart denied`), a split label (`PA[DAEMON]SSED:`), or digits pushed to the next line. Wiring: recovery only when the expect verdict is neither PASS nor FAIL (:489-495).
- **E6 — the matrix runner's parse gap was already patched, so 2 of the 4 release reds are probably stale.** `scripts/run_all_classes.sh:178-180` greps `^\s*(PASSED|FAILED|TIME_ELAPSED_MS):`; :210-212 clear any non-numeric field; :213-229 fall back to the harness `RESULT: PASS (N tests` / `RESULT: FAIL (planned=…)` line; :231-254 classify abnormal terminations; :264-279 require `nfail==0 && rc==0`. That fallback landed in `1b92b6d34`, **after** QE's 12-01 report — so `core_task`/`smp` ("integer-parse of spam, `[DAEMON]` in FAILED field", comment 12) must be re-measured, not assumed red.
- **E7 — the release leg is exactly 23 classes on x86_64.** `scripts/run_all_classes.sh:43` lists 26; `tools/test-policy.tsv:47-48,63` scope `ahci_live`, `iommu_live`, `proc_elf` to `debug` ⇒ 23 run. All four QE-named reds fall inside that 23: `core_task`, `smp` (parse) and `core_tracing`, `smp_multicpu` (TIMEOUT, 240-266 s ≈ the `heavy` group's 250 s `expect_timeout`, `tools/test-policy.tsv:37-38`).
- **E8 — release link is NOT the current blocker.** #655 (x86_64 release, `sdf_*` undefined) was fixed by the shape-A hoist in `src/kernel/task/boot_sdf.cpp` (code APPROVED, `audits/report-20261203-101500-655-code.md`); #643 was closed by QE test-side PD-present gating with the release link proven on station. The remaining link class is **#657** — aa64/rv64 release `register_supervisor_tests` registry-vs-TU skew (`src/kernel/test/test_supervisor.cpp:207`, `src/kernel/test/test_registry.cpp:254,475`) — open, pre-existing, **cited not absorbed**, and it blocks the off-x86 release legs, not the x86 leg.
- **E9 — the bench family is pre-existing and already triaged on #653.** #653 comment 2026-12-02T15:14:35Z records the same shifting sets (`peer_crossing`, `pingpong_p99`, `path_trace`, plus `hop_latency`/`depth_sweep` variants) on re-bench and re-bench2 with the falsifier never firing; comment 2026-12-03T07:19:56Z records the owner decision **O1 "vendor the park"** and authorises QE to implement H1 (`bench_numeric_gate`, hypervisor-present discriminant, six frozen call sites) + H2 (tick-budgeted rendezvous waits) on testbed. Kernel change is "NOT VIABLE (no convicted excess)"; dev half (taxonomy) landed `9e85d93df`. Dev-side flake evidence: `src/kernel/test/bench-testhistory.txt:29-33` — 2026-12-02 38/1 → 39/0 → 39/0; 2026-12-03 38/1 → 39/0 (identical-binary rerun green); off-x86 bench 39/39 both arches (QE 12-03 comment).

## OPTIONS

### R1 — Branch-B verdict splits

**O1-A (RECOMMENDED) — QE-owned atomic single-write summary + dev harness suffix tolerance.**
Dev extends `_SUMMARY_LINE` to tolerate a digit-free *suffix* after the count; dev writes the stub-request spec for `print_report` to render the whole block into one stack buffer and emit one `raw_write`; QE implements it on testbed.
*Advantages:* kills the split at the source (no label/field/digit split), collapses the 14× window (E2), keeps every consumer contract (byte-identical text ⇒ `run-test.exp:50` unchanged), zero kernel TU, no lock, no IRQ-off, all three arches by construction.
*Disadvantages:* two-lane turn-around (dev spec → QE edit → QE rerun); the dev half alone cannot close the residual; byte-level interleave remains theoretically possible (E2).
*Audit impact:* dev patch is `tools/` only (host, function-level fixtures); the test-scope edit happens on testbed where the QE lane owns it; the dev diff still takes the full audit because `qemu_test.py` is gate-facing.
*Test impact:* `test_verdict_parser.py` grows cases; no class count, registry, or expected-counts change.
*Reversibility:* fully reversible (single-file python revert); the QE half reverts independently.

**O1-B — dev-only deeper recovery (adopt digits from the following line, reconstruct split labels).**
*Advantages:* one lane; might green the legs without QE.
*Disadvantages:* **unsound** — "the next bare number belongs to this key" is a guess; a split label can be "repaired" into either key; WARN lines become counts. Fabricating counts into a PASS gate is exactly what the current docstring forbids (`qemu_test.py:661-675`).
*Audit impact:* would be rejected (no-fabrication invariant broken). *Test impact:* fixtures would encode guesses. *Reversibility:* reversible, cycle wasted.
**Rejected.**

**O1-C — silence the spam from the kernel during the summary (test-active suppression hook in `daemon_mgr`/`supervisor`).**
*Advantages:* removes the competing writer.
*Disadvantages:* adds a production-config path whose only consumer is a harness cosmetic (S2); shadows the F21 failure budget that #573 already landed; needs full kernel audit + 3-arch proof for a host-side problem.
*Audit impact:* near-certain S2 finding (test hook in a production TU). *Reversibility:* reversible but locked into a release gate first.
**Rejected.**

**O1-D — no change; accept red legs.** Zero risk, but #573 cannot close and the gate keeps lying on genuinely green guest runs. **Rejected.**

### R2 — release 19/23

**O2-A (RECOMMENDED) — Phase-0 re-measure the x86_64 release leg on the current tree, classify each of the four with a pre-registered table, fix only what the table convicts.**
*Advantages:* respects the "first-ever release-gate data" status of QE comment 12; the parse half is plausibly already cured by E6 (re-measuring saves a pointless code change); the TIMEOUT half gets a written verdict (load vs undersized window vs release-only hang); off-x86 stays cited to #657.
*Disadvantages:* ≈4 release builds + boots (worst case ~4 × 250 s); outcome data-dependent, hence a decision table instead of one path.
*Audit impact:* any code change is confined to `tools/meson/qemu_test.py` and (contingency) a 5-10 line `run_all_classes.sh` precedence reorder, plus a docs note.
*Test impact:* four candidate classes × up to 3 attempts; no new tests unless the parse contingency is taken (then a host fixture).
*Reversibility:* high — each class verdict is independent.

**O2-B — raise the `heavy` `expect_timeout` pre-emptively (250 → 400 s).** One line, but it **violates the sizing rule** ("re-add per-class rows ONLY from measured wall-clock SECONDS", `tools/test-policy.tsv:65-77`) and would mask a genuine release-only hang into a later 400 s timeout. **Rejected.**

**O2-C — declare the release leg out of #573 scope.** Honest about ownership (E4) but QE's close gate includes it; a blanket exclusion is the "absorb" pattern AGENTS.md forbids. **Rejected** as a blanket move; **accepted per-class** — that is what the O2-A table does for #657/#653-shaped reds.

### R3 — x86 bench family

**O3-A (RECOMMENDED) — attribution only: two controls, no dev code, cite #653 O1.**
Control 1: identical-binary rerun of `bench` on the dev station (expect 39/39, matching `bench-testhistory.txt:33`). Control 2: the same class on the pre-F21 tree (`5c444a51f^`) — same three names red there too ⇒ F21 exonerated empirically as well as statically (E4).
*Advantages:* honours "never absorb a flake as a fix"; two boots; yields the conviction QE asked for (load-flake vs real regression vs bound drift) without touching a testbed file; the fix path is already QE-owned under #653 O1.
*Disadvantages:* #573's close comment must carry a cross-issue dependency; reds persist until QE's H1/H2 land.
*Audit impact:* none (no dev diff; the deliverable is a recorded verdict). *Test impact:* `bench` × 2 (current tree, pre-F21 control) + the already-recorded off-x86 parity control. *Reversibility:* n/a.

**O3-B — kernel-side perf/pacing change to make the bounds pass.** #653 already concluded "no convicted excess"; any change is an unproven guess on an RT-adjacent path (S1-shaped). **Rejected.**

**O3-C — loosen the three bounds (testbed).** Not dev-owned (test sanctity) and it hides a real cost-regression class; #653's owner-chosen O1 park is the shape instead. **Rejected.**

## RECOMMENDATION

**Shape A / A / A.** R1 = O1-A (dev harness tolerance now + QE atomic-summary spec; #573 stays open until QE's rerun). R2 = O2-A (re-measure, then apply the decision table; no pre-emptive policy bump; #657 cited). R3 = O3-A (attribution with two controls; zero dev code; fix owned by #653 O1). Net dev diff: `tools/meson/qemu_test.py`, `tools/meson/tests/test_verdict_parser.py`, one docs note, plus a *contingency* `scripts/run_all_classes.sh` hunk that only materialises if Phase 0 finds a parse red. **Zero production TU ⇒ no new syscall, no errno, no logger format, no scheduler/memory concurrency surface.**

## AFFECTED FILES

- `tools/meson/qemu_test.py` — `_SUMMARY_LINE` + `recover_summary_from_serial` (:648-716): tolerate a digit-free suffix after the count; docstring gains the explicit contract ("prefix digit-free, suffix digit-free, digits never split") and the E2 note that the root fix is QE's single write. Wiring at :489-495 untouched.
- `tools/meson/tests/test_verdict_parser.py` — four new recovery fixtures (suffix-tolerated PASS; digit-free suffix on a failing block stays FAIL; digit-bearing suffix abstains — existing case preserved; split label abstains, documenting the QE boundary). Host tooling test, dev-owned (`tests/meson.build:37-53`).
- `scripts/run_all_classes.sh` — **contingency only** (Phase-0 matrix-parse row): probe the harness `RESULT:` line before the guest `PASSED:`/`FAILED:` greps (:178-180 vs :213-229). Status precedence and `nfail==0 && rc==0` (:264-279) unchanged.
- `docs/specs/microkernel-transition.md` — §F21 row + §7.2 status: "verdict path hardened (fragment-tolerant recovery); root fix = QE atomic single-write summary, tracked", with report anchors. No SHALL-text edit.
- `docs/specs/configuration.md` — §2.3 pools1 note: post-freeze denial spam can no longer corrupt the verdict; guest text unchanged. Prose only.
- `audits/plan-573-residuals.md` — this plan (artifact, not code).
- **Not touched:** every `src/kernel/test/**` file, `test_expected_counts.hpp`, `tools/test-policy.tsv` (no pre-emptive bump), `initrd` config, **`src/lib/test.cpp`/`test.hpp` (test-only scope ⇒ QE-owned, dev read-only)**, and every F21 production surface (`nexios_config.h`, `mempool.*`, `task.hpp/.cpp`, `pmm.cpp/.hpp`, `boot_sdf.*`, `daemon_mgr.*`, `supervisor.cpp`) — verified only.

## INVARIANTS & CONCURRENCY BOUNDARIES

- **INV-573R-1 — no fabrication.** A recovered verdict still requires all four integers, one value per key, `EXECUTED > 0`; PASS additionally requires `PLANNED == EXECUTED`, `PASSED + FAILED == EXECUTED`, `FAILED == 0`; FAIL requires the coherent triple, else abstain (`None`). The new suffix tolerance must never accept a line whose suffix contains a digit.
- **INV-573R-2 — no masking.** Recovery runs only when the expect verdict starts with neither `RESULT: PASS` nor `RESULT: FAIL` (:489-490). A genuine FAIL is never re-examined; `STALL-RECOVERED` still attaches only to a final PASS (#322).
- **INV-573R-3 — single read, single-boot scope.** Exactly one read of `paths["serial"]` per attempt, after `proc.wait()`/`monitor.join()`, before the retry decision; `OSError`/missing file ⇒ silent no-op. Never read the per-class `<cls>.log` (it accumulates attempts).
- **INV-573R-4 — gate contract unchanged.** `classify_verdict` stays the single source of truth for history rows and rc; row format, trimming and the `rc==0 && nfail==0` rule untouched. The contingency reorder changes *precedence*, never *acceptability*: a log with a panic/stall/expected-panic signature still cannot take the OK arm.
- **INV-573R-5 — byte-identical guest behaviour.** The dev diff contains no `src/` file; proof = `git diff --name-only main` ⊆ {`tools/**`, `scripts/**`, `docs/**`, `audits/**`}. The QE half must reproduce the block byte-for-byte so `run-test.exp:50` needs no edit.
- **INV-573R-6 — no new lock, no IRQ-off window.** `print_report` stays lock-free and allocation-free (stack buffer only); the serial path is deliberately unlocked (#386 item 2, `x86_64/serial.cpp:56-64`) and a ~250-byte UART write under `IrqGuard` would be a tens-of-ms IRQ-off window on an RT path — forbidden.
- **INV-573R-7 — no RT-path formatting drift.** `%s`-style `raw_write` concatenation only; no `%llu`, no new `dmesg` row id, no `errno`, no syscall.
- **INV-573R-8 — tracker neutrality.** No `ResourceTracker` counter change; verdict-path work runs host-side, and the QE half allocates nothing ⇒ `test_isolate` deltas stay zero.
- **INV-573R-9 — cross-arch parity.** All dev files are arch-neutral host tooling; the QE half compiles for all three arches by construction (no `CONFIG_ARCH_*` in the block). Off-x86 release *link* remains blocked by #657 — quoted, not absorbed.

## STEP-BY-STEP CHANGES

1. **Phase 0 — release red re-measurement (evidence only, no edits).** For each of `core_task`, `smp`, `core_tracing`, `smp_multicpu`: `python3 tools/meson/qemu_test.py --arch x86_64 --build release --class <c>` (history append left on), quiet host, `uptime` before/after. Record verdict line, `[HOST] STALL-*` marker, `RESULT: QEMU_EXIT` vs `TIMEOUT`, whether recovery fired (`[HOST] verdict recovered from serial summary`), and the guest `S:`-line count in `serial.log`. Classify with this table, first matching row wins:
   | Observation | Class | Action |
   |---|---|---|
   | PASS on attempt 1, no recovery | (b) already cured by `1b92b6d34` | record "cured", no code |
   | PASS only after `[serial-recovered]` | (b) still split, tolerance insufficient | step 3 (+ paste the exact split shape in the issue) |
   | red with intact guest counts but a polluted matrix row (`STATUS: NO_SUMMARY` on a log whose summary exists) | (b) matrix parse | step 5 (contingency) |
   | `TIMEOUT` with **zero** `S:` lines over 3 identical-binary attempts | (d)/(a) stall, not a load flake | record per class, cite/file an issue, **no** code or policy change under #573 |
   | `TIMEOUT` with `S:` lines flowing and wall ≈ `expect_timeout` | (c) undersized window / station throughput | step 4 (needs authorisation) |
2. **Phase 0b — bench attribution.** `bench` on `main` (expect 39/39; 2/3 identical-binary otherwise) and on the pre-F21 control `5c444a51f^` — same arch/build/station. Record both counts and the failing names. Same three names on both trees ⇒ F21 exonerated empirically (E4 argues it statically). **No bench code or bound change either way.**
3. **`tools/meson/qemu_test.py` — suffix tolerance.** Pattern becomes `^\s*(PLANNED|EXECUTED|TIME_ELAPSED_MS|PASSED|FAILED):[^\d\n]*(\d+)[^\d\n]*$` (same key group, same `setdefault`/`len(seen)!=1` contradiction rule). Extend the docstring: (i) a digit-free suffix is tolerated because the trailing `"\n"` is a separate write (`src/lib/test.cpp:1012-1021`); (ii) a digit-bearing suffix or a split label still abstains; (iii) the root fix is QE's atomic single-write block. Do **not** touch :489-495, `classify_verdict`, or the `[serial-recovered]` marker string.
4. **Policy authorisation gate (only on the "S-lines flowing" row).** Ask for owner go-ahead **before** editing `tools/test-policy.tsv`; if granted, add a per-class row from a measured wall (cite serial/verdict timestamps + load average in the issue), never a blanket group bump.
5. **`scripts/run_all_classes.sh` — precedence reorder (contingency, matrix-parse row only).** Move the harness-`RESULT:`-line probe (:213-229) **before** the three guest-field probes (:178-180), keeping numeric clearing (:210-212) as the fallback instead of the primary; preserve the exact guard set (expected-panic/empty, `STALL-UNRECOVERED`, panic, `RESULT: TIMEOUT`) and the final `nfail==0 && rc==0` rule. Verify with `bash -n` plus a replay of a synthetic log fixture (guest split + clean host `RESULT:` line); if the auditor wants a durable fixture, extract field resolution into `tools/meson/summary_fields.py` with a host test — take that only on request, to keep this cycle's diff minimal.
6. **QE stub request (paste the spec into the #573 comment — do NOT edit the file).** `src/lib/test.cpp:print_report`: add a bounds-checked append helper over a `char buf[384]` stack buffer (banner 4 lines + 5-6 field lines + TSC line; worst case ≈ 270 B; no dynamic allocation), render **exactly** today's bytes — leading `"\n"`, the two 30-char `=` bars, `" TEST SUMMARY"`, the two-space paddings and existing column widths of PLANNED/EXECUTED/TIME_ELAPSED_MS/PASSED/FAILED, the conditional BOOT_TIME_MS line, the closing bar, and TSC_CYCLES **after** it (#359) — then one `Logger::raw_write(buf)`. `write_num` is used only through the append helper so digits never reach the UART separately. Constraints to state: no lock, no `IrqGuard`, no dynamic allocation, no dmesg/klog change, no expectation change in `tools/run-test.exp:50` (byte-identical text), all three arches, counts/registry untouched. Acceptance: one pools1 `memory_static_pools` and one release `selftest` whose `TEST SUMMARY` block is contiguous in `serial.log` with **zero** `[serial-recovered]` markers.
7. **Docs.** `docs/specs/microkernel-transition.md`: §7.2 sentence + §15 F21 row → "harness verdict path hardened; root fix = atomic single-write summary (test scope, QE-owned), tracked on #573". `docs/specs/configuration.md` §2.3: the pools1 leg no longer requires a contiguous block to be judged. No normative/SHALL edits, no spec numbers changed.
8. **Issue hygiene.** Comment on #573: the Phase-0 table (4 release classes × observation × verdict; bench current-tree vs pre-F21 control), the retrieval artifacts, the QE stub text, and the explicit statements that R2's off-x86 half is #657-blocked and R3's fix is owned by #653 O1. **Do not close #573** — closure needs QE counts.
9. **Gates before hand-off (dev):** `bash -n scripts/run_all_classes.sh` (if touched); `meson test --suite host` (8 host tests incl. the grown `test_verdict_parser` + `style`); `python3 tools/meson/tests/test_verdict_parser.py <builddir> x86_64` standalone; `make check-style` Errors 0; the class set in TEST STRATEGY; one history row per class run.
10. **Code audit.** `git diff main -- tools/meson/qemu_test.py tools/meson/tests/test_verdict_parser.py scripts/run_all_classes.sh docs/specs/microkernel-transition.md docs/specs/configuration.md ':!audits/pending_patch.diff' > audits/pending_patch.diff`; apply any `audits/rejected_patch.diff` verbatim on REJECT; re-audit until APPROVED; post report path + DECISION on #573.
11. **QE hand-off (close gate).** On the tree containing both halves (dev harness + QE atomic summary), QE re-runs: the **full 2×3 matrix** (`bash scripts/run_all_classes.sh {x86_64,aarch64,riscv64} {debug,release}`; off-x86 release still #657-blocked ⇒ report the link failure as cited-pre-existing, not a #573 red), the **off-x86 pools1 legs** (`memory_static_pools` 9/9, `memory_pmm` 23/8 by-design), and **`servers_daemon_restart` counts per arch** (16/16). Close `state_reason: completed` only on those counts.

## TEST STRATEGY

- **New host tests (`test_verdict_parser.py`, dev-owned, stub-first):** (1) `recover digit-free suffix after count parses` — `  FAILED:          0  daemon_mgr: 'vfsd' restart denied` → PASS `[serial-recovered]`; (2) `recover digit-free suffix on a failing block stays FAIL` — `PASSED: 21 <spam>` + `FAILED: 1` → `RESULT: FAIL (planned=22 executed=22 failed=1)`; (3) `recover digit-bearing suffix abstains` — `  FAILED:          0 7` → `None` (the existing case must stay green, unchanged); (4) `recover split label abstains` — `  PA[DAEMON]SSED:          22` → `None`, documenting the QE hand-off boundary. All 29 existing cases stay byte-identical (10 `classify_verdict` + 19 recovery).
- **Release leg (x86_64, the R2 evidence):** `core_task`, `smp`, `core_tracing`, `smp_multicpu` — one run each, stall retry/max-attempts from policy (`tools/test-policy.tsv:17-18`); 3 identical-binary attempts before any TIMEOUT may be called real.
- **Debug control leg (no-regression):** the same four classes on `--build debug` — those are the shapes being touched; debug must stay green.
- **F21 surface re-proof (kernel untouched ⇒ regression control):** `memory_static_pools` (default 7/7 + pools1 9/9), `memory_pmm` (31/31 default, pools1 23/8 by-design), `memory_mempool` 9/9, `core_memory` 158/158, `servers_daemon_restart` 16/16 on x86_64.
- **Bench attribution:** `bench` on `main` and on `5c444a51f^` (identical build/arch/station), plus the off-x86 `bench` 39/39 parity control already recorded by QE. The output is a *record*, not a code change.
- **2×3 release note:** the release-version gate is the 6-leg matrix (`scripts/run_all_classes.sh {x86_64,aarch64,riscv64} {debug,release}`), QE-owned. Dev proves only the x86_64 legs + host suite; off-x86 release stays #657-blocked and must be reported as such. No release-version claim from a single leg.
- **History rows:** mandatory per class run via the default append (`tools/meson/test_history.py`), one row per invocation, `STATUS: STALL|NO_SUMMARY|TIMEOUT` appended on abnormal ends.

## SIL 3 / SAFETY RISKS

- [S2] **Suffix tolerance adopts a number that belongs to something else** (`PASSED: 0 42`), turning a red leg green — mitigation: the suffix must be wholly digit-free (`[^\d\n]*$`), the four-integer + three-relation gate still applies, a digit-bearing suffix is an explicit abstain fixture, and the matrix still requires `rc==0 && nfail==0`.
- [S2] **The matrix precedence reorder (contingency step 5) accepts a harness line from a run that actually failed** — mitigation: the `RESULT:` probe reads the same string `qemu_test.py` printed from `classify_verdict` (single source of truth), stays gated by the unchanged panic/stall/expected-panic guards, and only ever *replaces* guest-field greps — never the status precedence or the final `nfail==0` rule. If the auditor prefers, take the extract-to-`summary_fields.py` variant so the logic is unit-tested.
- [S2] **#573 closed on unclassified release reds** (the real process hazard) — mitigation: step 1's decision table forbids a code change for the zero-`S:`-line stall class (cite a follow-up issue instead), and step 8 blocks closure until QE's matrix counts exist.
- [S2] **QE atomic-summary implementation drifts from byte-identity**, silently breaking the expect regex or the TSC-after-`====` contract (#359) — mitigation: the stub request names the exact byte layout and the acceptance ("contiguous block, zero `[serial-recovered]` markers"); an expectation/banner reordering would surface as a `NO_SUMMARY` red on the first pools1 leg, not a silent PASS.
- [S2] **Deferred root fix** — dev's tolerance alone greens only *some* split shapes, inviting "close now, atomic summary later" — mitigation: the documented close gate is QE's counts with the atomic summary in the tree, and split-label/split-digit shapes are permanently abstaining.
- [S3] **Bench reds absorbed as "load"** — mitigation: two controls (identical-binary + pre-F21 tree) and an explicit no-code verdict; the fix remains #653 O1 (testbed).
- [S3] **Timeout padding hides a genuine release hang** — mitigation: policy edits require measured walls with `S:`-line evidence and owner authorisation (step 4); never for a zero-`S:`-line stall.
- [S3] **Whole-block single write still not byte-atomic** (E2) — mitigation: keep the recovery path as defence in depth; no serial lock (#386 item 2), no `IrqGuard`.
- [S3] **Graph staleness** — the graph reported stale line numbers in this area before (`audits/plan-655.md` preamble); every citation above was re-read from files, not from the graph.

## S1/S2 PRE-VERDICT GUESS

**No S1 expected.** The cycle touches no production TU, no syscall/errno, no logger format, no lock, no IRQ-off window, no allocator, no scheduler path; INV-573R-5 makes that machine-checkable. **S2 expected: 3-4**, all gate-facing-tooling shape (recovery fabrication risk; matrix precedence; closing on unclassified release reds; QE byte-identity drift). The bench leg is expected **S3 by construction** (the controls exist so a flake cannot be absorbed). Predicted outcome: APPROVED with S3-only findings **if** the Phase-0 table is pasted in the issue and the new fixtures land; the likely first-iteration finding is a missing durable fixture for the `run_all_classes.sh` reorder — pre-empt by taking the `summary_fields.py` variant if that contingency triggers.

## OPEN QUESTIONS

- **Close criteria (blocks steps 8/11, not the code):** does the owner accept "QE implements the atomic summary this cycle; if not, #573 stays OPEN with the stub tracked as its own issue"? The plan assumes yes.
- **Policy authorisation (blocks step 4 only on the "S-lines flowing" row):** who authorises a measured `tools/test-policy.tsv` row for a release-only wall — owner, or QE with dev review? Without it, a healthy-but-slow release class stays red by policy, which the close gate cannot accept.
