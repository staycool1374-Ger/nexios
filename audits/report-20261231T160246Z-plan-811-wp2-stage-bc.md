# SIL 3 PLAN AUDIT — issue #811 (WP2 — Memory handover + mem-mgr PD, M4 enable + M12 policy)

- **Artifact audited:** `audits/plan-811-wp2-stage-bc.md` (135 lines, untracked)
- **Branch/HEAD:** `main` @ `2f81d3b2d` ("fix(#819): scope proc-mgr SIGNAL/KILL verdicts to user tasks")
- **Audit timestamp:** 2026-12-31T16:02:46Z
- **Normative design:** `audits/design-193-memmgr.md` §2, §3.3, §4.1, §5.2–§5.6, §6.1, §7.4, §8.3, §9, §12, §13
- **Stage-A contract:** `docs/specs/mem-mgr.md` (`1967abee3`)
- **Issue text audited against:** #811 body (Stages A–C, M14 residuals, Definition of done) + DEV work-begun comment
- **Mode:** static, read-only. No source/test edits. No builds or tests run (plan gate).

## DECISION: REJECTED

The plan is not approvable as written. It contains verified current-source factual
errors (footprint headroom, IRQ-off death context, release-profile row), two
normative-design contradictions on safety behavior (death ring-full drop, Phase-C
`FRAME_CREATE` retirement), an issue #811 scope gap for Stage C (untracked deferral,
missing `CAP_RETYPE` extension and app-reachability closure), and six open questions
of which Q-4/Q-5 are unresolved blockers and Q-2/Q-6 are avoidable/already closed.
Concrete plan corrections are provided in `audits/rejected_plan.diff`.

---

## CHECK 1 — Current-source facts claimed by the plan

Verified against the current tree:

| Plan claim | Actual | Result |
|---|---|---|
| `MAX_SYSCALL = 111` (`syscall.hpp:154`) | `MAX_SYSCALL = 111`; 0–110 allocated; 107=`HEALTH_STATUS` live, 108–110 `SC_*` | **PASS** |
| next free = 111 → `UNTYPED_RETURN = 111`, `MAX_SYSCALL = 112` | correct (`src/libc/syscall.h:433`: `#define SYS_MAX 111`) | **PASS** |
| single shared dispatch table (`syscall.hpp:525`, rows 598–646, pins 648–659) | single table, no per-arch tables found | **PASS** |
| `Notify` pulse is u64-only (`sync/notify.hpp:55`) | `void Notify::notify(uint64_t value)` — class is `Notify`, not `Notification` | **PASS (name typo)** |
| Stage A present: `publish_map`/`handover_to_mem_mgr` 1565–1668, `on_restart`/`ensure_bound`, taskdefs 1117–1130 one `IrqGuard` | verified (`boot_sdf.cpp:1565–1668`, `1692–1719` are `on_restart`/`ensure_bound`; `call` starts 1720; `taskdefs.cpp:1119–1130`) | **PASS (range imprecision)** |
| `mem-mgr-pd.c` 475 lines, FREE `MEM_ERR_UNSUPPORTED` 423–425 | actual `userspace/mem-mgr-pd.c` = 474 lines; FREE arm 423–425 ✓ | **PASS (off by 1)** |
| `check_footprint.py` pins 506 / 155 / 9350 / 155081, `EXPECTED_DELTAS`, `check_tree` 304–343 | verified (lines 38–56, 236–343); `scan_production` scope excludes root `userspace/` | **PASS** |
| per-file headroom: `boot_sdf.cpp 1789/1793 = 4 lines`; `taskdefs.cpp 1199/1201 = 2 lines` | **current files are 1793/1793 and 1201/1201 → 0 lines headroom** (manifest ceilings 1793 and 1201) | **FAIL (F-1)** |
| `CONFIG_STATIC_POOLS_ONLY` row "not yet listed for WP2" | row **exists** at `tools/meson/release-profile.tsv:31` (`memory|CONFIG_STATIC_POOLS_ONLY|any|0|0|1|PENDING:WP2|...`) | **FAIL (F-2)** |
| `SYS_MAX`/ABI minor "1.0 → 1.1" | macros are `NEXIOS_ABI_MAJOR 1`, `NEXIOS_ABI_MINOR 0`; bump is minor `0 → 1` (ABI v1.0 → v1.1), required by `test_syscall.cpp:1188–1195` #746 contract | **FAIL wording (F-3)** |
| `proc_svc.cpp` "delta 1150" host precedent | manifest row `767 1150 1917`; current file 1651 lines → 266 lines actual headroom (1150 is approved delta, not headroom) | **NOTE (F-4)** |
| knob cross-checks at `nexios_config.h:1743–1772`, mirrors `check-config.py:340–364` | verified; existing slot-sum check is `MAX_CLIENT_CNODES + 3 + 45 <= CSLOT_COUNT` (`nexios_config.h:1755–1757`, `check-config.py:351–354`) | **PASS (but see F-5)** |
| `mm_usermgr` in `list_tests.py:28,39,44`, no `test-policy.tsv` row | verified | **PASS** |
| `pd_pid_mem_mgr()` API for B1 step 8 | **no such function**; existing accessor is `pd_registry::role_pid(PdRole::MEM_MGR)` / `mem_mgr_srv::get_pid()` | **FAIL (F-6)** |

Additional verified zero-headroom files the plan adds lines to but does not account
for: `task/scheduler_terminate.cpp` 640/640, `syscall/syscall_handlers_shm.cpp`
125/125, `elf/elf_loader.cpp` 1993/1993, `memory/vmm.cpp` 735/735 (`syscall_handlers_misc.cpp`
598 actual vs 605 ceiling = 7 lines). Every one violates `check_footprint.py`
per-file ceilings unless condensed or bound by an approved delta row (**F-1**).

## CHECK 2 — Q-1..Q-6: genuine owner decisions vs avoidable

- **Q-1 (new TUs / manifest-pin bump): NOT a genuine owner blocker.** Baseline-0
  manifest rows are established precedent (#770; `check_footprint.py:35–37`), and
  there is an existing `syscall_handlers_*.cpp` sibling family. **Recommendation:**
  approve the three new TUs (`mem_mgr_return.{hpp,cpp}`, `syscall_handlers_untyped.cpp`)
  with measured baseline-0 manifest rows and updated pins; reject hosting in
  `proc_svc.cpp` (cross-subsystem coupling; only 266 lines real headroom). This is an
  audited diff, not an owner policy question. Fix F-1 in the same revision.
- **Q-2 (nexios_config.h condensation): NOT a genuine owner blocker, but the plan
  is non-actionable as written.** The placeholder "condense `>= N` comment lines"
  is not a measurable correction. **Recommendation:** state exact added lines for
  the six knobs + `#error` block and exact comment block(s) removed, or add an
  approved `nexios_config.h` delta row (`EXPECTED_DELTAS` + `TOTAL_CEILING`).
- **Q-3 (ABI minor): NOT an owner question; it is a mandatory in-tree bump.** The
  golden ABI static_assert (`test_syscall.cpp:1188–1195`) requires a MINOR bump for
  an addition. **Recommendation:** bump `NEXIOS_ABI_MINOR 0 → 1` (phrase as v1.0 → v1.1,
  not "1.0 → 1.1"), update `k_abi_minor_mirror`/checksum, record the #746 changelog
  row, QE regenerates `test_syscall.cpp:1157–1200` in the same cycle.
- **Q-4 (D-811-1 doorbell item): GENUINE design/owner decision — blocking B2.** It
  changes normative design §3.3 wire-state semantics. The proposed kernel-origin
  48-byte `MemRpc` gift message is **not approvable as written**: it has no defined
  `op`/message-type, no named non-blocking kernel send primitive, occupies/dequeues
  IPC queue state (conflicts with design §8.3 gate 4 "IPC-queue delta unchanged"),
  and does not solve death-origin delivery (one reserved death CNode slot vs
  `donation_ring[8]`). **Recommendation:** owner must choose and the plan must fully
  specify the selected contract (message op/type + send primitive + queue accounting,
  or a read-only descriptor table in the reserved map-page tail) for both client and
  death origin, including FREE replay/stale semantics and §3.3 wire-state table
  updates + tests. Reject as written until specified.
- **Q-5 (cycle scope): GENUINE owner decision — and it contradicts issue #811 as
  phrased.** The issue body mandates Stages A–C, closing M14 residuals, proc-mgr
  app reachability "without `CONFIG_MEM_MGR_APPS=0` kernel allocator fallback",
  `CAP_RETYPE`, full client-path migration, and release live with
  `CONFIG_STATIC_POOLS_ONLY=1`. Deferring B3/B4 or Stage C to unattached follow-ups
  is an **untracked deferral**. **Recommendation:** resolve Q-5 by keeping full
  B+C in #811 with explicit increments/tracking, or open a tracked follow-up issue
  referenced by #811 with owner scope amendment. Stage C must not be silently
  deferred and #811 DoD must be re-baselined if scoped out.
- **Q-6 (`CONFIG_MEM_MGR_APPS` default 0): Already closed by design §12 Q-2**
  (default 0), so not an open design question. However issue #811 requires closing
  app-task reachability and deleting the `CONFIG_MEM_MGR_APPS` fallback at Stage C.
  **Recommendation:** record default 0 as settled but reconcile with #811: either
  deliver proc-mgr app CSpace composition + fallback deletion, or obtain an explicit
  owner amendment to #811 DoD. Merely confirming default 0 leaves apps exempt.

## CHECK 3 — Safety, invariants, bounds, cross-arch/gates

### Blocking defects (must be corrected before re-audit)

- **F-5 (INV-811-4 slot-sum arithmetic is wrong).** The 45 CSpace submands are
  `32 region remainders + HOLES + RETURN_SLOTS + 1 death + 1 BIND + 3 transient`.
  `QUARANTINE`, `UNCLAIMED` and `DONATION_RING` are PD/kernel static tables, **not**
  CNode slots, and must not be substituted into the 45. Also the allowed bounds
  (`RETURN_SLOTS<=8`, `MAX_HOLES>=1`) let `19+32+HOLES+RETURN+1+1+3` exceed 64
  (e.g. H=1,R=8 → 65). Enforce an explicit `#error`/`static_assert` budget
  (e.g. `MAX_HOLES + RETURN_SLOTS <= 8` or the full sum <= `CONFIG_CSLOT_COUNT`),
  and update the existing hardcoded `== 45`/`== 64` `static_assert`
  (`boot_sdf.hpp:190–192`) or keep knobs bounded to the current constants. Note
  `boot_sdf.hpp` is at 433/433, so editing it also needs F-1 accounting.
- **F-7 (B3 death donation contradicts design §7.4 / §8.3 gate 6).** Plan line 76
  and test line 103 say a full donation ring "drops with a typed counter ... the
  cap then dies with the CSpace; no leak". Design §7.4 step 3 requires full →
  `MEM_RETURN_SLOT_FULL` typed answer, **frames retained** ("frames are held, never
  disposed", donation stays held and retry is doorbell-driven); §8.3 gate 6 requires
  the full-slot leg assert `MEM_RETURN_SLOT_FULL` and PMM delta 0 in the same run.
  A drop is a permanent frame loss to the manager and violates the no-loss contract.
- **F-8 (death hook placement is factually wrong and incomplete).** `publish_task_death`
  (`scheduler_terminate.cpp:135`) is **not** in an IRQ-off window; the IRQ-off guards
  are inside `latch_task_death` (`:163`) and `deliver_task_death` (`:181`). Also the
  removal-path death funnels use the split form (`latch_task_death` +
  `deliver_task_death`) and never call `publish_task_death` (comment at `:133–134`),
  so a hook there misses removal/funnel deaths. Plan line 47 INV-811-2(b) and lines
  34/35/76 ("or the taskdefs.cpp teardown hook — one call site") also leave the call
  site undecided and list two affected files. Correction: pick one concrete hook
  (e.g. inside `deliver_task_death`'s existing `IrqGuard`, or the design §7.4
  `drain_task`/`complete_teardown` point) covering both fused and split paths, prove
  exactly-once across double-publish, and state the lock order.
- **F-9 (D-811-1 incoherent for death + test conflict).** Line 76 says "pulse the
  doorbell with the death origin" but under D-811-1 the death record/`{phys,pages}`
  has no carrier; test line 96 expects "map-page/doorbell counters unchanged except
  the pulse" while the proposed gift message changes IPC-queue state (design §8.3
  gate 4). Resolve with F-8/Q-4.
- **F-10 (Stage C `FRAME_CREATE` retirement is knob-gated, not retired).** Plan
  line 84 keeps a `#if CONFIG_STATIC_POOLS_ONLY` + `PMM::is_frozen()` arm "becomes
  the only arm, then delete at the flip". Issue #811 ("Retire FRAME_CREATE (63) to
  `sys_unimplemented`") and design §5.2 require the dispatch slot to become
  `sys_unimplemented` permanently (ENOSYS-class, not knob-gated; no handler arm left).
  Pin slot 63 to `sys_unimplemented`/`SYS_ERR_NOT_SUPPORTED`, delete `sys_frame_create`,
  update pins/golden and tests.
- **F-11 (44–46 / APPS=0 inverted and breaks apps).** Plan line 86 makes BRK/
  GETRLIMIT/SETRLIMIT answer frozen-deny under `CONFIG_MEM_MGR_APPS=0` (the shipping
  default), which denies user programs under SRV=1 and contradicts design §5.3
  (44–46 kernel impl behind `SRV=0`; app tasks keep retained allocators behind
  `APPS=0`) and issue #811 (BRK/rlimits reach mem-mgr; close app reachability via
  proc-mgr). Specify the composed-client RPC path and correctness of the app lane
  per knob combination.
- **F-12 (Stage C scope incomplete vs issue #811).** Missing from plan: `CAP_RETYPE`
  additive ABI extension (arg3 child-handle out-pointer, design §5.6 / issue #811);
  proc-mgr app CSpace/CNode composition to close reachability; migration of
  `proc_svc.cpp`, `proc_fork_carve.cpp`, `elf.cpp`, `elf_shared.cpp`, `task.cpp`,
  `ipc/ipc.cpp` and other client-path `PMM::alloc_*` callers; fixed-pool/header
  bounding and MemPool descriptor residual (design §5.5); supervisor full §8.7 item-3
  restart protocol; required Stage-C legs (`mk_inv_no_kernel_alloc`,
  `mk_inv_static_bounds`, `mk_retype_target_types`, proc/elf/loader classes) and 3-arch
  evidence. Plan test line 107 has only four Stage-C legs.
- **F-13 (duplicate release-profile row).** `tools/meson/release-profile.tsv:31`
  already lists `CONFIG_STATIC_POOLS_ONLY` (`PENDING:WP2`). Plan line 23/41/90 says
  "add a row" — duplicate rows will fail `test_release_profile_gate.py`. Flip the
  existing row 31's status/target, do not add a new one; reconcile the APPS row with
  #811 fallback-deletion requirement.
- **F-14 (invalid tool gate invocation).** Plan line 110 passes `-Dconfig_defs=...`
  to `tools/meson/qemu_test.py`, which has no such option (config_defs is a
  `meson setup` option; see `nexios_config.h:718`, `meson.options`). Use a `meson setup`
  configured ON builddir then `qemu_test.py --builddir` (per existing matrix scripts).
- **F-15 (missing APIs/specs in B1/B2).** `pd_pid_mem_mgr()` does not exist (use
  `pd_registry::role_pid(PdRole::MEM_MGR)` / `mem_mgr_srv::get_pid()`); how the
  doorbell slot from `MemMapPage.return_doorbell_slot` is obtained/stored by
  `mem_mgr_return::init` is unspecified (no accessor; `publish_map` has local
  `door_slot`); manager cspace id lookup without allocation is unspecified;
  `kMemMgrReturnSlotBase`/`kMemMgrDeathSlot` constants are named but not defined
  (one death slot cannot hold 8 ring entries); inflated flag handling maps nonzero
  flags to `MEM_RETURN_BAD_HANDLE` and unbound manager to "`SLOT_FULL`-class" —
  define exact typed error mapping within the fixed error family.
- **F-16 (missing state/order proof on B2).** Plan 107 step 5 sends the gift message
  "after dropping the lock" from the syscall; no non-blocking kernel-origin send
  primitive/timeout/queue-capacity rule is stated (an IPC queue-full failure must
  fail closed without leaking the installed slot/receipt); DB-811-1-free path must
  define the slot table mutation order (install → receipt → consume donor → publish
  gift) with strong-ref release outside locks and rollback on any failure.
- **F-17 (retrieval citations unverifiable).** Plan line 11 cites
  `audits/report-20261231T133015Z-code-801.md` and `audits/plan-442-1.md`; neither
  exists (actual latest 801 report(s): `audits/report-20261231T123244Z-code-801-floor-liveness.md`
  etc.; no `plan-442-1` in the tree). Replace with real artifact paths. Also
  `docs/specs/mem-mgr.md` is a repo spec, not a vault note.

### Verified safety elements (pass)

- CSlot/Untyped receipt encoding matches design §3.3 (`slot:8|seq:40|gen:16`),
  ancestor walk depth `<= CONFIG_CAP_MAX_DEPTH` (8), kinds `Untyped|Frame`, static
  tables only, no PMM/MemPool on reclaim path, fail-closed typed errors.
- `publish_map`/handover already Stage-A present; `taskdefs.cpp:1119` handover
  `IrqGuard`; `mem_mgr_srv::ensure_bound()` is lazy/single-flight task context only.
- ResourceTracker/snapshot ordering references verified (`test_isolate.cpp:2393`
  `FrameUserMap::snapshot_reset`, `:1566`/`:2425` supervisor reset, pin block
  2380–2425); `mm_usermgr_snapshot_quiesce` delta-0 leg present.
- Cross-arch parity structural via one shared `syscall_table_`; plan requires 3-arch
  class runs and 2×3 matrix; `mm_usermgr` is in all three `list_tests.py` lists.
- QE test sanctity: plan explicitly reserves all `src/kernel/test/**`,
  `test_expected_counts.hpp`, `test_isolate.cpp`, `test_syscall.cpp` and
  `tools/meson/tests/**` to QE; DEV writes stub names only. Good.
- SIL 3 gates: plan has plan audit → code audit → 2×3 matrix; but missing Stage C
  scope must be tracked for those gates to mean #811 completion.

## CHECK 4 — Mandatory retrieval dispositions

- Required `graphify query "mem_mgr PD handover MemMapPage boot_sdf M4 STATIC_POOLS_ONLY"`
  disposition present (plan line 7, used/ignored stated) — **PASS**.
- Required `obsidian_search_vault(vault=jarvis, query="mem-mgr")` disposition present
  (line 9) plus added queries (lines 8, 10) with used/ignored — **PASS on form**.
- Evidence quality: two cited read artifacts do not exist (F-17), so the claim of
  reading them cannot be verified; correct paths required. `docs/specs/mem-mgr.md`
  mislabeled as vault read (minor).

## CHECK 5 — Actionability and tracking

Not actionable as written: Q-4 and Q-5 are explicitly marked blocking, Q-2 has a
placeholder line budget, and the plan's Stage C is incomplete relative to issue #811
(untracked deferral proposed in Q-5; `CAP_RETYPE`, proc-mgr app reachability,
fallback deletion and full client-path migration absent). Per the audit rule,
Stage C must be tracked (in #811 or a linked issue with owner scope amendment) and
must not be silently deferred; the plan must also pick concrete interfaces/hook
points for B1/B2 and fix all factual errors above.

## Required corrections before re-audit

1. Correct F-1 headroom facts and add per-file footprint accounting for every
   touched pinned file (all zero-headroom files named above); update new-TU/delta
   plan accordingly. Remove `proc_svc.cpp` host option or justify with measured
   headroom (Q-1 resolved).
2. Replace Q-2 placeholder with exact line accounting and a named condensation
   target set (or approved delta row).
3. Fix Q-3 wording/mechanism: `NEXIOS_ABI_MINOR 0 → 1`, #746 changelog, QE golden.
4. Resolve Q-4 by a fully specified D-811-1 (or design-consistent alternative)
   with death-origin carrier, send/queue rules vs §8.3 gate 4, FREE replay semantics,
   §3.3 table is added to the correction; no open blocker may remain.
5. Resolve Q-5/Q-6 with tracked scope: include full Stage C items (CAP_RETYPE, proc-mgr
   app reachability, migration list, fixed-pool/MemPool residual, supervisor restart,
   required tests) or formally amend issue #811 with a linked tracked issue; do not
   keep `CONFIG_MEM_MGR_APPS=0` fallback if claiming #811 DoD.
6. Fix B3 death semantics (retain frames, typed SLOT_FULL, no drop), single concrete
   hook site with IRQ-off/self-consistency proof, exactly-once double-publish rule,
   and death-origin delivery method.
7. Retire `FRAME_CREATE` to `sys_unimplemented` per design §5.2/issue #811; fix
   44–46/APPS=0 lane behavior; fix release-profile row 31 flip (no duplicate row);
   fix qemu gate command (`meson setup ... -Dconfig_defs=...` then `qemu_test.py
   --builddir`).
8. Fix INV-811-4 slot arithmetic/bounds and boot_sdf.hpp static_assert accounting;
   specify manager pid/cspace/doorbell-slot/slot-base APIs and exact typed errors;
   fix retrieval artifact citations.

---

*Auditor limitations: static review only; no builds or QEMU runs executed.
No source or test files were modified; only this report and
`audits/rejected_plan.diff` were written.*
