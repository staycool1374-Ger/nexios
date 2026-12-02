# PLAN: F11 (#564) proc-mgr PD — remaining dev delta: fault-drill/loopback surface + docs truth (Stage E)

**State found in tree (verified by grep/read this session — not assumed).** Branch `main`, tip recorded by the work-begun comment `7b78385fa`. Stages A–D of #564 have **landed**:

- PD + kernel contract: `userspace/proc-mgr.c`, `userspace/proc-mgr-parity.c` (globbed into the ISO by `packaging/meson.build:86-106`, no build-file edit needed); `src/kernel/proc/{proc_svc.cpp,proc_svc.hpp,proc_mgr_proxy.cpp,proc_mgr_proxy.hpp,proc_wire.hpp,proc_errors.hpp,proc_tcb_caps.cpp,proc_tcb_caps.hpp,proc_fork_carve.cpp,proc_fork_carve.hpp}`.
- **Dispatch MOVE done**: `syscall_handlers_process.cpp:50-72` (fork/waitpid/exec/kill/signal) and `syscall_handlers_misc.cpp:86` (getpid) delegate to `proc::ProcSvc`; the proc-mgr verdict leg is `#if CONFIG_PROC_MGR` inside `proc_svc.cpp` (`ask_proc_verdict` → `proc_mgr_verdict`), mechanism (clone/ELF load/waitpid/terminate/trap-frame) stays in caller context.
- **Flip done (debug only)**: `nexios_config.h:1887-1891` `CONFIG_PROC_MGR` = 1 on `CONFIG_DEBUG` / 0 release; `1706-1712` `CONFIG_PROC_MGR_CARVE_FORK` = 1 debug / 0 release; cross-knob `#error` at `1894-1895`.
- **SDF row + restart + epoch done**: `taskdefs.cpp:319-340` (`pd_restart_proc_mgr` = `sdf_rebind` **then** `proc_mgr_on_restart` → pid cell + epoch bump), row `taskdefs.cpp:501-504` (`"proc-mgr"`, prio 4, SS(1,10,0), `ServerMode::SPORADIC`); restart class Restartable + failsafe bit + zero-cap structural rule in `boot_sdf.cpp:820-822, 853, 570-573, 1122`.
- **Hold funnel done**: `scheduler_terminate.cpp:88` (INV-PROC-5, release by (pid, generation) at the M1 funnel); `proc_svc.cpp` self-call guard (INV-PROC-14) and terminate-self (INV-PROC-15) present.
- **Syscalls 103/104 landed** (T-1 rows `microkernel-transition.md:196-197`); parity oracle `tools/proc-mgr-parity.sh` exists.

**Proven open delta (three items, all dev-lane):**

1. **No fault-drill surface for the proc-mgr PD.** Six neighbour PDs each ship `CONFIG_<X>_FAULT_INJECT` + a `*fault` shell command (`shell.cpp:371-397` registrations; bodies `2578-2654`; knobs `nexios_config.h:664,699,737,840,1846,1933,1939`). `grep FAULT_INJECT src/` has **no `PROC_MGR` hit** and `grep register_command` has **no `procfault`**. Consequence: the §12 "fault-injection parity / restart-in-flight" gate step for F11 is not executable as a drill, while the debug knob was already flipped.
2. **No operator-visible loopback surface.** `proc_mgr_probe_bind`/`proc_mgr_probe_loopback` (`proc_mgr_proxy.cpp:118-139`) have **zero production callers** (`grep` over `src/` + `tools/` finds only their decls/defs), unlike the term/log probes that are wired to `termprobe`/`logprobe` (`shell.cpp:386-391`). An unwired probe is unexercised code and reads as dead code (§5.3 discipline).
3. **Docs are stale against the tree (T5 never landed).** `microkernel-transition.md:852-862` still asserts "until the QE parity class is green the shipped default stays 0 … dispatch through `ProcSvc` with the verdict leg compiled in but the knob OFF" — false since the debug flip; T-1 rows `134-138/145-146` carry a bare "MOVE → proc-mgr" with no knob annotation (contrast the timer-srv annotation at row `96`); §15 `1163` still "in-progress (Stage C landed …)"; Appendix A has **no Stage D row**; §8.8.5 has no fault-drill entry and no coverage-ledger owner.

**Explicitly NOT in this delta** (evidence): `#627` aarch64 `fork_marker_smoke` 37/1 is **open** (severity:S2, kernel:arch; bisect at 2026-11-26 exonerated the carve path — clone/verdict+EL0-fault path — and ownership was handed to that lane); the C1 matrix / C2 class evidence / C4 coverage ledger are **QE** (`grep` shows no in-tree class named `proc_mgr_*`; the §8.8.5 names exist only in spec/plan text); the release flip is an owner decision (deferred).

## RETRIEVAL (audit check-7 — queries + dispositions)

- graphify `query_graph` "proc-mgr PD fault drill shell command daemon terminate restart epoch supervisor" (BFS d=2, 367 nodes) — USED: `Shell`, `daemon_mgr.cpp`, `epoch()`, `supervisor.cpp`, `procfs.cpp`, `nexios_config.h`, `find_task` — confirms the shell↔daemon↔epoch communities that the drill command joins. IGNORED: PCI/VFS/virtio/riscv timer breadth.
- graphify `query_graph` "proc_mgr_proxy proc_mgr_probe_bind proc_mgr_probe_loopback proc_mgr_on_restart sdf_rebind PROC_MGR fault inject knob" (BFS d=2, 46 nodes) — USED: `proc_mgr_call` (L181), `proc_mgr_verdict` (L73), `proc_mgr_holder`, `proc_mgr_alive`, `proc_mgr_epoch`, `probe_op` (L27), `ProcMgrRpc` (`proc_wire.hpp:53`), `sdf_compose`/`sdf_role_bounds`/`sdf_check_bounds`/`mint_one` (`boot_sdf.cpp`), `PdRole`. Establishes the exact probe/call seam the shell commands must call and that the drill joins an existing terminate funnel. IGNORED: `_exit()`/picolibc noise; the `fault-probe.c` node is the **memory-isolation** probe ELF (`test_memory_isolation.cpp:39`), not a PD drill — rejected as a false lead.
- obsidian `obsidian_search_vault` (vault `jarvis`) "proc-mgr F11 564 fault drill rest" + "microkernel transition fault-injection parity gate" → **0 matches** (vault holds audit mirrors only). DISPOSITION: no vault-normative text exists for this delta; the normative source is in-repo `docs/specs/microkernel-transition.md` §8.8/§12/§15, read in full for the affected rows.
- Priors read as current truth: `audits/plan-564.md` (Stage A rev 3), `audits/plan-564-stageB.md`, `audits/plan-564-stageC.md`, `audits/plan-564-stageD.md` (flip plan), `audits/plan-564-tails.md` (C1–C5 close criteria; T5 = docs flip, C4 = coverage ledger), `audits/design-review-564-stageC-r2.md`, `audits/report-2026-11-28T20-58-38Z-564-code-r2.md`. LEARNINGS "Active cautions" scanned for proc-mgr/carve/shell: nothing contradicts this plan.

## AFFECTED FILES

- `src/kernel/nexios_config.h` — S1/S2: new `CONFIG_PROC_MGR_FAULT_INJECT` (default 0) in the proc-mgr knob cluster + a 0/1 validator in the proc-mgr validator group + a `requires CONFIG_PROC_MGR=1` validator **after** `CONFIG_PROC_MGR` is defined (placement is load-bearing, see S2 rationale).
- `src/services/shell.hpp` — S3: two declarations, knob-guarded, identical guard shape to the six existing `*fault` decls (`126-160`).
- `src/services/shell.cpp` — S4 include, S5 two registrations, S6 two bodies + one named probe-payload constant.
- `docs/specs/microkernel-transition.md` — S7: §8.8.1 State, §8.8.2 invariants note, §8.8.5 verification/drill/ledger, T-1 rows 20-24 + 31-32, §15 F11 row, Appendix A Stage D row.
- `audits/plan-564-stageE.md` — this plan (self-contained; no external session id is normative). **Note:** `audits/plan-564.md` is the immutable Stage A rev-3 plan cited by `audits/design-review-564-r1/r2.md`; it is intentionally not overwritten (stage-specific naming is the precedent for B/C/D).

## INVARIANTS & CONCURRENCY BOUNDARIES

- **INV-PROC-1..15 unchanged.** No change to `proc_svc.cpp`, `proc_mgr_proxy.cpp`, `proc_tcb_caps.cpp`, `proc_fork_carve.cpp`, dispatch tables, SDF compose, or the death funnel. The delta adds a diagnostic shell entry point over the **existing** terminate funnel and the **existing** probe seams.
- **No new lock, no new IRQ-off window, no new reschedule.** `cmd_procfault` calls `daemon::terminate(const char*)` (`daemon_mgr.hpp:137`) exactly as `timerfault`/`vfsfault`/`blockfault` do; `cmd_procprobe` calls the bounded probe (`probe_op` → `send_sync_bounded_err`, INV-PROC-2, `CONFIG_PROC_MGR_RPC_TIMEOUT_TICKS=5000`). Neither takes `scheduler_lock_`, neither allocates, neither runs in ISR context (shell loop = task context, prio 10).
- **§12.1/§12.2 respected by construction.** No code is added on any reaped/terminated path; the drill only enters the funnel that already warns/filters `REAPED`+`TERMINATED` and already releases holds by (pid, generation) (`scheduler_terminate.cpp:88`). A stale in-flight reply after the drill is refused by the identity + `epoch` check in `proc_mgr_call` (`proc_mgr_proxy.cpp:217`) — the drill deliberately exercises that path.
- **Fail-closed, never panic.** `pid == 0` ⇒ printed message + return; probe non-zero ⇒ printed `rc=-ENOSYS`/`rc=-1` + return. No `ENSURE` on any reachable condition (§5.1 deciding rule).
- **OFF/ON neutrality (justified knob).** `CONFIG_PROC_MGR_FAULT_INJECT` defaults to **0**, mirrors six existing `*_FAULT_INJECT` knobs (the audited precedent), and is compile-time only (`#if`, no runtime `if`). With 0 — and on release, where `CONFIG_PROC_MGR` is 0 and the validator forbids FAULT_INJECT=1 — *both* new commands, the registration lines and the bodies are preprocessed out; `shell.cpp` gains only an `#include` of a declaration-only header. Claim is **behaviour-identical release**, not byte-identical binaries (added lines shift line metadata).
- **Cross-arch parity.** `shell.cpp`/`shell.hpp`/`nexios_config.h` are shared, arch-neutral TUs; the gate is 3-arch build/link in both builds plus the knob-combo matrix (S8).
- **Docs ordering.** S7 records only what is already true in the tree (flip landed, close blocked); no doc row may claim a matrix that has not run.
- **Test sanctity.** No `src/kernel/test/**`, `test_expected_counts.hpp`, initrd test-config or `tools/test-policy.tsv` edit from this lane.

## STEP-BY-STEP CHANGES

**S1 — knob (nexios_config.h).** Insert immediately after the `CONFIG_PROC_MGR_MAX_HELD_TCB_CAPS` block (ends line `1695`), before the CARVE_FORK block at `1697`:
```
/// Proc-mgr fault-injection surface (issue #564, F11 gate discipline).
/// 1 = compile the diagnostic `procfault` shell command (terminate the
/// proc-mgr PD so the supervisor restart + hold-funnel release can be
/// demonstrated). Diagnostic only; never shipped. Default: 0.
#ifndef CONFIG_PROC_MGR_FAULT_INJECT
#define CONFIG_PROC_MGR_FAULT_INJECT 0
#endif
```

**S2 — validators (nexios_config.h), two placements.**
(a) In the proc-mgr validator group, directly after `#error "CONFIG_PROC_MGR_CARVE_FORK must be 0 or 1 (default 0)"` (line `1795`): `#if CONFIG_PROC_MGR_FAULT_INJECT != 0 && CONFIG_PROC_MGR_FAULT_INJECT != 1` → `#error "CONFIG_PROC_MGR_FAULT_INJECT must be 0 or 1 (default 0)"`.
(b) The cross-knob check goes **after** the `CONFIG_PROC_MGR` definition block (`1887-1892`), next to the existing `#if CONFIG_PROC_MGR_CARVE_FORK && !CONFIG_PROC_MGR` (`1894-1895`): `#if CONFIG_PROC_MGR_FAULT_INJECT && !CONFIG_PROC_MGR` → `#error "CONFIG_PROC_MGR_FAULT_INJECT requires CONFIG_PROC_MGR=1"`.
**Rationale (do not "tidy" this into the group at 1784):** `CONFIG_PROC_MGR` is defined at `1887`, *after* the validator group; putting the cross-knob test at 1795 makes `!CONFIG_PROC_MGR` evaluate as `!0` ⇒ spurious `#error` on every `FAULT_INJECT=1` build. This mirrors why CARVE_FORK's cross-knob test sits at 1894.

**S3 — declarations (shell.hpp).** After the `cmd_logfault` block (closes line `145`), before the `driverfault` block at `146`:
`#if CONFIG_PROC_MGR` + `/// @brief Probe proc-mgr PD liveness (issue #564 parity/fault harness).` + `static void cmd_procprobe(int argc, const char** argv);` + `#endif`, then `#if CONFIG_PROC_MGR_FAULT_INJECT && CONFIG_PROC_MGR` + `/// @brief Diagnostic: terminate proc-mgr PD (issue #564 fault drill).` + `static void cmd_procfault(int argc, const char** argv);` + `#endif`.

**S4 — include (shell.cpp).** After `#include <kernel/daemon/daemon_mgr.hpp>` (line `73`) add `#include <kernel/proc/proc_mgr_proxy.hpp>`. Unconditional: the header's body is declaration-only outside `#if CONFIG_PROC_MGR` (verified `proc_mgr_proxy.hpp:43-99`), matching the existing unconditional `vfs_srv.hpp`/`block_srv.hpp` includes at `69-70`.

**S5 — registrations (shell.cpp).** After the `blockfault` registration block (closes `385`):
`#if CONFIG_PROC_MGR` → `register_command("procprobe", "Probe proc-mgr PD (BIND+LOOPBACK)", cmd_procprobe);` → `#endif`, then `#if CONFIG_PROC_MGR_FAULT_INJECT && CONFIG_PROC_MGR` → `register_command("procfault", "Terminate proc-mgr PD (fault drill)", cmd_procfault);` → `#endif`. Align columns to the surrounding registrations (`cmd_timerfault` shape).

**S6 — bodies (shell.cpp).** Add `static constexpr uint64_t PROC_PROBE_PAYLOAD = 0x50524F43ULL; // 'PROC'` in the file-scope anonymous namespace beside the `COLOR_*` block (`78-89`); it removes the magic number (§10.5) and names the echo value the oracle matches.
Then, after the `cmd_logprobe` body block:
```cpp
#if CONFIG_PROC_MGR
void Shell::cmd_procprobe(int, const char**) {
    const int64_t bind_rc =
        kernel::proc::proc_mgr_proxy::proc_mgr_probe_bind();
    if (bind_rc != 0) {
        Terminal::write("S PM op=bind rc=-ENOSYS\n");
        return;
    }
    uint64_t echo = 0;
    const int64_t loop_rc =
        kernel::proc::proc_mgr_proxy::proc_mgr_probe_loopback(
            PROC_PROBE_PAYLOAD, &echo);
    Terminal::write("S PM op=bind rc=0\n");
    if (loop_rc != 0 || echo != PROC_PROBE_PAYLOAD) {
        Terminal::write("S PM op=loopback rc=-1\n");
        return;
    }
    Terminal::write("S PM op=loopback rc=0\n");
}
#endif
```
```cpp
#if CONFIG_PROC_MGR_FAULT_INJECT && CONFIG_PROC_MGR
void Shell::cmd_procfault(int, const char**) {
    const uint64_t pid =
        kernel::proc::proc_mgr_proxy::get_proc_mgr_pid();
    if (pid == 0) {
        Terminal::write("procfault: proc-mgr not running\n");
        return;
    }
    kernel::daemon::terminate("proc-mgr");
    Terminal::write("S PM fault kill issued\n");
}
#endif
```
The serial markers must stay single-line and stable (`S PM op=…`, `S PM fault kill issued`) — `tools/proc-mgr-parity.sh` and the QE class parse them; the pre-existing `S PROCMGR seq=` line contract is untouched.

**S7 — docs (microkernel-transition.md), six edits.**
1. `§8.8.1 State` (`852-862`): replace the "shipped default stays 0 / until the QE parity class is green" sentences with the shipped truth: PD exists (`userspace/proc-mgr.c`, SS(1,10,0)); **debug** `CONFIG_PROC_MGR=1` and `CONFIG_PROC_MGR_CARVE_FORK=1`, **release 0/0** (flip committed with the Stage D work; release flip is an open owner decision, §12 one-milestone kernel-fallback rule); 20–24 + 31–32 handlers delegate to `ProcSvc` unconditionally with the verdict leg under the knob and the mechanism in caller context; Stage C carve fork landed.
2. `§8.8.2 Invariants` (`863-871`): append one sentence — the diagnostic surface is `CONFIG_PROC_MGR_FAULT_INJECT` (`procfault`, compiled out by default, requires the master knob) plus the `procprobe` BIND/LOOPBACK seam; neither carries authority (`procfault` enters the existing terminate funnel; the probes are deny-only, no state mutation beyond the PD's own echo).
3. `§8.8.5 Verification` (`886-896`): add the drill leg — `procfault` ⇒ death record, supervisor restart (`pd_restart_proc_mgr`: `sdf_rebind` then pid cell + epoch bump), holds released for dead children only, typed `PROC_ERR_NO_SERVER`/`PEER_DIED` to in-flight callers (never a hang), ResourceTracker delta 0; add the loopback leg (`procprobe` rc 0 + matching echo, oracle-checked); state that the C4 coverage ledger maps each §8.8.5 name to a passing class or a filed coverage issue (owner: QE) and that zero `proc_mgr_*` classes exist in-tree at this revision.
4. `Table T-1` rows 20–24 (`134-138`) and 31–32 (`145-146`): keep the MOVE disposition, append the GATED annotation in the "Today" column in the style of row `96` — kernel mechanism live; proc-mgr verdict under `CONFIG_PROC_MGR` (debug 1 / release 0); retirement gated on the release flip.
5. `§15` row F11 (`1163`): replace "in-progress (Stage C landed: …)" with "landed, Stages A–D; debug knobs 1/1, release 0/0; fault-drill + loopback surface in `shell.cpp`; close pending #627 (aarch64 leg) + QE C1/C2/C4".
6. `Appendix A` — append **one Stage D row after the Stage C row (`1207`)**, content: self-call guard INV-PROC-14 (`SELF_REFUSED`), terminate-self INV-PROC-15, `tools/proc-mgr-parity.sh` oracle, debug knob flip, and the PCID live-CR3 tag fix that unblocked `proc_elf`. Source the commit hashes at implementation time from `git log --format='%h %s' -- src/kernel/nexios_config.h src/kernel/proc/ src/kernel/syscall/syscall_handlers_process.cpp`; **record only hashes observed in that command — never a hash from plan text**. Do not rewrite the Stage B/C history rows.

**S8 — verification (see TEST STRATEGY for the exact commands/timeouts).** Build matrix: 3 arches × {debug, release} at shipped defaults; knob combos on x86_64 debug: `OFF/OFF` (fallback identity), `ON/ON` (shipped debug), `OFF,FAULT_INJECT=1` must fail the new `#error`, `ON/ON,FAULT_INJECT=1` must build and expose the command. `python3 tools/validate_style.py --quiet` ⇒ Errors 0. Manual drill on the FAULT_INJECT=1 build, capture serial + dmesg.

**S9 — evidence + close-out rows (issue comments only, no repo file).** Post: the S8 gate numbers, style Errors 0, the SIL 3 audit report path + `DECISION: APPROVED`, the drill transcript excerpt (`S PM op=bind rc=0` / `S PM op=loopback rc=0` / `S PM fault kill issued` / restart + epoch rows), and a **Waiting-QE** table with the four remaining close legs and their owners: C1 matrix 6 legs (QE, blocked by #627 aa64), C2 class evidence (QE), C4 coverage ledger (QE), release flip (owner decision, not #564). Do **not** close #564 in this cycle.

## TEST STRATEGY

- **New tests: none from this lane** (test files are read-only; QE owns `testbed`). Contract sketch for QE, stub-first, following the §8.8.5 ON-world rules (never poll `state == BLOCKED`; publish via `wait_point_reached()`/`g_reached_wait`; `Scheduler::SwSlots::need_resched()` before `hlt`; surface `TASK + 21` in FAIL messages):
  - `proc_mgr_loopback` (class `servers` or a new `proc_mgr` class): `proc_mgr_probe_bind() == 0` and `proc_mgr_probe_loopback(PROC_PROBE_PAYLOAD, &echo) == 0 && echo == payload`; PD absent ⇒ `-ENOSYS`, never a hang.
  - `proc_mgr_crash_restart` (class `servers`): `daemon::terminate("proc-mgr")` from kernel context (no shell needed) ⇒ death record latched, supervisor restart, `pd_restart_proc_mgr` (`sdf_rebind` then pid+epoch), epoch strictly monotonic, in-flight caller gets typed refusal, holds drained for dead children only, ResourceTracker delta 0.
  - `proc_mgr_fault_drill` (class `servers`, optional): asserts the same three serial markers as S6 plus restart-count and epoch deltas — the automated twin of the manual drill.
  - Already-specified, still unledgered: `proc_mgr_parity` (oracle `tools/proc-mgr-parity.sh`), `pid_reuse_safe`/`pid_reuse_safe_carved`, `proc_mgr_stop_authority`, `proc_mgr_hold_full`, `proc_mgr_death_visible` (reuses `mk_death_visible_bounded`), `carve_fork_parity`, `carve_fork_rollback`, `carve_activation_guard`, `carve_foreign_frame_map`, `carve_tcb_storage`.
- **Existing classes to run after S1–S7** (timeout = last per-prefix history row × 1.5; one history row per invocation; TIMEOUT/STALL never recorded as PASS):
  - x86_64 debug: `servers` (daemon restart + death funnel blast radius), `process_lifecycle` (fork/waitpid/exec/kill dispatch), `core_sched`, `selftest` (CI gate), `proc_elf` if time permits (largest blast radius on the ON path).
  - x86_64 release: `selftest` (87-subset) — proves the new code is absent, not merely inert.
  - aarch64 debug + riscv64 debug: `servers`, `process_lifecycle` per `tools/test-policy.tsv` scoping; `arch_aarch64` is **not** a gate for this plan (its known-red is #627).
- **Manual drill (human/operator leg, transcript captured into the S9 comment):** boot the FAULT_INJECT=1 debug ISO with `--class none`, run `procprobe`, then `procfault`, then `tasks`/`dmesg`.
- **Gates:** 3-arch build/link × both builds; knob-combo matrix incl. the two `#error` legs; `validate_style.py` Errors 0; SIL 3 code audit APPROVED (production files touched); `graphify update .` after the commit.

## SIL 3 / SAFETY RISKS

- [S1] The debug master knob was flipped **before** a fault-drill surface existed, so the restart-in-flight / fault-injection parity gate (§12 (e)) is not demonstrable today, while release is still 0/0 — an asymmetric-evidence configuration hazard. Mitigation: S1–S6 make the missing gate step executable; S7 records the actual flip order honestly; S9 keeps the close blocked until the QE legs land.
- [S1] A `procfault` reachable from a shipped build would let any shell user kill the process-policy PD (availability attack). Mitigation: default 0, compile-time `#if`, plus the `requires CONFIG_PROC_MGR=1` validator; release builds `CONFIG_PROC_MGR=0` ⇒ the command is absent from the release image. Verified, not assumed: S8 asserts `help` on the release build does not list `procfault` and the release `selftest` leg passes.
- [S2] Mis-placing the cross-knob validator before `CONFIG_PROC_MGR` is defined silently inverts it (`!0` ⇒ spurious `#error` on every FAULT_INJECT=1 build), or worse, is "fixed" by relaxing the guard and shipping an ungated drill. Mitigation: S2 pins the placement and states the reason; S8 builds the `OFF,FAULT_INJECT=1` leg to prove the `#error` fires.
- [S2] `cmd_procprobe` issues a bounded RPC from the shell (prio 10) to a PD at prio 4 with SS background 0; under load the 5000-tick bound can expire, which looks like a PD fault and can mislead an operator into killing a healthy PD. Mitigation: the command prints the typed `rc` only, never retries, never panics; S7 documents "run at idle" and the `TASK + 21` row as the deny/failure signature.
- [S2] The `procfault` drill kills a PD that holds CREATOR TCB caps for live children; if the funnel release (INV-PROC-5) were broken the drill would leak authority silently. Mitigation: the drill is precisely the evidence for that path — S8/S9 require the hold-drain assertion and ResourceTracker delta 0 in the transcript, and the QE contract mandates the same in `proc_mgr_crash_restart`.
- [S3] Serial markers are a parsing contract (`S PM op=…`); a reformat silently breaks the oracle and the QE class. Mitigation: single-line, stable, listed verbatim in S6; the oracle ignores unknown `S PM` suffixes.
- [S3] Docs flipping beyond the landed state would create a false close. Mitigation: S7 text list is closed and each item is anchored to an existing tree fact; no matrix claim.

## OPEN QUESTIONS

- Q1 (blocks S1–S6 scope): is the fault-drill surface part of #564's done-criteria, or is `daemon::terminate` reachable directly from QE kernel tests enough (making this delta docs-only)? Plan default: **include it** — it is the only way the §12 fault-injection/restart-in-flight gate step becomes demonstrable, and it mirrors six audited PDs. If the owner answers "no", S1–S6 drop and only S7+S9 remain.
- Q2 (does not block; owner decision): release flip of `CONFIG_PROC_MGR`/`CONFIG_PROC_MGR_CARVE_FORK` to 1/1 — deferred out of this plan (needs its own plan + 2×3 matrix + owner sign-off, §12 one-milestone fallback rule).
- Q3 (does not block this delta, blocks close): #627 (aarch64 `fork_marker_smoke`, open S2) stays with its owning lane; #564 cannot close until the aarch64 C1 leg and the QE C2/C4 legs are green.
