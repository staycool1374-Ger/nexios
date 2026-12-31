# PLAN AUDIT — issue #811 WP2 Stage B+C (plan r2, re-audit)

- **Artifact audited:** `audits/plan-811-wp2-stage-bc.md` (300 lines, r2 rewrite, header: `BLOCKED ON OWNER DECISION (Q-4, Q-5)`)
- **Base tree:** `2f81d3b2d` (branch `main`), read-only (no source/test touched)
- **Prior report:** `audits/report-20261231T160246Z-plan-811-wp2-stage-bc.md` (REJECTED); `audits/rejected_plan.diff` was applied verbatim (r2 header confirms; the F-1…F-17 items are present in `REVISION LOG`)
- **Correction diff (if rejecting):** `audits/rejected_plan_r2.diff` (`git apply --check` OK; applies to `audits/plan-811-wp2-stage-bc.md`, 17 hunks)
- **Auditor lane:** plan audit only; no code written, no build/test run (bash read-only inspection + MCP retrieval)

## DECISION: REJECTED

The r2 revision fixes **every non-owner defect except three specific, verifiable ones**
(one S1 safety defect in the death-donation hook gating, one release-profile gate break
in the new knob's row/schedule, one factual API error) plus one non-reproducible
retrieval disposition. The Q-4/Q-5 owner blocks themselves are **confirmed genuine**:
no production code may be written until both are answered. Once the four items below
(covered by `audits/rejected_plan_r2.diff`) are fixed, the plan is expected to land
as `APPROVED (BLOCKED ON OWNER DECISION Q-4, Q-5)`.

---

## FINDINGS

### D-1 (S1, blocking — death donation is skipped on the shipped watchdog/deferred-kill path)

Plan lines 18, 153 (INV-811-2(b)), 187 (step 15), 248: the single hook inside
`latch_task_death` is gated on the `note_death_cause` CAS winner:
`if (first_writer) mem_mgr_return::donate_on_death(dead);`, and INV-811-2(b) claims
"**Exactly-once:** the hook runs only when the `note_death_cause` CAS (`:162`) reports `true`".
That gate is **wrong on current source**: `note_death_cause` is written *before* latch on
the watchdog/deferred-kill death path, so inside `latch_task_death` the CAS **loses**
(`expected=0` already replaced) and `first_writer == false` → `donate_on_death` is never
called → every grant held by a watchdog/deadline-killed client leaks (PMM/cap delta ≠ 0),
breaking design §8.3 gate 6 (`ResourceTracker` delta 0 across kill) and the plan's own
`mm_usermgr_death_reclaim` leg.

Exact current-source evidence:
- `src/kernel/task/scheduler_watchdog.cpp:346` — `Scheduler::note_death_cause(task, kernel::ipc::DeathCause::Kill); Scheduler::defer_kill(&task, kernel::ipc::DeathCause::Kill);` (deadline action 3)
- `src/kernel/task/scheduler_watchdog.cpp:515` — `Scheduler::note_death_cause(task, kernel::ipc::DeathCause::Watchdog); Scheduler::defer_kill(&task, kernel::ipc::DeathCause::Watchdog);`
- `src/kernel/task/scheduler_lifecycle.cpp:1207` (AP-live retained: `note_death_cause` again) and `:1227-1228` (`note_death_cause(*task, cause); publish_task_death(*task, cause);` → `publish_task_death` → `latch_task_death` → `note_death_cause` at `scheduler_terminate.cpp:162` loses the CAS)
- `src/kernel/nexios_config.h:1447-1449` — `CONFIG_WATCHDOG_ACTION` default **3** (KILL, "fail-closed"), so this path is live in the default build.
- `src/kernel/task/scheduler_terminate.cpp:130-136` comments confirm the cause is recorded first-writer-wins and the deferred scan publishes with the true cause.

Also: the proposed test leg `mm_usermgr_death_split_path` (plan line 234) only says "a split
removal path (latch then deliver) donates exactly once" — that passes on a direct
`latch_task_death` site (where latch is the first `note_death_cause` caller) and will
**not** catch the hole above. It must include a pre-recorded-cause path.

Required correction (in `audits/rejected_plan_r2.diff`):
- `mem_mgr_return::donate_on_death(dead)` **self-claims** the donation per TCB generation
  (first-caller-wins atomic claim on a per-TCB claim cell, inside the same leaf window);
  step 15 calls it **unconditionally** from `latch_task_death`'s existing `arch::IrqGuard`
  window (after `DeathNotify::latch_death` at `scheduler_terminate.cpp:164`);
  `note_death_cause` may still return `bool` as a diagnostic but is **not** the gate.
- INV-811-2(b), the revision-log item 6, step 15, the scheduler_terminate row/description
  and the risk register item at line 248 are reworded accordingly; `mm_usermgr_death_split_path`
  must cover at least one pre-recorded-cause path. Delta cap (12) unchanged.

### D-2 (S2, blocking — the new master switch's release-profile row is invalid and lands too late)

(a) **Row schedule breaks `make check-config` for B1..C1.** Plan step 1 (line 169) adds
`CONFIG_MEM_MGR_APPS` in B1 with the words "master switch" in the header comment (required
so the profile gate discovers it), but the release-profile row is only added in step 30
(C2, line 209). Verified: `tools/check-config.py` `main()` calls `validate_release_profile`
unconditionally (tools/check-config.py ~line 698), and `validate_release_profile` reports
`ERROR: release profile coverage: <knob> missing from manifest (master-switch label in
header)` for every discovered master switch with no row (`tools/check-config.py:598-608`,
`discover_master_switches` :479-494; `MASTER_LABEL_RE` = `master switch|externalization
master`). So every B1..C1 increment would be red on the mandated per-increment gate.

(b) **The row itself is rejected by the gate.** Plan line 209 row:
`memory|CONFIG_MEM_MGR_APPS|any|0|0|0|PENDING:WP2|WP2|PdRole::MEM_MGR|userspace/mem-mgr-pd.c|...|pending:WP2`
→ `debug_default 0, release_default 0, target 0`, status `PENDING:WP2`.
`validate_release_profile` rejects a PENDING row when `expected_rel == target`
(`tools/check-config.py:654-656`: `if rel_eff != expected_rel or expected_rel == target:
errors.append(mismatch)`); with header default 0 and target 0 it reports
`ERROR: release profile mismatch ... release effective=0 expected=0 (status=PENDING:WP2 ...)`.
Every existing PENDING row (rows 30/31/32: `|any|0|0|1|PENDING:WP2|`) carries target **1**.

Required correction (in diff): move the row to step 1 (added with the knob in B1, removed
with the knob at step 31) and set the target field to **1**; step 30 then adds no row.
Lines 14, 146, 209, 210 and 269 are corrected accordingly.

### D-3 (S3, factual — `pd_pid_mem_mgr()` claim is false)

Plan lines 15, 42, 176 assert "No `pd_pid_mem_mgr()` exists" / "`pd_pid_mem_mgr()` does not
exist". Current source:
- `src/kernel/task/taskdefs.cpp:245` — `uint64_t pd_pid_mem_mgr() { return kernel::pd_registry::role_pid(kernel::sdf::PdRole::MEM_MGR); }` inside `#if CONFIG_MEM_MGR_SRV` (namespace `kernel::task`)
- `src/kernel/task/taskdefs.cpp:624` — used as the mem-mgr daemon-table accessor (`pd_set_mem_mgr, pd_pid_mem_mgr, ...`)
- no declaration in any header (`grep` over `src/**/*.hpp|*.h` returns none)

The normative instruction (use `sdf::pd_registry::role_pid(PdRole::MEM_MGR)` /
`sdf::mem_mgr_srv::get_pid()`) is right, but the "verified facts" header must not assert a
false non-existence. Correction in diff: "exists only as a TU-internal daemon-table accessor
(`taskdefs.cpp:245`, `#if CONFIG_MEM_MGR_SRV`, table use `:624`, no header declaration; not a
kernel API — never wired into a new call site)".

### D-4 (S3, retrieval disposition not reproducible)

Plan line 29: `obsidian_search_vault(vault=jarvis, query="mem-mgr return slot receipt death
donation")` — **used**: `docs/specs/death-notify.md`. Re-run this pass against the configured
vault: the query returns `count: 0` (content search is a full-text match, not multi-term).
The vault note is `specs/death-notify.md` (reachable via `mode="filename"`), and the latch/deliver
contract was in fact read in-tree from `docs/specs/death-notify.md`. Correction in diff states
the query returned 0 matches and attributes the contract read to the in-tree file.

---

## VERIFIED GREEN (r1 defects confirmed resolved; exact current-source evidence)

- **F-1 footprint accounting** — every figure re-measured at `2f81d3b2d` with the gate's own
  counter (`check_footprint.py:118-119 count_lines = read_bytes().count(b"\n")`):
  - Manifest now: 506 files, baseline sum 145731, delta sum 9350, ceiling sum 155081; gate
    `footprint gate OK: files=506 lines=151095 canonical_cpp=155` → 3986 total headroom all in
    unconcerned/harness files; the files the plan touches are live == ceiling exactly:
    `nexios_config.h 2586/2586`, `syscall.hpp 662/662`, `boot_sdf.hpp 433/433`,
    `boot_sdf.cpp 1793/1793`, `taskdefs.cpp 1201/1201`, `scheduler_terminate.cpp 640/640`,
    `scheduler.hpp 2304/2304`, `untyped_handover.hpp 71/71`, `untyped_handover.cpp 225/225`,
    `vmm.cpp 735/735`, `elf_loader.cpp 1993/1993`, `cap_types.hpp 194/194`, `untyped.cpp 384/384`,
    `death_notify.cpp 328/328`, `syscall_handlers_shm.cpp 125/125`, `elf.cpp 991/991`,
    `elf_shared.cpp 1577/1577`, `frame.cpp 121/121`, `carved_object.cpp 126/126`,
    `proc_fork_carve.cpp 710/710`.
  - Headroom-served (§D) exact: `cap.cpp 1786/1863` (77), `pd_registry.cpp 771/833` (62),
    `ipc.cpp 8395/8410` (15), `proc_svc.cpp 1651/1917` (266), `proc_tcb_caps.cpp 592/596` (4),
    `syscall_handlers_misc.cpp 598/605` (7), `task.cpp 3947/3948` (1), `vmm_cap.cpp 225/241`
    (delta 16 → 24, ceiling 249). Untouched-at-ceiling claims (`pager_registry.cpp 788/788`,
    `pd_registry.hpp 158/158`, `proc_fork_carve.hpp 46/46`) verified.
  - Arithmetic: ΣA = 96+380+96 = 572; ΣB = 179; ΣC = 178; **total 929**; ALLOWANCE_LINES
    9350 → 10279 (= named 8700 + 929 + other 650); TOTAL_CEILING 155081 → 156010
    (= 145731 + 10279); POST_DELETION_FILES 506 → 509 (3 new baseline-0 rows); POST_DELETION_LINES
    unchanged (all new rows baseline 0); CANONICAL_CPP 155 → 157 (verified: the gate counts
    `.cpp` under `src/kernel`, `src/services`, `src/programs` excluding `src/kernel/arch/` = 155 now,
    +2 new TUs); OTHER_POOL 650/650 full (named 8700 of allowance 9350).
  - Manifest row format check (`check_footprint.py:205-229`: 4 fields, `ceiling == baseline + delta`)
    matches the prescribed `0 96 96`, `0 380 380`, `0 96 96`.
  - Named `EXPECTED_DELTAS` rows: the seven existing pins (ipc.cpp 5800, pd_registry.cpp 450,
    cap.cpp 450, proc_svc.cpp 1150, boot_sdf.cpp 300→324, console_tx.cpp 200,
    boot_discovery.cpp 350) verified at `check_footprint.py:47-56`.
- **F-2/F-13 release profile** — `CONFIG_STATIC_POOLS_ONLY` already exists at
  `tools/meson/release-profile.tsv:31` (`memory|CONFIG_STATIC_POOLS_ONLY|any|0|0|1|PENDING:WP2|WP2|-|-|post-freeze PMM deny|pending:WP2`),
  rows 30/31/32 verified; rows are flipped in place — no duplicate row (see D-2 for the one
  new knob's row).
- **F-3 ABI** — `src/libc/syscall.h:431-432` = `NEXIOS_ABI_MAJOR 1` / `NEXIOS_ABI_MINOR 0`
  (`:433 SYS_MAX 111`); plan bump `0 → 1` ("v1.0 → v1.1", `0x10000 → 0x10001`) matches the
  #746 contract at `src/kernel/test/test_syscall.cpp:1188-1201`; QE-owned regeneration noted,
  DEV does not edit (test sanctity OK).
- **F-4 syscall numbering** — `syscall.hpp:150-153` (107 HEALTH_STATUS, 108/109/110 SC_*),
  `:154 MAX_SYSCALL = 111`, `:106 FRAME_CREATE = 63`, `:99 CAP_RETYPE = 56`, `:127 ABI_VERSION = 84`,
  `:521 sys_unimplemented`, `:562` slot 36 → `sys_unimplemented`, `:589` slot 63 currently
  `sys_frame_create`; libc `:86/:93/:320/:431-433` verified. Plan's 111/112 allocation and
  design-193's stale "107" note confirmed (`docs/specs/mem-mgr.md:73-74`).
- **F-5 slot arithmetic** — INV-811-4 rewritten: `16 + 3 + 32 + 4 + 4 + 1 + 1 + 3 = 64`
  (`CONFIG_CSLOT_COUNT`, verified `nexios_config.h:597-598`), matches Stage-A identity at
  `boot_sdf.hpp:190-192`; two budgets separated (slots vs Untyped live bound 45/64); quarantine/
  unclaimed/donation ring excluded; default `CONFIG_MEM_MGR_MAX_CLIENT_CNODES` check `+ 3 + 45`
  exists at `nexios_config.h:1755-1757` / `check-config.py:351-354` (symbolic replacement planned).
- **F-7/F-15 death path** — design §7.4 arms 1-3 verified verbatim (`audits/design-193-memmgr.md:625-643`):
  reserved slot → ring `mem_mgr_donation_pending[CONFIG_MEM_MGR_DONATION_RING = 8]` (strong
  refs) → `MEM_RETURN_SLOT_FULL` + retained frames; gate 6 verified (`:688-693`: typed
  `MEM_RETURN_SLOT_FULL` **and** PMM delta 0 in the same run). Plan's INV-811-10 matches.
  (Gating defect is D-1; the ring-full/retention wording is correct.)
- **F-8 death hook placement** — `scheduler_terminate.cpp:135 publish_task_death` (fused, no
  own IRQ guard; `ENSURE(scheduler_lock_depth_own() == 0)` at `:143`), `:145` latch, `:146` deliver,
  `:162 note_death_cause` CAS, `:163 arch::IrqGuard`, `:164 DeathNotify::latch_death`, `:181`
  deliver-time guard — all line numbers verified. Call-site list verified: fused
  `syscall_handlers_misc.cpp:113`, `syscall_handlers_thread.cpp:172`, `scheduler_lifecycle.cpp:1228`;
  split `taskdefs.cpp:875`, `scheduler_terminate.cpp:327/386` (deliver `:427`), `:568` (deliver `:598`),
  `task.cpp:3315` (deliver `:3496`), `task.cpp:3889-3892`. No `deliver_task_death` without latch.
  (The extra non-latch `note_death_cause` producers are the D-1 evidence.)
- **F-9 doorbell slot retrieval** — plan derives the quote from the live `MemMapPage` on the
  line before use; `kMemMgrDoorbellPulse` / `kMemPressurePulseBase` verified
  (`boot_sdf.hpp`, `memory/mem_pressure_notify.hpp:23-25`, supervisor use `daemon/supervisor.cpp:283`).
- **F-10/F-11 creation path** — `FRAME_CREATE` (63) retires **permanently** to `sys_unimplemented`
  (not knob-gated; precedent slot 36 at `syscall.hpp:562`); 44-46 keep the kernel arm
  (INV-811-11: `STATIC_POOLS_ONLY=1` freezes PMM, never shadows 44-46); `CONFIG_MEM_MGR_APPS`
  governs only ALLOC/FRAME_MAP reachability for uncomposed apps (design §5.3 residual 2 verified
  in `audits/design-193-memmgr.md` §5.3).
- **F-12 Stage C scope** — CAP_RETYPE §5.6 child-handle out-pointer (`design-193-memmgr.md:507-516`),
  proc-mgr app CSpace/CNode composition (`proc_fork_carve.cpp`, `proc_svc.cpp` as caller only),
  full client-path migration (`elf_loader/elf/elf_shared/vmm/vmm_cap/task.cpp/syscall_handlers_shm/proc_svc/proc_fork_carve/ipc.cpp`),
  wire parity (`tools/meson/tests/test_mem_mgr_wire_parity.py` exists), `mm_usermgr` registered for
  all three arches (`tools/meson/list_tests.py:28,39,44`), `test_isolate.cpp:1428` seam verified,
  `test_mem_handover.cpp:663 mk_inv_no_kernel_alloc` verified.
- **F-14 gate commands** — `meson setup build/meson-<arch>-memmgr --cross-file cross/<arch>-elf.txt
  -Darch=<arch> "-Dconfig_defs=-DCONFIG_...,-DCONFIG_..."` matches the committed precedent
  (`scripts/run_config_matrix.sh:59`) and the real option (`meson.options` `config_defs` array;
  cross files `cross/{x86_64,aarch64,riscv64}-elf.txt` exist); `qemu_test.py --builddir` is a
  real option (`tools/meson/qemu_test.py:946-959`); certified matrix is
  `scripts/run_all_classes.sh {x86_64,aarch64,riscv64} {debug,release}`.
- **F-16 non-blocking / strong-ref order** — INV-811-1/2(a)/12: ring push is a leaf under the
  existing IRQ-off windows, strong refs via `KernelObject::acquire`, no allocation/fold/log.
- **F-17 retrieval citations** — 2 graphify + 2 vault entries present in the header; graphify
  queries re-run this pass return the cited nodes (`latch_task_death`/`deliver_task_death`/
  `publish_task_death`, `return_sc_locked()`, `Slot (ipc.cpp:6144)`, `PMM`, `boot_sdf.cpp`,
  `MemMapPage`, `nexios_config.h`); vault `mem-mgr` returns `audits/design-193-memmgr.md`;
  **exception D-4** for the second vault query. No nonexistent artifact is cited in r2
  (verified: `audits/report-20261231T160246Z-plan-811-wp2-stage-bc.md`, `audits/rejected_plan.diff`,
  `audits/design-193-memmgr.md`, `docs/specs/{mem-mgr,microkernel-transition,death-notify}.md`,
  `tools/meson/tests/*`, `userspace/mem-mgr-pd.c` all exist).
- **Q-1/Q-2/Q-3/Q-6 resolutions** — footprint pins (Q-1), `CONFIG_MEM_MGR_APPS` default 0 (Q-2,
  design §12 Q-2 delegates the default to the plan pass), ABI golden same-cycle (Q-3), knob
  deleted at C2 (Q-6) all consistent with design and issue #811 text.
- **Q-4 (genuine owner decision, CONFIRMED)** — design §3.3 step 1.5/§7.4 arm 1 + §8.3 gate 4
  (`design-193-memmgr.md:683-686` "the IPC-queue delta are unchanged") are internally in conflict
  for a kernel-origin gift message; no non-blocking kernel-origin send primitive exists (the only
  kernel-origin send is the blocking `IPC::send_sync_bounded_err(..., IpcFlags::KERNEL_ORIGIN)`
  in `mem_mgr_srv::call` at `boot_sdf.cpp:1732-1740`, unusable from the death latch / under
  `IrqGuard`), and no in-tree precedent settles wire-vs-gate wording. Owner input required.
- **Q-5 (genuine owner decision, CONFIRMED)** — issue #811 body verified verbatim: "Implement
  `audits/design-193-memmgr.md` end-to-end (Stages A–C)", "Effort (eng-weeks): 8–12", a single
  DoD checkbox, milestone v0.6.1; option C (split Stage C) requires an **owner amendment** to
  #811's DoD, option A is a single 929-line gated diff against the one-diff-at-a-time pipeline.
  Owner input required; **no production code may be written until Q-4 and Q-5 are answered**
  (auditor confirms DEV may halt on these two questions).

## Cross-arch parity / SIL 3 gates / test sanctity / graphify

- Cross-arch: no arch-specific file in the change set; all three arches build and run the new
  legs; 2×3 matrix is gate 1; `mm_usermgr` registered on x86_64/aarch64/riscv64. **Green.**
- SIL 3 flow: plan audit → per-increment code audit (`audits/pending_patch.diff` → `audits/report-<ts>.md`)
  → 2×3 matrix before the release-profile flip. **Green.**
- Test sanctity: `src/kernel/test/**`, `test_expected_counts.hpp`, `test_isolate.cpp`,
  `test_syscall.cpp`, `tools/meson/tests/**` explicitly QE-owned; DEV writes stub names only. **Green.**
- `graphify update .` is step 10 (CLI-only, after the code lands) and the staleness risk item is
  listed. **Green.**

## Non-blocking notes (not part of the correction diff)

- `nexios_config.h` delta 41 is itemised as "24 + 14 + 3"; a preprocessor range pair is usually
  `#if`/`#error`/`#endif` = 3 lines, so 7 pairs likely cost 21, not 14. The plan's own rule
  ("a file that overshoots its stated delta returns to plan revision — never a silent bump")
  governs; the coder should confirm the exact count at B1 and, if it overshoots, return to the
  planner rather than edit the pin silently.
- Minor citation imprecision: `EXPECTED_DELTAS` is `check_footprint.py:47-56` (plan says `:48-56`).
- `check_footprint.py` ceiling-sum arithmetic check: the "other pool 650/650 full" statement is
  correct only as "named 8700 + other 650 = ALLOWANCE 9350"; the 5 named-delta files with
  headroom (cap.cpp etc.) are not a free pool.

## Limitations

- `gh api repos/staycool1374-Ger/nexios/issues/811/sub_issues` was **denied by the permission
  fence** this session (recorded, not retried). The plan's `has_children: false` claim was
  therefore not independently re-verified; the issue body computed via `gh issue view 811`
  carries no sub-issue list and the claim is non-material to this verdict.
- No build/test was run (plan audit; read-only lane).

## Required next step

Apply `audits/rejected_plan_r2.diff` verbatim to `audits/plan-811-wp2-stage-bc.md` (17 hunks:
revision-log items 2/3/6, retrieval line 29, CURRENT-SOURCE FACTS line 42, footprint §B row 75,
affected-file lines 134/146, INV-811-2(b) line 153, steps 1/8/15/30/31, test leg line 234,
risk line 248, Q-6 line 269), then re-submit for the r3 plan audit. Q-4 and Q-5 remain the only
owner blocks after that revision.
