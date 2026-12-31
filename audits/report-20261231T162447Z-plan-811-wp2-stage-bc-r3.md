# PLAN AUDIT REPORT — #811 WP2 Stage B+C (r3)

- **Artifact:** `audits/plan-811-wp2-stage-bc.md` (300 lines, r3 — `audits/rejected_plan_r2.diff` applied verbatim)
- **Prior audit:** `audits/report-20261231T162257Z-plan-811-wp2-stage-bc-r2.md` (REJECTED: D-1..D-4)
- **Issue:** #811 (milestone v0.6.1), branch `main` @ `833961992`
- **Timestamp:** 2026-12-31T16:24:47Z
- **Auditor lane:** nexios-audit (read-only; no source/test modified)

**DECISION: APPROVED (BLOCKED ON OWNER DECISION Q-4, Q-5)**

The plan is technically sound and auditable; it may **not** proceed to implementation until the
owner answers Q-4 (gift/death-origin carrier) and Q-5 (cycle/issue scope). Plan status remains
`BLOCKED ON OWNER DECISION (Q-4, Q-5)`; no production code, branch work, test stub or code-audit
request is authorised before those answers land.

---

## 1. r2 defect closure

### D-1 (S1, double/zero donation) — **RESOLVED**

- Step 15 (`latch_task_death`, `scheduler_terminate.cpp:163-164`): **one** hook site
  `mem_mgr_return::donate_on_death(dead);` inside the existing `arch::IrqGuard`, after
  `DeathNotify::latch_death`, **unconditional — never gated on the `note_death_cause` CAS**
  (`:162` may keep returning `bool` as a diagnostic only).
- `donate_on_death` **self-claims per TCB generation** (first-caller-wins atomic claim on a
  per-TCB claim cell; TCB generation counter is real — `next_task_generation` used for task
  creation, `task.hpp:623-624`, ABA snapshots at `:1043-1081`) → exactly-once without the CAS.
- Pre-recorded-cause paths enumerated and verified in source:
  `scheduler_watchdog.cpp:346` (`Kill`, default `CONFIG_WATCHDOG_ACTION 3`, `nexios_config.h:1447-1449`)
  and `:515` (`Watchdog`); `scheduler_lifecycle.cpp:1207`/`:1227` (`note_death_cause`) feeding
  `publish_task_death` at `:1228`; fused path `publish_task_death` at `scheduler_terminate.cpp:145`.
- No hook in `deliver_task_death` (`:172-186`) or `publish_task_death` (`:135`) — still stated.
- Test leg `mm_usermgr_death_split_path` (step: TEST STRATEGY, line 234) added — split latch/deliver
  donates exactly once, **must cover at least one pre-recorded-cause path**, double publish donates
  nothing.
- S1 risk row (line 248) and INV-811-2(b) updated consistently.

### D-2 (config-profile gate) — **RESOLVED**

- Step 1 (line 169) adds the `CONFIG_MEM_MGR_APPS` release-profile row in the **same commit** as the
  knob: `memory|CONFIG_MEM_MGR_APPS|any|0|0|1|PENDING:WP2|WP2|PdRole::MEM_MGR|userspace/mem-mgr-pd.c|retained kernel ALLOC/FRAME_MAP fallback for uncomposed app tasks (design §5.3 residual 2)|pending:WP2`.
  Verified against `tools/check-config.py`:
  - `validate_release_profile` is called unconditionally (`:698`) and fails any discovered master
    switch missing from the manifest; knob comment contains "master switch" (`:474-485`).
  - PENDING row rules: owner_wp == `WP2` (`:557-561`); `release_default (0) != target (1)`
    (`:654-656` in `validate_release_profile` — `expected_rel == target` would append a mismatch
    error); 12-field shape valid; arch `any`, no per-arch mixing; role/elf parse.
- Step 30 (lines 208-209): only rows **30, 31, 32** flipped in place (`CONFIG_MEM_MGR_BOOTSTRAP`,
  `CONFIG_STATIC_POOLS_ONLY`, `CONFIG_MEM_MGR_SRV` — confirmed against
  `tools/meson/release-profile.tsv:30-32`), `PENDING:WP2 → ENFORCED`, defaults 1/1 in the same
  commit as step 32's header default flip → `validate_release_profile` passes at every increment.
- Step 31 (line 210) deletes the knob, its `check-config.py` mirror, the `#if !CONFIG_MEM_MGR_APPS`
  arms **and** the row added in step 1 → no lingering PENDING row after C2.

### D-3 (fact error: `pd_pid_mem_mgr()`) — **RESOLVED**

- Step 8 (line 176) now states the verified fact: `pd_pid_mem_mgr()` exists only at
  `src/kernel/task/taskdefs.cpp:245` (under `#if CONFIG_MEM_MGR_SRV`, TU-internal) and is **not**
  declared in any header (grep confirms only `:245` and use at `:624`), **not wired into any new
  call site**; the plan uses `sdf::mem_mgr_srv::get_pid()` and
  `sdf::pd_registry::role_pid(sdf::PdRole::MEM_MGR)` (`pd_registry.hpp:85`) instead.

### D-4 (external retrieval disposition) — **RESOLVED**

- Disposition reworded to: the mem-mgr-return-slot receipt/death-donation query returns **0
  matches** in the vault (re-confirmed by this audit: 0 matches), and the death-notify baseline is
  the in-tree `docs/specs/death-notify.md` plus the vault `specs/death-notify.md` found in
  filename mode (re-confirmed: 1 match). Disposition is accurate and evidence-backed.

---

## 2. Regression check (r2 F-1..F-17, cross-arch, safety, test sanctity)

- **No regressions.** All r2-accepted items remain intact in r3: knob/`#error`/`check-config.py`
  mirrors, `UNIFORM_RETURN` slot 111 append with `MAX_SYSCALL 112` and permanent slot 63 retirement,
  ABI minor bump + QE-owned golden regeneration, INV-811-1..12, footprint pin arithmetic (Q-1/Q-2),
  stage ordering (FRAME_CREATE slot flip in the same commit as caller migration), and the
  Stage-A contract pointer.
- **Cross-arch:** plan covers `x86_64`/`aarch64`/`riscv64` in the 2×3 matrix, `mm_usermgr_arch_parity`,
  and the check-config gate per arch × build.
- **Test sanctity:** QE owns every test file; DEV writes stub names only (lines 224, 243).
- **SIL 3 process:** plan audit precedes code; per-increment code audit off `git diff main`;
  2×3 matrix before the release-profile flip.
- **Q-4 / Q-5:** both remain genuine owner decisions with options/consequences/recommendations and
  explicit owner questions; no silent deferral (Q-5 note, line 270).

---

## 3. Advisory (non-blocking)

- **W-1 (metadata).** The plan header (lines 3-4) still reads `Revision: r2` with
  `Audit history: … report-20261231T160246Z … rejected_plan.diff`, i.e. the r1→r2 label, whereas
  the body is r3 incorporating `audits/rejected_plan_r2.diff`. Harmless to correctness; DEV should
  bump the header to `r3` and point the audit history at this report before implementation.
- **W-2 (implementation note for the code audit).** The per-TCB-generation claim cell for
  `donate_on_death` is specified at the invariant level ("3-4 lines in `mem_mgr_return.cpp`").
  At code audit the cell must be **statically bounded and allocation-free** (INV-811-1 / INV-MK-1),
  must not require a new TCB field (no `task.hpp` footprint row exists in this plan), and its
  bound/ABA behaviour (reused TCB slot + reused generation) must be auditable.

---

## 4. Verdict

All four r2 defects (D-1..D-4) are resolved with source-verified evidence; no regression found.
**DECISION: APPROVED (BLOCKED ON OWNER DECISION Q-4, Q-5).**
DEV may legitimately halt on Q-4/Q-5; implementation starts only after both owner answers land.
