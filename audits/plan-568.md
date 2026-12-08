# PLAN: F15 — sched-policy server PD (placement policy out of the kernel, #568)

**Revision r2** — resolves the REJECTED plan audit
(`audits/report-20261208-120000-568-plan.md`): **[S2]-F1** (blocking) plus **[S3]-F2..F6**
(folded, none declined) — see *AUDIT RESOLUTION (r1 -> r2)* below. Everything the audit recorded
under *Verified sound* (V1-V8) is unchanged.

Source: planner subagent, dev lane, branch `main` @ `d78450912` (F13 entropy-srv landed at knob 0).
Issue #568 (F15, milestone v0.6.1, labels `feature` / `microkernel-transition` / `scheduler` /
`sil3-relevant`).
Normative anchors: `docs/specs/microkernel-transition.md` §3.5 (:228-234), §7.1 (:460-479),
§8.10 (:964-968), §14 M15 row (:1203), §15 F15 row (:1231), T-1 rows 77/78/79 (:180-182).
Strangler step **a** per §8.10: SDF row + restart class + kernel proxy + PD behind a default-**0**
knob + syscall routing when the knob is on + a shippable test contract. The dispatch MOVE
(retiring the kernel placement path) and the flip are later commits (commit 4 here is the flip;
deletion is M16).

**Scope sentence (read this first).** §3.5 and T-1 row 77 keep SET_AFFINITY a **KEEP mechanism**
syscall: `Scheduler::set_affinity_err`, `queue_target`, `read_times`, `is_current_on_any_cpu`
stay in the kernel and are **not edited by this issue**. What moves to the PD is the *placement
policy* — the grant/deny decision over a requested placement — exactly the KEEP-mechanism +
verdict-PD shape F11 (#564, `proc_mgr_proxy`) already ships, not the "the PD owns the bytes"
shape of F13.

---

## AUDIT RESOLUTION (r1 -> r2)

| Finding | Resolution | Where |
|---|---|---|
| **[S2]-F1** (blocking) — S5 re-resolve omitted the TERMINATED/REAPED conjunct | **FIXED.** Step 9 now checks the full S7 liveness predicate (`null` **or** `TERMINATED` **or** `REAPED` **or** generation mismatch) and S5 states that contract explicitly, keeping the auditor's traced-benign reasoning (magic intact -> no panic; mutation serialized under `scheduler_lock_`; the enqueue tail is `state == READY`-gated, so no resurrection) as the *why-benign* context, not as a reason to skip the check. Pinned by a new QE test `sps_dead_target_zombie` (class count 9 -> 10) beside `sps_stale_target_forced`. | S5, S7, S1-2, step 9, GATES |
| [S3]-F2 `uint64_t target_generation` vs the `uint32_t` TCB field; unnamed id cast | **FIXED.** The sketch local is `uint32_t` (matches `task.hpp:1333`); step 10 names `note_dead_owner(static_cast<uint32_t>(id), generation)` in the exact shape of `task.cpp:3084-3105`, with the truncation-safety line. | step 9, step 10, S11 |
| [S3]-F3 OWNER_DEAD NONBLOCK drain could lose notices silently | **FIXED.** `drain_tombstones()` resets the ring **only over the accepted prefix**, leaves the refused remainder latched for the next `place()`, and counts refusals in `stats().owner_dead_refused` + `DAEMON+34`. | S8, step 7, step 8(e), spec, dmesg |
| [S3]-F4 reply-identity mismatch verdict unstated | **FIXED.** Named explicitly: mismatch -> `fallback++` + `DAEMON+32` -> **`KERNEL`**, fail-open to the certified mechanism **even at ENFORCE=1**; folded into FALLBACK-1, S6 and step 8(d)/(h). The in-flight PD-restart race is covered by construction (bounded RPC + identity drop), not by a timing-flaky test; `spl_pd_restart_epoch` covers the post-restart place. | D6-1, S6, step 8, GATES |
| [S3]-F5 `sps_off_leg_parity` "no symbol exists" is unassertable in a both-legs body | **FIXED.** The absence assertion **moved to the S1 OFF-leg gate** (whole-symbol-set identity of the release ELF); the test body asserts only the mechanism face. An in-kernel weak-alias probe is **declined** (it would add a symbol to the OFF link it is meant to police). | S1, GATES |
| [S3]-F6(a) `up_cpu_count()` vs the file-static it wraps | **FIXED.** S12 names the actual placement-path reader `sched_up_cpus()` (`scheduler_registry.cpp:158-164`) and notes `Scheduler::up_cpu_count()` (`:352-353`) is its public wrapper. | S12 |
| [S3]-F6(b) "behaviour-identical" overclaim | **FIXED.** Qualified everywhere as **syscall-result-identical** (same return values, same `cpu_affinity` transitions) with proxy counters and the rate-limited `DAEMON+32` advancing by design; the "shipped table is permissive" wording corrected — it grants `~0ULL` in-family and denies cross-family only. | D5, D6-1, step 13 |
| [S3]-F6(c) Q3 deferral vs §7.1:476-478 | **FIXED.** Q3 states that the §7.1 core-affinity mask is the #167 *placement hint* (a separate future surface consumed by the pinning work), so deferring the SDF seed here does not contradict §7.1. | Q3 |

---

## RETRIEVAL (audit check-7; query, result count, disposition)

- `graphify query_graph "set_affinity_err affinity mask placement policy probe syscall"`
  -> **USED** (144 nodes): `set_affinity_err` (scheduler.hpp:480), `affinity_allowed_mask`
  (scheduler_registry.cpp:170-178), the `set_affinity_err` body (:182-260),
  `queue_target` (:1487), `read_times` (:515), `is_current_on_any_cpu` (:1509),
  `admission_check_cpu_locked` (scheduler_admission.cpp:83-130),
  `sys_set_affinity`/`sys_tcb_configure` call sites. Used to fix the routing seam at the
  **call sites**, leaving the mechanism function untouched. PMM/OOM/IPC node noise **IGNORED**
  (no memory or IPC mechanism change here).
- `graphify query_graph "entropy-srv PD externalization strangler SDF role kPdRoleCount config knob"`
  -> **USED** (104 nodes): `sdf_row`, `sdf_compose`, `sdf_check_bounds`, `sdf_role_bounds`,
  `sdf_role_restart_class`, `sdf_role_failsafe`, `role_index`, `PdRole`, `RowBounds`,
  `CapSpec`, `docs/specs/sync-srv.md`. This is the step-a structural checklist (row arm,
  tripwires, restart triple, knob gating).
- `graphify query_graph "srv-pd-parity.py checks PD role parity knob config release identity objdump"`
  -> **PARTIALLY USED** (48 nodes): the tool is an SDF **boot probe harness**
  (`tools/srv-pd-parity.py`: boots an ISO, drives the shell, greps S-lines), not a knob registry —
  **IGNORED** as a registration point (nothing to add), but it confirms no tool stores a per-role
  list that a new `PdRole` would break.
- `obsidian_search_vault` (vault `jarvis`) dispositions:
  - `"policy server" -> 3 hits`, all in `specs/microkernel-transition.md` (:237 §3.5, :970 §8.10,
    :1231 §15 F15 row) -> **USED** (the only written statement of what F15 owns).
  - `"affinity" -> audits/design-review-590-seam-guard-{code-,}r1.md` -> **USED** (pins the clamp
    chain `scheduler_registry.cpp:172-180`: zero-mask→CPU0, `&= allowed`, and the
    UP-unreachability of the `scheduler_lock_` branch via the affinity clamp + `queue_target`
    ctz at `scheduler_queue.cpp:535-540`; these are the mechanism facts the plan must not
    disturb).
  - `"plan-566" -> 6 hits` (`audits/plan-566.md`, `audits/report-20261207-120000-566-plan.md`)
    -> **USED**: the step-a plan template (invariant set, QE class contracts, OFF-identity gate) and
    the plan-audit correction on the "must-be-identical set" wording (S1 below repeats it).
  - `"strangler" -> audits/plan-194.md, audits/plan-564-stageB.md, audits/plan-567.md`
    -> **USED** (step-a vs step-b discipline; proc-mgr Stage B is the closest analogue).
  - `"microkernel" -> audits/design-193-memmgr.md, audits/design-review-194-code-r1.md`
    -> **IGNORED** (mem-mgr / timer-srv subsystems; no scheduler content).
  - `"entropy srv", "entropy-srv", "CONFIG_SCHED" -> 0 hits` -> no vault collision on the knob
    name; no prior sched-policy design exists (this plan is the first artifact).
- `prompts/LEARNINGS.md` active cautions -> **USED**: #23 (per-function objdump identity — totals
  mislead), #37/#38 (`send_sync` has no reply matching; in-tree libc writes the reply over the
  request buffer → the PD answers with plain `ipc_send`, and the kernel drains solicited messages
  first), #22 (no pause-spins; bounded waits), #45 (freeze/measure, fresh release build), #31 (a
  history row per run), and the #361 deterministic fault-injector precedent (used for the S5 seam).
- Prior art read directly, as-is at `d78450912`: `syscall_handlers_process.cpp:75-132`,
  `syscall_handlers_tcb.cpp:86-126`, `scheduler.hpp:455-540/1487-1533`,
  `scheduler_registry.cpp:148-260`, `scheduler_admission.cpp:28-130`,
  `scheduler_integrity.cpp:151-195` (+ `validate_task_ptr` semantics),
  `task.hpp:455-520/690-700/1333`, `proc/proc_mgr_proxy.{hpp,cpp}` (whole),
  `proc/proc_wire.hpp` (whole), `entropy/entropy_srv.hpp:19-120`,
  `userspace/entropy-srv.c:1-70`, `task/boot_sdf.{hpp,cpp}` (role tables + all six accessors),
  `task/taskdefs.cpp:84-190/515-660/1010-1030`, `task/tcb_control.cpp:30-70`,
  `task/task.cpp:3081-3108`, `log/dmesg_catalog.hpp:60-102`, `services/shell.{hpp,cpp}`
  (`syncfault`/`entropyfault`), `nexios_config.h:655-800/1737-1760`,
  `libc/syscall.h:270-315/541-548`, `packaging/meson.build:86-147`,
  `docs/specs/{entropy-srv,sync-srv}.md`, `audits/plan-566.md` (full).

**Baseline facts that shape this plan (verified at `d78450912`):**

1. Syscall 77 is `Syscall::sys_set_affinity` (`syscall_handlers_process.cpp:80-93`); the body is
   resolve → `set_affinity_err` → 0/-1. Syscalls 78/79 (`get_affinity`, `times`) are read-only
   mechanism and are **not** touched (§3.5 names `read_times` as mechanism).
2. `set_affinity_err` (`scheduler_registry.cpp:182-260`) is the whole placement mechanism:
   `ENSURE(validate_task_ptr)` → `IrqGuard` → `quiesce_enter()` → `SchedulerLockGuard` →
   up-mask clamp (`affinity_allowed_mask`) → empty-mask→CPU0 warn → user-task→CPU0 (shared TSS) →
   running-on-another-CPU refusal → partitioned-EDF destination admission probe
   (`admission_check_cpu_locked`, Liu-Leyland) → dequeue/enqueue. It takes `scheduler_lock_` and
   must never block, so an IPC call can **not** live inside it (D2/S1-1).
3. `validate_task_ptr` is guarded by `ENSURE(...)` (`assert.hpp:48-54`: **panics in every
   build**, not just debug). A stale/freed TCB reaching `set_affinity_err` is a kernel panic, so a
   blocking RPC between target resolution and use is a new safety hazard (S5 / S1-2).
4. `sdf::PdRole` ends at `ENTROPY_SRV = 18`, `kPdRoleCount = ENTROPY_SRV + 1 = 19`
   (`boot_sdf.hpp:79-138`), anchored by two `static_assert`s in `tcb_control.cpp:58-65`. Six
   `sdf_*` accessors carry `switch`/`||`-chain arms (`sdf_row` :738, `sdf_zero_caps_allowed`
   :748, `sdf_policy_only` :763, `pd_owns_device` :954, `sdf_role_restart_class` :1061,
   `sdf_role_failsafe` :1100) — `-Wswitch` makes a missed arm a build failure.
5. The daemon boot table appends PD rows **after** `entropy-srv` (`taskdefs.cpp:565-579`) and
   before `supervisor` (:580); `server_params_valid` rejects `sdf_role > ENTROPY_SRV`
   (:651-656), so the ceiling moves in the same commit as the enum.
6. `CONFIG_MAX_TASKS = 64`, `CONFIG_MAX_CPUS = 8`, `CONFIG_MAX_DAEMONS = 16`,
   `CONFIG_IPC_MAX_MSG_SIZE = 64`, `CONFIG_IPC_FAST_PAYLOAD_BYTES = 48`
   (`nexios_config.h:58/64/212/222/228`). Several servers already default to 1 on DEBUG
   (sync-srv, proc-mgr, procfs-srv, wdog-mon), so a new enabled `SPORADIC_SERVER` row is a real
   slot consumer (S2-1) — measure, never assume.
7. Every existing affinity test drives the **mechanism** directly
   (`test_sched_affinity.cpp:205`, `test_smp_sched.cpp:440/448/482`, `test_cap_tcb.cpp` via
   syscall 99) and never calls `sys_set_affinity` from a user task (grep: 0 hits in
   `src/kernel/test`). Routing gated on `syscall_is_user_task()` therefore leaves every existing
   class green **unmodified** on both knob legs — that is the parity oracle (S4).
8. `userspace/*.c` is auto-discovered (`packaging/meson.build:86-147`) and kernel TUs by
   `find` (`src/meson.build`) — no build-system edit is needed for a new proxy TU or a new PD
   (verified in #566; re-verify with the artifact gate in GATES).
9. Nobody calls SET_AFFINITY from userspace today (`sys_set_affinity` exists in
   `libc/syscall.h:542` but has 0 userspace callers), so an ON leg can only be exercised by a
   QE-owned user test task.
10. `TaskControlBlock` exposes everything the verdict needs — `id` (:458), `parent_id` (:459),
    `cpu_affinity` (:474), `period_ticks` (:475), `generation` (:1333), `is_user_` (:695),
    `edf_exempt` (:511) — so class/parent data is kernel-collected *before* the RPC
    (pointer-free wire).

---

## DESIGN DECISIONS (justified, precede the steps)

**D1 — Split: the PD owns the placement *verdict* (envelope + cross-family authority + churn
budget); the kernel keeps the clamp chain, the admission arithmetic, the lock/quiesce windows and
the mutation.** §3.5/T-1 leave SET_AFFINITY a KEEP mechanism, so the PD can only own a *decision*.
The three things a PD can genuinely decide here, with no kernel data it cannot hold:
(a) **cross-family placement authority** — today any user task may re-pin *any* task id
(`sys_set_affinity` resolves any `arg0`); the PD decides whether a non-family owner may move a
target at all; (b) **per-class placement envelope** — the mask ceiling for a target class, the hook
#167 pinning will reuse (§7.1 "each row additionally carries a core-affinity mask", Q11-A);
(c) **per-owner churn budget** — affinity churn costs a dequeue + enqueue + migration + admission
recompute per move, an RT-perturbation vector, so bounding it per epoch is real policy.
Rejected alternatives: (i) the PD owning the *mask clamp* (up-mask, user→CPU0) — a PD that widened a
user task's mask onto CPU1 corrupts the shared TSS, i.e. SIL 3 regression, and the clamp is
`& up_mask`-arithmetic no policy can improve on; (ii) the PD owning the *admission bound* — see
D2; (iii) the PD generating the mask outright — that is (i) with extra RPC hops.

**D2 — The Liu-Leyland admission gate stays in the kernel, verbatim.**
`admission_check_cpu_locked` runs **inside** `scheduler_lock_` with IRQs off and is also called
by `add_task_err` (boot) and `balancer_tick` (tick) — both paths where an IPC can never be
issued (blocking IPC under the scheduler lock is a deadlock; from the tick it is an
unbounded-latency path). It is also the *safety* gate that keeps the system schedulable: a
compromised or buggy policy PD that could raise the bound would make the system miss deadlines by
construction. §3.5 keeps it mechanism ("`set_affinity_err` (admission probe)"), and a certified
bound table does not belong behind an RPC. Consequence: the PD verdict is a **prefix** to the
mechanism call, never a replacement for it.

**D3 — Read paths take no RPC.** 78 `GET_AFFINITY` and 79 `TIMES` are KEEP and pure mechanism
(no policy input). An RPC per read would put a blocking IPC on the accounting path that
`deadline`/`core_sched`/`hrT` measure, with zero policy value. Untouched on both legs.

**D4 — Routing seam is syscall 77 only, user-task callers only, self-leg excluded.** Syscall 99
`TCB_CONFIGURE` also reaches `set_affinity_err` (`syscall_handlers_tcb.cpp:114-124`), but it is
the **cap-gated administrator** path (N1, TcbCap + Q9). A policy PD must not be able to overrule a
capability holder's instruction (authority inversion), and the field-mask apply order would risk
partial application across independent fields (`audits/design-review-557-code-r1.md` S3). 99 stays
kernel mechanism — documented non-goal, follow-up issue if the owner wants it routed (Q2).
Kernel-task callers (test harness, balancer, boot, drivers) never enter the proxy, so no kernel path
can ever block on IPC to a user PD.

**D5 — Verdict contract is restrictive-only and fail-monotone (the F13 D3 analogue).** The PD
returns a 64-bit `granted_mask` envelope; the kernel computes
`effective = requested & granted_mask` and then runs the **unchanged** clamp chain. Therefore a
hostile/garbage PD cannot widen anything (the kernel clamp still applies), cannot observe or corrupt
task state (pointer-free wire), and its worst case is *refusing* a placement change. A deliberate
deny is `granted_mask == 0` (or an empty intersection) plus a typed reason.
`granted_mask == ~0ULL` means "no narrowing" and makes the ON leg **syscall-result-identical** to
the OFF leg: the same return values and the same `cpu_affinity` transitions. What still differs by
design is proxy-internal — the `PlaceStats` counters and the rate-limited `DAEMON+32` row (F6-b).

**D6 — Fail contract (FALLBACK-1..3, the #566 tri-state).**
1. `ENFORCE=0` (shipped default): a deny, an empty intersection, an RPC bound expiry, an
   unreachable PD **or a reply that fails identity validation** all fall back to the **kernel leg
   verbatim** (requested mask, unchanged path), counted + dmesg +32. The shipped PD's default table
   grants `~0ULL` for in-family placements and denies only cross-family, so at ENFORCE=0 the ON leg
   is **syscall-result-identical** to OFF (same returns, same `cpu_affinity` transitions; only the
   proxy counters and the rate-limited `DAEMON+32` differ). The identity-mismatch leg is fail-open
   **at ENFORCE=1 too** (F4): a forged or stale reply is never a verdict.
2. `ENFORCE=1` with the PD live: a deny fails the call with the frozen `SYS_ERR_GENERIC_FAIL` —
   the same code the OFF leg already returns for an admission denial
   (`syscall_handlers_process.cpp:90-92`), so the ABI does not change; counted +33.
3. `ENFORCE=1` with the PD **unreachable** still falls back to the kernel leg — SET_AFFINITY may
   never brick (an RT system must be able to move a task while its policy service is down; the PD is
   Restartable, not Critical).

**D7 — Knob shape: master + ENFORCE + bounds, all 0 at first, `#if`-only, no runtime branch.**
Exactly the `CONFIG_SHM_MGR` / `CONFIG_ENTROPY_SRV` pair shape.

---

## AFFECTED FILES

- `src/kernel/nexios_config.h` — new block after the entropy block (:800, before the timer/driver-PD
  blocks): `CONFIG_SCHED_POLICY_SRV` (0), `_ENFORCE` (0), `_RPC_TIMEOUT_TICKS` (5000),
  `_MAX_OWNERS` (`CONFIG_MAX_TASKS`), `_OWNER_MOVE_BUDGET` (64), `_MAX_CLASSES` (4),
  `_FAULT_INJECT` (0), each in the sync-srv/shm-mgr doc-comment form ("0 = kernel placement path
  (shipped default; bit-identical behaviour). 1 = sched-policy PD serves the placement verdict; the
  kernel keeps the clamp chain, the admission arithmetic and the mutation. All sched-policy kernel
  code is `#if CONFIG_SCHED_POLICY_SRV`-guarded (empty TUs when 0); no runtime `if` on this
  knob."); paired `#ifndef` + value `#error` checks inserted after :1760 (the entropy validator
  group); comment carries the exact ON builddir recipe.
- `src/kernel/task/boot_sdf.hpp` — append `PdRole::SCHED_POLICY_SRV = 19` after `ENTROPY_SRV`
  (:98); extend the role doc block (:75-78, :126-135); `kPdRoleCount = SCHED_POLICY_SRV + 1`;
  `static_assert(kPdRoleCount == 20)`.
- `src/kernel/task/boot_sdf.cpp` — (a) `sdf_row` arm `SCHED_POLICY_SRV -> 0` (policy-only, empty
  set by structural rule); (b) `sdf_zero_caps_allowed` + (c) `sdf_policy_only` + (d)
  `pd_owns_device` false group + (e) `sdf_role_restart_class -> Restartable` ("Q12 critical set is
  supervisor + mem-mgr only") + (f) `sdf_role_failsafe -> bit_out = 1`; (g) the
  `NEXIOS_SDF_COMPOSE_ENABLED` macro list (:6-13) gains the knob.
- `src/kernel/task/tcb_control.cpp` — INV-ADM-15(c) tripwires (:58-65):
  `ENTROPY_SRV + 1 == kPdRoleCount` -> `SCHED_POLICY_SRV + 1 == kPdRoleCount`, literal `19` ->
  `20`, plus a `#568 revisit` comment recording that the gate stays property-based (no Untyped
  possession, no SUPERVISOR scope, no role list).
- `src/kernel/task/taskdefs.cpp` — guarded include; `pd_rebind_role` macro list (:90-93) and the
  SDF compose call gate (:1021-1027) gain the knob; the restart triple
  `pd_restart_sched_policy_srv` (rebind role + `sched_policy_srv::on_restart(pid)`, sync-srv shape
  :154-162); the `TaskDef` row appended **after** `entropy-srv` (:578) and **before**
  `supervisor` (:580); `server_params_valid` ceiling (:651-656) -> `SCHED_POLICY_SRV`.
- `src/kernel/task/sched_policy_srv.hpp` (**new**, whole body `#if CONFIG_SCHED_POLICY_SRV`) —
  `SchedPolicyOp` (BIND/LOOPBACK/PLACE/OWNER_DEAD/QUERY), `struct SchedPolicyRpc` (48 B + pinned
  `static_assert`s), `kSchedPolicyWireVersion = 1`, `SchedPolicyClass`
  (USER/KERNEL_RT/KERNEL/PD), `SchedPolicyReason` (NONE/CROSS_FAMILY/BUDGET/ENVELOPE/WIRE),
  `enum class PlaceVerdict { ADMIT, KERNEL, DENY }`, `PlaceStats`, the API
  (`set_pid`/`get_pid`/`get_generation`/`alive`/`epoch`/`on_restart`/`note_dead_owner`/
  `is_self`/`place`/`snapshot_reset`/`stats`/`stats_reset`), the FALLBACK-1..3 contract
  block verbatim, and the `CONFIG_SCHED_POLICY_SRV_FAULT_INJECT` seam
  (`force_stale_target(bool)`) marked TEST-ONLY.
- `src/kernel/task/sched_policy_srv.cpp` (**new**, whole TU `#if CONFIG_SCHED_POLICY_SRV`) —
  generation-tagged PID cell, epoch, tombstone ring (`CONFIG_SCHED_POLICY_SRV_MAX_OWNERS`),
  `rpc()` (bounded `send_sync_bounded_err` + reply-identity validation), `place()` (verdict
  bits), `note_dead_owner()`, `on_restart()`, `snapshot_reset()`, counters, rate-limited
  dmesg. Empty TU at knob 0 (no symbols).
- `src/kernel/syscall/syscall_handlers_process.cpp` — guarded include + the `#if`-split in
  `sys_set_affinity` (:80-93) only: the routing block plus the post-RPC re-resolve in the `#if`
  arm, the current two lines verbatim in the `#else` arm. 78/79 untouched.
- `src/kernel/task/task.cpp` — death-funnel latch after the entropy latch (:3099-3107):
  `#if CONFIG_SCHED_POLICY_SRV` `note_dead_owner(id, generation)` `#endif` (lock-free, no IPC,
  no lock, no dmesg) + guarded include.
- `src/kernel/log/dmesg_catalog.hpp` — append after `DAEMON + 30` (:100): `+31` WARN
  "Sched-policy: place RPC bound expired", `+32` WARN "Sched-policy: placement fallback (kernel
  mechanism)", `+33` WARN "Sched-policy: placement denied", `+34` WARN "Sched-policy:
  owner-death notice refused (retained)". Ascending + unique (`catalog_table_valid`).
- `src/services/shell.hpp` + `src/services/shell.cpp` — `cmd_schedfault` (double-guarded
  `CONFIG_SCHED_POLICY_SRV_FAULT_INJECT && CONFIG_SCHED_POLICY_SRV`, declaration after :136, body
  after :2700) + registration `"schedfault"` beside `entropyfault` (:397). Verbatim
  `syncfault` shape (`daemon::terminate("sched-policy")`). Dev-owned (`src/services/`),
  compiled out by default.
- `userspace/sched-policy.c` (**new**) — the PD. Auto-discovered by the `userspace/*.c` glob,
  auto-staged as `bin/sched-policy.c.elf`; no build-system edit, all three arches.
- `docs/specs/sched-policy-srv.md` (**new**) — scope/non-goals, the D1/D2 split, wire table, ops,
  bounds, FALLBACK-1..3, owner death/restart/epoch, churn policy, OFF/ON parity table, knobs,
  `schedfault` drill, pre-flip status, step-b pointer.
- `docs/specs/microkernel-transition.md` — §3.2 T-1 rows 77/78/79 status text (:180-182: "KEEP
  mechanism; placement policy -> sched-policy srv (proxy landed, knob 0; flip at M15)"); §3.5
  (:228-234) record the F15 landing + the D1/D2 split; §7.1 (:466-469) role list 19 -> 20; §8.10
  (:966-968) record the F15 landing; §13.3 contract row (`srv_sched_policy`), §13.4 class list
  (`sched_policy_srv`, `sched_policy_live`); §14 M15 row (:1203) and §15 F15 row (:1231).
- `audits/plan-568.md` — this plan.
- **QE / `testbed` only (dev writes none):** `src/kernel/test/test_sched_policy_srv.cpp` (class
  `sched_policy_srv`), `src/kernel/test/test_sched_policy_live.cpp` (class
  `sched_policy_live`), `test_registry.cpp` class rows, `test_expected_counts.hpp` rows,
  `tools/test-policy.tsv` rows, `src/kernel/test/sched-testhistory.txt` (existing file, prefix
  `sched`, via `test_history.py auto:<class>`), and
  `tools/meson/tests/test_sched_policy_wire_parity.py` + its `tests/meson.build` host row.

---

## INVARIANTS & CONCURRENCY BOUNDARIES

- **S1 OFF-leg identity (compile-time only).** Every production edit is inside
  `#if CONFIG_SCHED_POLICY_SRV` / `#if CONFIG_SCHED_POLICY_SRV_ENFORCE`; both defaults are 0. No
  runtime `if` on any knob. Gate: per-function `.text` identity (LEARNINGS #23 — totals mislead)
  against `d78450912`, split on `^[0-9a-f]+ <.*>:`. **Must be identical:**
  `Syscall::sys_set_affinity`, `Syscall::sys_get_affinity`, `Syscall::sys_times`,
  `Scheduler::set_affinity_err`, `Scheduler::set_affinity`, `Scheduler::get_affinity`,
  `Scheduler::read_times`, `Scheduler::queue_target`,
  `Scheduler::is_current_on_any_cpu`, `admission_check_cpu_locked` and every function outside the
  SDF role-table accessors. **Explicitly exempted (arm-additive, the #566 plan-audit correction):**
  the six `sdf_*` accessors (`sdf_row`, `sdf_zero_caps_allowed`, `sdf_policy_only`,
  `pd_owns_device`, `sdf_role_restart_class`, `sdf_role_failsafe`) and the `constexpr`
  `server_params_valid`. **Additive data only:** one enum value, two `static_assert` moves, three
  `dmesg_catalog` rows, the `#if`-guarded `TaskDef` row (absent at 0) and the
  `bin/sched-policy.c.elf` artifact (glob-built, staged, never linked into the kernel, no
  `TaskDef` consumer at knob 0). **Symbol-set identity of the release ELF as a whole is the
  host-side home of the "no sched-policy symbol exists at knob 0" assertion** (F5): the gate fails
  if `bin/sched-policy.c.elf` contributes any symbol to the kernel link, or if
  `sched_policy_srv::*` / `pd_restart_sched_policy_srv` appear in `nm` of the OFF ELF. An
  in-kernel weak-alias probe is **declined**: it would add a symbol to the very OFF link whose
  identity it is meant to support.
- **S2 Zero mechanism edits.** `set_affinity_err`'s body, signature and error set are unchanged;
  the routing seam is at the **call site** (D1/D2). No new scheduler error code is added (codes
  15..28 are dmesg offsets per `scheduler_errors.hpp:46-48`). The proxy's typed reason lives in the
  wire reply and the proxy counters; the syscall ABI keeps returning the frozen
  `SYS_ERR_GENERIC_FAIL`/0 exactly as today.
- **S3 No RPC under the scheduler lock, inside a quiesce window, or with IRQs disabled.** The proxy
  is called from the syscall handler **above** `set_affinity_err` (which takes the
  `IrqGuard`/quiesce/`SchedulerLockGuard` itself). Audit-grep the new TU: no
  `SchedulerLockGuard`, no `IrqGuard`, no `quiesce_enter`, no `scheduler_lock_` mention. The
  caller holds no kernel lock while parked (same class as GETRANDOM under F13).
- **S4 Routing surface.** Routing requires `syscall_is_user_task() && !is_self()`. Kernel tasks,
  the boot/idle/reaper paths, the balancer, `set_affinity_err`'s direct callers, syscall 99 and the
  PD itself never enter the proxy (D4).
- **S5 Target liveness across the RPC (S1).** The pre-RPC `id`/`generation` are captured; after
  the RPC the target is **re-resolved** (`find_task(arg0)`, or `syscall_task()` for
  `arg0 == 0`) and **must satisfy the full S7 liveness predicate**, not just null+generation:
  `t != nullptr && t->state != TaskState::TERMINATED && t->state != TaskState::REAPED &&
  t->generation == captured_generation`. Any failing conjunct -> frozen
  `SYS_ERR_GENERIC_FAIL`, **no mutation**, `stats().stale_target++`. The pre-RPC pointer is never
  passed to `set_affinity_err` after the RPC (its `ENSURE(validate_task_ptr)` panics on a freed
  TCB — baseline fact 3).
  *Why the state conjunct is not optional even though it traces benign* (audit F1; kept as context):
  a corpse keeps id, slot, magic and generation, so null+generation alone **passes** the check;
  mutation is serialized under `scheduler_lock_` and the enqueue tail is `state == READY`-gated
  (`scheduler_registry.cpp:272-277`), so nothing is resurrected and no panic occurs — the residual
  is a silent `cpu_affinity` write to a dead TCB plus a wasted admission probe. That is a silent
  mechanism-on-dead-object step inside the mitigation for an S1-class hazard, so the conjunct is
  enforced and pinned (`sps_dead_target_zombie`).
- **S6 Bounded RPC (INV-MK-3).** At most **one** `IPC::send_sync_bounded_err` per SET_AFFINITY,
  `CONFIG_SCHED_POLICY_SRV_RPC_TIMEOUT_TICKS` (5000, the Q5 interim guard), single attempt, typed
  fail-closed past the bound + rate-limited `DAEMON+31`. Reply identity fully validated:
  `sender_id == pid`, `data_size == sizeof(SchedPolicyRpc)`, `epoch`, `owner_id`,
  `owner_gen`, `target_id`, `target_gen`, `op` echo. A mismatch (including a reply carrying a
  *newer* `epoch` than the request — the in-flight PD-restart case) is dropped by the caller and
  counted, **never consumed as a verdict**; its disposition is `fallback++` + `DAEMON+32` ->
  **`KERNEL`**, i.e. fail-open to the certified mechanism **even at ENFORCE=1** (F4). The caller
  drains solicited messages first (LEARNINGS #37).
- **S7 Generation-tagged PID cell (§12.2).** `set_pid()` captures `find_task(pid)->generation`;
  `alive()` requires `find_task` **and** `state != TERMINATED/REAPED` **and** the generation
  match. A recycled id can never be addressed; a stale/zero cell fails closed to the kernel leg.
  The same three-conjunct predicate is applied to the **target** after the RPC (S5) — one predicate,
  two call sites, no second definition.
- **S8 Teardown is lock-free and IPC-free.** `note_dead_owner()` runs inside
  `TaskControlBlock::cleanup()`: an atomic ring append + counter, no lock, no IPC, no dmesg
  (identical in shape to the timer-/sync-/shm-/entropy-srv latches directly above it). The drain is
  piggybacked on the next `place()` as one-way `NONBLOCK` `OWNER_DEAD` messages. A refused send
  (PD queue full) does **not** lose the notice: the ring count is reset **only over the accepted
  prefix**, the remainder stays latched for the next drain, and `stats().owner_dead_refused` +
  `DAEMON+34` record the refusal (F3).
- **S9 Restrictive-only / fail-monotone (D5).** The kernel applies `requested & granted_mask` and
  then the unchanged clamp chain. There is no path where a PD reply widens a mask, skips the up-mask
  clamp, places a user task off CPU0, or bypasses the admission probe. A PD reply can only remove a
  placement change, never add authority.
- **S10 Zero RT allocation.** Proxy: stack-only + file-static counters (no PMM, no BufferPool, no
  kernel heap). PD: static owner table (64) + a compiled-in envelope table (4 classes); no
  `malloc`, no `new`, no locks, single loop, static reply buffer.
- **S11 Atomics only (§11.6).** `g_pid`, `g_gen`, `g_epoch`, the tombstone ring index and every
  counter: `__atomic_*` on every side, release/acquire on publish. No mixed plain/atomic access.
  Wide ids are guarded: an `id > 0xFFFFFFFF` fails closed to the kernel leg rather than truncating
  into the wire (the wire carries `u32` ids, the `proc_wire` precedent).
- **S12 Cross-arch by construction.** Shared C++/C only: no arch conditional, no asm, no SIMD, no
  cache-line assumption, no hardcoded CPU count or mask constant (the up-mask is read **in the
  kernel** by the file-static `sched_up_cpus()` — `scheduler_registry.cpp:158-164`, wrapped by the
  public `Scheduler::up_cpu_count()` at `:352-353` — and never in the PD). All three arches build, link,
  stage `bin/sched-policy.c.elf` and run the gates in this cycle.
- **S13 Test sanctity.** Dev writes **zero** files under `src/kernel/test/`, `test_isolate.*`,
  `test_registry.cpp`, `test_expected_counts.hpp`, `tools/test-policy.tsv`. The new classes are
  QE-owned on `testbed`.
- **S14 SDF demand unchanged in the default config.** The SCHED_POLICY_SRV row is the empty set
  (0 caps), Restartable, fail-safe bit declared, `kPdRoleCount = 20` with both tripwires moved;
  `sdf_check_composition` sums (`declared_untyped`/`declared_watches` = 0) stay within the §7.3
  bounds. The knob-gated `TaskDef` row is the only daemon-slot consumer.

---

## STEP-BY-STEP CHANGES

**Commit 1 — structure at knob 0 (no executable behaviour).**

1. `src/kernel/nexios_config.h`. After the entropy block (after `:800`) insert, verbatim in the
   sync-srv/shm-mgr comment form: `CONFIG_SCHED_POLICY_SRV` (0),
   `CONFIG_SCHED_POLICY_SRV_ENFORCE` (0), `CONFIG_SCHED_POLICY_SRV_RPC_TIMEOUT_TICKS` (5000),
   `CONFIG_SCHED_POLICY_SRV_MAX_OWNERS` (`CONFIG_MAX_TASKS`),
   `CONFIG_SCHED_POLICY_SRV_OWNER_MOVE_BUDGET` (64), `CONFIG_SCHED_POLICY_SRV_MAX_CLASSES` (4),
   `CONFIG_SCHED_POLICY_SRV_FAULT_INJECT` (0). After the entropy validator group (after `:1760`)
   add the checks: `SRV` in {0,1}; `ENFORCE` in {0,1}; `ENFORCE && !SRV` -> `#error`;
   `RPC_TIMEOUT_TICKS >= 1`; `MAX_OWNERS >= CONFIG_MAX_TASKS`; `OWNER_MOVE_BUDGET >= 1` and
   `<= 65535`; `MAX_CLASSES == 4` (the wire enum is pinned); `FAULT_INJECT` in {0,1} and
   requires `SRV`. The ON recipe in the comment:
   `meson setup build/meson-<arch>-schedpol --cross-file cross/<arch>-elf.txt -Darch=<arch> "-Dconfig_defs=-DCONFIG_SCHED_POLICY_SRV=1"`
   (ENFORCE leg adds `-DCONFIG_SCHED_POLICY_SRV_ENFORCE=1`; never reconfigure
   `build/meson-<arch>`).
2. `src/kernel/task/boot_sdf.hpp`: `PdRole::SCHED_POLICY_SRV = 19` (comment: "Placement-policy
   PD (issue #568, F15; verdict only — §3.5 keeps the mechanism in the kernel)"),
   `kPdRoleCount = SCHED_POLICY_SRV + 1`,
   `static_assert(kPdRoleCount == 20, "PdRole grew - revisit role tables")`, doc blocks updated
   (append-last discipline keeps `+1` truncation-safe).
3. `src/kernel/task/boot_sdf.cpp`: (a) `sdf_row`: `case PdRole::SCHED_POLICY_SRV: return 0;`
   with the rationale ("placement verdict only: envelope + cross-family authority + churn budget live
   in the PD static tables; the clamp chain, the admission arithmetic and the mutation are kernel
   mechanism (§3.5); the row is the empty set by structural rule"); (b) `sdf_zero_caps_allowed`
   and (c) `sdf_policy_only` gain the role; (d) `pd_owns_device` adds it to the `return false`
   group; (e) `sdf_role_restart_class` -> Restartable ("Q12 critical set is supervisor + mem-mgr
   only" — a policy PD must never be Critical, D6-3); (f) `sdf_role_failsafe` ->
   `bit_out = 1; return true;`; (g) the `NEXIOS_SDF_COMPOSE_ENABLED` macro list (:6-13) gains
   `CONFIG_SCHED_POLICY_SRV`. The `-Wswitch` on `PdRole` turns a missed arm into a build
   failure.
4. `src/kernel/task/tcb_control.cpp`:
   `static_cast<uint64_t>(sdf::PdRole::SCHED_POLICY_SRV) + 1 == sdf::kPdRoleCount`; second anchor
   literal `20`; `#568 revisit` comment (property-based gate: no Untyped possession, no
   SUPERVISOR scope, no role list — the PD is a plain user task).
5. `src/kernel/task/taskdefs.cpp` (structure only): `#if CONFIG_SCHED_POLICY_SRV`
   `void pd_restart_sched_policy_srv(uint64_t pid) { pd_rebind_role(sdf::PdRole::SCHED_POLICY_SRV,
   pid); kernel::sched::sched_policy_srv::on_restart(pid); }` `#endif` in the sync-srv shape
   (:154-162); the `TaskDef` row inserted after `entropy-srv` (:578) and before `supervisor`
   (:580): `{"sched-policy", TaskType::SPORADIC_SERVER, true, nullptr,
   "bin/sched-policy.c.elf", 20, 10, 0, 1, 10, 0, "sched-policy",
   kernel::sched::sched_policy_srv::set_pid, kernel::sched::sched_policy_srv::get_pid, 1, 0, false,
   ServerMode::SPORADIC, pd_restart_sched_policy_srv,
   static_cast<uint64_t>(sdf::PdRole::SCHED_POLICY_SRV)}`; the guarded include (:34 area); the
   `pd_rebind_role` macro list (:90-93); the SDF compose call gate (:1021-1027); the
   `server_params_valid` ceiling (:651-656). Comment: appended, never inserted (earlier PIDs
   stable); the row is the only spawn gate and it is knob-guarded.
6. `src/kernel/log/dmesg_catalog.hpp`: the four `DAEMON+31/32/33/34` rows from AFFECTED FILES,
   ascending, unique (1-in-64 rate-limited at the call sites).

**Commit 2 — kernel proxy + routing at knob 0 (empty TU when off).**

7. `src/kernel/task/sched_policy_srv.hpp` (new). `#pragma once`, project file-header block,
   includes `<types.hpp>` + `<kernel/nexios_config.h>`; whole body
   `#if CONFIG_SCHED_POLICY_SRV`; namespace `kernel::sched::sched_policy_srv` (verify
   `kernel::sched` is unused — grep `namespace sched`; `sched_admission`/`sched_verify` are
   separate namespaces). Content:
   `enum class SchedPolicyOp : uint8_t { BIND = 0, LOOPBACK = 1, PLACE = 2, OWNER_DEAD = 3, QUERY = 4 };`
   `inline constexpr uint32_t kSchedPolicyWireVersion = 1;`
   `enum class SchedPolicyClass : uint8_t { USER = 0, KERNEL_RT = 1, KERNEL = 2, PD = 3 };`
   `enum class SchedPolicyReason : uint8_t { NONE = 0, CROSS_FAMILY = 1, BUDGET = 2, ENVELOPE = 3, WIRE = 4 };`
   `struct SchedPolicyRpc { uint8_t op; uint8_t flags; uint16_t rsvd; uint32_t epoch;
   uint32_t owner_id; uint32_t owner_gen; uint32_t target_id; uint32_t target_gen;
   uint32_t target_parent; uint8_t target_class; uint8_t deny_reason; int16_t status;
   uint64_t requested_mask; uint64_t granted_mask; };` with
   `static_assert(sizeof(SchedPolicyRpc) == 48)`,
   `static_assert(__builtin_offsetof(SchedPolicyRpc, requested_mask) == 32)`,
   `static_assert(__builtin_offsetof(SchedPolicyRpc, granted_mask) == 40)`,
   `static_assert(sizeof(SchedPolicyRpc) <= CONFIG_IPC_MAX_MSG_SIZE)`;
   `enum class PlaceVerdict : uint8_t { ADMIT = 0, KERNEL = 1, DENY = 2 };`;
   `struct PlaceStats { uint64_t place_rpc; uint64_t admitted; uint64_t narrowed; uint64_t deny;
   uint64_t fallback; uint64_t rpc_timeout; uint64_t self_leg; uint64_t stale_target;
   uint64_t owner_dead_sent; uint64_t owner_dead_refused; uint64_t tombstone_drops; };`; the API declarations; the
   FALLBACK-1..3 contract verbatim; the TEST-ONLY seams `force_stale_target(bool)` and
   `force_dead_target(bool)` (+ their read-back predicates) under
   `#if CONFIG_SCHED_POLICY_SRV_FAULT_INJECT`.
8. `src/kernel/task/sched_policy_srv.cpp` (new). Whole TU `#if CONFIG_SCHED_POLICY_SRV`;
   anonymous-namespace statics (file-owned like `sync_srv`/`shm_mgr`/`entropy_srv`, no
   `global_state.cpp` entry): `g_pid = 0`, `g_gen = 0`, `g_epoch = 1`,
   `g_tombstones[CONFIG_SCHED_POLICY_SRV_MAX_OWNERS]`, `g_tombstone_count`,
   `g_tombstone_drops`, `g_drops_reported`, one rate-limit counter, the `PlaceStats` counters
   and the fault-inject cell. Functions:
   (a) `set_pid(pid)` captures `find_task(pid)->generation` (0 when absent) with release stores;
   `get_pid`/`get_generation`/`epoch` acquire loads; `alive()` = pid != 0 &&
   `find_task` && `state != TERMINATED && state != REAPED` && generation match;
   (b) `is_self()` = `current_task()` non-null && pid != 0 && `cur->id == get_pid()`;
   (c) `class_of(target)` (file-static, pure): `is_user_` ? USER : (periodic ? KERNEL_RT :
   KERNEL)`, with the `KERNEL` -> `PD` refinement applied only if a reliable daemon predicate
   exists at implementation time (a task carrying an SDF role); otherwise the three-class form ships
   and `SchedPolicyClass::PD` stays reserved-but-unused (documented in the spec, asserted by
   `MAX_CLASSES == 4`);
   (d) `rpc(req, reply)`: false on `pid == 0 || !alive()`, `cur == nullptr`, or
   `cur->id == pid`; `msg.type = req.op`; `__builtin_memcpy(msg.data, &req, sizeof(req))`;
   `msg.data_size = sizeof(req)`; `IPC::send_sync_bounded_err(pid, msg, raw,
   CONFIG_SCHED_POLICY_SRV_RPC_TIMEOUT_TICKS)`; `IPC_ERR_TIMEOUT` -> `+31` WARN (rate-limited)
   + false; then `raw.sender_id == pid`, `raw.data_size == sizeof(reply)`, memcpy, and identity
   checks `reply.epoch == epoch() && reply.owner_id == req.owner_id &&
   reply.owner_gen == req.owner_gen && reply.target_id == req.target_id &&
   reply.target_gen == req.target_gen && reply.op == req.op`. Every `false` return —
   no-server, bound expiry **or identity mismatch** (including a reply whose `epoch` is newer than
   the request) — is mapped by `place()` to `fallback++` + `+32` -> `KERNEL`; a mismatch is never a
   verdict, so this leg is fail-open **even at ENFORCE=1** (F4);
   (e) `drain_tombstones()`: one-way `IPC::send(pid, msg, IpcFlags::NONBLOCK)` per latched
   `(id, gen)` with `op = OWNER_DEAD`, bounded by the ring size; on a refused send **stop** and
   reset the count **only over the accepted prefix** (the refused remainder stays latched for the
   next drain), `owner_dead_refused++` + rate-limited `+34` (one-way, so no guard is burned);
   (f) `note_dead_owner(id, gen)`: lock-free ring append (`__atomic` load/store, relaxed),
   overflow -> `g_tombstone_drops++;`;
   (g) `on_restart(pid)`: `set_pid(pid)`, `__atomic_fetch_add(&g_epoch, 1)`, clear the
   tombstone count;
   (h) `place(target, requested_mask, mask_out)`: `cur == nullptr` -> `KERNEL`;
   `pid == 0 || !alive()` -> `fallback++` + `+32` (1-in-64) -> `KERNEL`; `cur->id == pid` ->
   `self_leg++` -> `KERNEL`; ids above 32 bits -> `fallback++` -> `KERNEL` (S11); else build
   `PLACE` (`requested_mask`, `target_class`, owner/target id+gen, `target_parent`),
   `drain_tombstones()`, `rpc()`; on any `rpc()` failure — no-server, bound expiry, or
   reply-identity mismatch (F4) -> `fallback++` + `+32` -> `KERNEL`; on
   `reply.status != 0` -> `deny++` + `+33` then
   `return CONFIG_SCHED_POLICY_SRV_ENFORCE ? DENY : KERNEL`; else
   `mask = requested_mask & reply.granted_mask`; `mask == 0` -> `deny++` + `+33` then the same
   tri-state return; `mask == requested_mask` -> `admitted++`; otherwise `narrowed++`;
   `mask_out = mask; return ADMIT`;
   (i) `snapshot_reset()`: pid 0, gen 0, epoch 1, tombstone ring + counters + rate-limit counters
   zeroed (the TU state is `.bss` and not snapshot-restored, so every `sched_policy_live` body
   calls it at entry — cap-broker/shm-mgr/entropy precedent);
   (j) `stats()`/`stats_reset()`; the fault-inject seam accessors. No lock is taken; the dmesg
   push is the existing lock-free ring.
9. `src/kernel/syscall/syscall_handlers_process.cpp`: guarded include
   (`<kernel/task/sched_policy_srv.hpp>`). Keep the `validate_id`/`find_task` prologue (:83-87)
   verbatim and unmoved, then replace the single
   `if (Scheduler::set_affinity_err(*t, arg1) != ...)` pair (:90-92) with:

```cpp
#if CONFIG_SCHED_POLICY_SRV
    uint32_t target_generation = t->generation;
    uint64_t effective_mask = arg1;
    if (syscall_is_user_task() &&
        !kernel::sched::sched_policy_srv::is_self()) {
        const auto verdict = kernel::sched::sched_policy_srv::place(
            *t, arg1, effective_mask);
        if (verdict == kernel::sched::sched_policy_srv::PlaceVerdict::DENY)
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
        if (verdict == kernel::sched::sched_policy_srv::PlaceVerdict::KERNEL)
            effective_mask = arg1;
        // S5: the RPC parked this task; the target may have died and been
        // reaped. Re-resolve and require the FULL S7 liveness predicate.
        t = (arg0 == 0) ? syscall_task() : Scheduler::find_task(arg0);
        if (t == nullptr || t->state == TaskState::TERMINATED ||
            t->state == TaskState::REAPED ||
            t->generation != target_generation)
            return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
    }
    if (Scheduler::set_affinity_err(*t, effective_mask) !=
        errors::SCHED_ERR_OK)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
#else
    if (Scheduler::set_affinity_err(*t, arg1) != errors::SCHED_ERR_OK)
        return static_cast<uint64_t>(errors::SYS_ERR_GENERIC_FAIL);
#endif
    return static_cast<uint64_t>(errors::SYS_ERR_OK);
```

   The `#else` arm is the current two lines + return, character-for-character, so the knob-0
   function is byte-identical. 78/79 and the rest of the TU are untouched. The re-resolve block is
   the only place the handler reads `TaskState`; the TU already includes `task.hpp` (:33), so no new
   include and no new dependency is introduced.
10. `src/kernel/task/task.cpp`: guarded include + latch after the entropy latch (:3099-3107), in
    the exact shape of the four latches directly above it —
    `sched::sched_policy_srv::note_dead_owner(static_cast<uint32_t>(id), generation)` — with a
    comment naming the consequence ("a dead owner's churn-budget row returns to the pool; the next
    place for a recycled id starts from a clean budget"). The `static_cast` is the same truncation
    the timer-/sync-/shm-/entropy-srv latches already perform: `id` is a task-table index
    (`< CONFIG_MAX_TASKS`), and a wider id is failed closed at the S11 wire guard before it can
    reach the proxy.
11. `src/services/shell.hpp` / `src/services/shell.cpp`: `cmd_schedfault` + registration,
    verbatim `syncfault` shape, double guard, absent from default builddirs.

**Commit 3 — the PD + docs at knob 0.**

12. `userspace/sched-policy.c` (new). Style of `userspace/entropy-srv.c`: includes only
    `<stdint.h> <unistd.h> <string.h> <syscall.h> <ipc.h>`; header comment stating the protocol,
    that the PD is verdict-only (D1/D2), and that it never sees a kernel pointer or a caller
    address. Compile-time shape mirrors (`char check_x[N ? 1 : -1]` trick):
    `SCHED_POLICY_WIRE_VERSION 1`, `SCHED_POLICY_MAX_OWNERS 64`,
    `SCHED_POLICY_MAX_CLASSES 4`, `SCHED_POLICY_OWNER_MOVE_BUDGET 64`,
    `SCHED_POLICY_CLASS_{USER,KERNEL_RT,KERNEL,PD} 0..3`,
    `SCHED_POLICY_OP_{BIND,LOOPBACK,PLACE,OWNER_DEAD,QUERY} 0..4`,
    `SCHED_POLICY_REASON_{NONE,CROSS_FAMILY,BUDGET,ENVELOPE,WIRE} 0..4`, negative errnos
    `-EINVAL` (22) / `-EAGAIN` (11) / `-EDQUOT` (122) / `-EPROTO` (71) / `-ENOSYS` (38) /
    `-EIO` (5); `struct sched_policy_rpc` byte-identical to the kernel struct (same
    order/widths; 48 B, asserted). Static state: `g_owners[SCHED_POLICY_MAX_OWNERS]` =
    {id, gen, moves}, `g_epoch = 1`, and the **compiled-in policy table**:

```c
/* Class envelope: the mask ceiling the class may be placed within.
 * USER = CPU0 only (mirrors the shared-TSS rule the kernel also
 * enforces; declaring it here makes the policy explicit and lets a
 * future policy narrow it further). */
static const unsigned long long kEnvelope[4] = {
    0x1ULL,        /* USER      */
    ~0ULL,         /* KERNEL_RT */
    ~0ULL,         /* KERNEL    */
    ~0ULL          /* PD        */
};
/* Cross-family placement (owner != target && owner != target parent)
 * is denied outright: today any user task may re-pin any task id. */
#define SCHED_POLICY_CROSS_ALLOWED 0
```

    `main()`: init tables, `ipc_send(1, MSG_DAEMON_READY, NULL, 0, 0)`, then
    `for (;;) { int rc = ipc_recv_timeout(rbuf, 64, 0); ... }`; `rc < 0` -> continue (transport
    error: no reply); `(unsigned long)rc != req.op` -> continue (torn/stale payload guard); adopt a
    **newer** `req.epoch` (never rewind) by wiping the owner table; then dispatch:
    **BIND** (`arg0 != SCHED_POLICY_WIRE_VERSION` -> `-EPROTO`; reply echoes the version);
    **PLACE** (reject `target_class >= SCHED_POLICY_MAX_CLASSES` -> `-EPROTO`; find/create the
    `(owner_id, owner_gen)` row, table full -> `-EAGAIN`; cross-family while
    `SCHED_POLICY_CROSS_ALLOWED == 0` -> `status = -EDQUOT`, `deny_reason = CROSS_FAMILY`,
    `granted_mask = 0`; `moves + 1 > SCHED_POLICY_OWNER_MOVE_BUDGET` -> `-EDQUOT`,
    `deny_reason = BUDGET`, `granted_mask = 0`; else `moves++`,
    `granted_mask = kEnvelope[target_class]`, `deny_reason = NONE`, `status = 0`);
    **OWNER_DEAD** (purge the row, no reply); **QUERY** (echo
    `granted_mask = kEnvelope[arg0 < MAX_CLASSES ? arg0 : 0]`, the QE probe); **default**
    (`-ENOSYS` typed reply, never silence). Every reply sets `op`, `epoch = g_epoch`,
    `owner_id`, `owner_gen`, `target_id`, `target_gen` and is sent to `req.owner_id` — never
    PID 1 — via `ipc_send(req.owner_id, MSG_TYPE_REPLY, &rep, sizeof(rep), 0)`. No allocation, no
    locks, no `ipc_send_sync`, no reads of caller memory.
13. `docs/specs/sched-policy-srv.md` (new), sections: **Scope and non-goals** (syscall 77 placement
    verdict only; 78 GET_AFFINITY, 79 TIMES, syscall 99 TCB_CONFIGURE, the balancer and the clamp
    chain stay kernel mechanism); **The split (D1/D2)** — what the PD owns (cross-family authority,
    per-class envelope, per-owner churn budget) vs what the kernel keeps (up-mask clamp, user→CPU0,
    running-refuse, Liu-Leyland admission + bounds, quiesce/lock, dequeue/enqueue) with the
    "restrictive-only" argument; **Wire** (field table, 48 B layout, `requested_mask`/`granted_mask`
    contract per op); **Ops**; **Bounds** (one RPC, 5000 ticks, owner table 64, 4 classes, budget 64
    moves per owner per epoch, tombstone ring 64); **Failure and the tri-state contract**
    (FALLBACK-1..3 verbatim, plus the reply-identity fallback leg of F4); **Owner death / restart /
    epoch** (incl. the accepted-prefix drain rule and `DAEMON+34`, F3); **Class derivation** (kernel-side,
    pointer-free: `is_user_`/`period_ticks`); **Policy today** (explicitly: cross-family deny +
    churn budget + the envelope hook for #167 — that under `ENFORCE=0` the default PD is
    **syscall-result-identical** to the kernel leg while proxy counters and `DAEMON+32` advance, and
    that the pre-existing cross-task authority gap is *masked*, not closed, here; S3-1 tracks it);
    **Parity table (OFF leg = comparator, with the counters/dmesg column spelled out)**; **Knobs** (all 0,
    `#if`-only, ON builddir recipe); **Fault drill** (`schedfault`); **Pre-flip status**;
    **Step b (future)** (retiring the kernel placement path, #167 pinning consuming the envelope).
14. `docs/specs/microkernel-transition.md` edits exactly as in AFFECTED FILES.

**Commit 4 (separate, gated on QE green) — the flip.**

15. `src/kernel/nexios_config.h`: `CONFIG_SCHED_POLICY_SRV` default becomes
    `#if defined(CONFIG_DEBUG)` 1 / else 0 (the F12 `CONFIG_SYNC_SRV` shape at :681-687); doc text
    "debug 1 / release 0 (commit 4; release leg pending Q1)". **No executable change** — every byte of
    behaviour is already committed in 1-3.
16. Status text only: `docs/specs/sched-policy-srv.md` pre-flip section,
    `microkernel-transition.md` §3.2/§3.5/§15, the `taskdefs.cpp` row comment. Rebake the default
    builddirs on all three arches and require the post-flip counts to equal the pre-flip ON-leg counts
    exactly; retire the `-schedpol` builddirs.
17. Evidence: one `test_history.py` row per class run, the diff to the auditor, the report path +
    `DECISION:` comment on #568.

**Build/verify recipes (verbatim).**

- Style: `python3 tools/validate_style.py` must report `Errors: 0`.
- OFF build: `meson compile -C build/meson-x86_64` (and the aarch64/riscv64 equivalents);
  ISO/ELF artifacts present; release links clean
  (`python3 tools/meson/qemu_test.py --arch x86_64 --build release --class all`).
- ON leg (separate builddir per arch, never reconfigure `build/meson-<arch>`):
  `meson setup build/meson-x86_64-schedpol --cross-file cross/x86_64-elf.txt -Darch=x86_64 "-Dconfig_defs=-DCONFIG_SCHED_POLICY_SRV=1"`,
  then `python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class <class> --builddir build/meson-x86_64-schedpol`.
  ENFORCE leg: a second builddir adding `-DCONFIG_SCHED_POLICY_SRV_ENFORCE=1`, used only for the
  deny legs. Fault-drill leg: a third adding `-DCONFIG_SCHED_POLICY_SRV_FAULT_INJECT=1` (verify
  `schedfault` appears in shell help + `nm`, and is absent from the default builddirs).
- OFF-leg identity: `objdump -d --no-show-raw-insn` per-function diff of the release ELFs against
  `d78450912`, split on `^[0-9a-f]+ <.*>:`; the must-be-identical set in S1 plus the whole symbol
  set must match (LEARNINGS #23; the six `sdf_*` accessors and `server_params_valid` are the
  explicit exemption).
- One class at a time; no `--class all` and no `run_all_classes.sh` during implementation. A
  `test_history.py` row after **every** run (including failures/timeouts).

---

## GATES / TEST STRATEGY

**Dev writes no tests** (S13). The dev deliverable to QE is: the two class contracts below, the
ON / ENFORCE / FAULT-INJECT builddir recipes, the PD artifact (`bin/sched-policy.c.elf`, glob-built
and staged on all three arches), and the observable seams:
`sched_policy_srv::{set_pid,get_pid,get_generation,alive,epoch,on_restart,note_dead_owner,is_self,place,stats,stats_reset,snapshot_reset}`,
`force_stale_target` / `force_dead_target` (fault-inject leg only), the syscall-77 face,
`sdf::{sdf_row,sdf_policy_only,sdf_zero_caps_allowed,pd_owns_device,sdf_role_restart_class,sdf_role_failsafe}(PdRole::SCHED_POLICY_SRV)`,
`sdf::kPdRoleCount`, the `SchedPolicyRpc` layout `static_assert`s, and the `DAEMON+31/32/33/34`
dmesg rows.

**New class `sched_policy_srv` (QE, `src/kernel/test/test_sched_policy_srv.cpp`, 10 tests;
stub-first per §13.2: `JARVIS_TEST_PASS()` stub + `JARVIS_REGISTER_TEST` + a
`test_expected_counts.hpp` row, real asserts in the follow-up commit; house-style
`// Runmode / // Testidea / // Input / // Expect / // Depends` header per test):**

1. `sps_wire_layout` — `sizeof(SchedPolicyRpc) == 48`, `requested_mask` at 32,
   `granted_mask` at 40, `<= CONFIG_IPC_MAX_MSG_SIZE`, `kSchedPolicyWireVersion == 1` (runtime
   mirror of the compile-time asserts).
2. `sps_row_shape` — `sdf_row(SCHED_POLICY_SRV) == 0`; `sdf_policy_only` /
   `sdf_zero_caps_allowed` true; `pd_owns_device` false; `sdf_role_restart_class == Restartable`;
   `sdf_role_failsafe` declares; `sdf_check_bounds(SCHED_POLICY_SRV, 0 caps)` passes;
   `kPdRoleCount == 20`.
3. `sps_pid_cell` — `get_pid() == 0` and `alive() == false` before spawn; set/get round-trip; a
   generation that does not match the live TCB makes `alive()` false (S7).
4. `sps_snapshot_reset` — populate counters/tombstones/epoch, `snapshot_reset()` -> pid 0, epoch 1,
   tombstone count 0, stats zero (isolation safety for the live bodies).
5. `sps_self_leg` — `is_self()` false for a non-sched-policy caller, true for the sched-policy pid
   (the self seam that keeps the PD off its own proxy).
6. `sps_off_leg_parity` — knob 0 (and, guarded, knob 1): syscall 77 behaves exactly as before
   (same-CPU move returns 0 and `get_affinity()` reflects it; a kernel-context call is unchanged;
   an out-of-range mask still clamps with the same return). **Mechanism face only** — the body never
   references the proxy, so it compiles and asserts in both legs. The "no sched-policy symbol
   exists at knob 0" claim is **not** asserted here (unassertable from inside a both-legs kernel
   body, audit F5); it is asserted by the S1 OFF-leg symbol-set gate.
7. `sps_fallback_counted` — ON builddir, PID cell unbound (no spawn): `place()` returns
   `KERNEL`, `stats().fallback` advances, **no IPC is issued**, and the caller's requested mask is
   unchanged (FALLBACK-1).
8. `sps_tombstone_ring_bounded` — `note_dead_owner()` `MAX_OWNERS + 1` times: the ring does not
   overflow, `stats().tombstone_drops` advances by exactly 1, and the latch path takes no lock and
   no IPC (called from a simulated teardown context).
9. `sps_stale_target_forced` — fault-inject builddir: `force_stale_target(true)` (forces the
   *generation* conjunct to fail), then a user task re-pins another task; the syscall returns the
   frozen failure, `get_affinity()` of the target is unchanged, `stats().stale_target` advanced by 1
   and the kernel did not panic (S5).
10. `sps_dead_target_zombie` — **the F1 pin.** A helper user task starts a cross-task re-pin whose
    RPC window is stretched by the wedged-PD leg while a second helper terminates the target; the
    target is then **TERMINATED/REAPED with its slot, magic and generation intact** (the exact state
    null+generation would have let through). Asserts: the syscall returns the frozen
    `SYS_ERR_GENERIC_FAIL`, the corpse's `cpu_affinity` is **unchanged** (no mechanism-on-dead-object
    write), `stats().stale_target` advanced by 1, `ResourceTracker` delta 0, no panic. The
    deterministic construction is the `force_stale_target`-style seam: the fault-inject cell also
    gates a `force_dead_target()` arm that drives the state conjunct directly, so the test does not
    depend on winning a real race; a natural-race variant is optional and non-gating.

**New class `sched_policy_live` (QE, `src/kernel/test/test_sched_policy_live.cpp`, 9 tests;
ON-leg-guarded so the class passes by construction at knob 0; `snapshot_reset()` at every body
entry). The server under test is the real `bin/sched-policy.c.elf` spawned by the knob-gated
`TaskDef` row, driven from **user-task** helpers (a kernel test task never routes, S4):**

1. `spl_bind_loopback` — BIND then LOOPBACK against the live PD: exact echo, `epoch` echoed, wire
   version 1 returned. Also the PD artifact gate (the ELF is built, staged, admitted by
   `daemon_mgr` and answers the wire contract).
2. `spl_query_envelope` — `QUERY` for each of the four classes returns the compiled-in envelope
   (`0x1` for USER, `~0ULL` for the others): pins the kernel<->PD table mirror.
3. `spl_self_placement_admitted` — a user task sets its **own** affinity to `0x1`: returns 0,
   `stats().place_rpc` and `stats().admitted` advanced, `get_affinity() == 0x1`; the in-family
   path is admitted exactly as on the OFF leg.
4. `spl_cross_family_enforce` (**ENFORCE=1 builddir**) — user task A re-pins an unrelated task B:
   the syscall fails with the frozen `SYS_ERR_GENERIC_FAIL`, `get_affinity(B)` is unchanged,
   `stats().deny` advanced, `DAEMON+33` appears. On the **ENFORCE=0** builddir the same sequence
   must **succeed** with `deny` counted (FALLBACK-1 pinning).
5. `spl_churn_budget` (**ENFORCE=1 builddir**) — a user task alternates its mask until the
   `OWNER_MOVE_BUDGET` is crossed: the crossing call fails closed, `deny_reason == BUDGET`,
   `DAEMON+33`; a fresh epoch (PD restart) restores service. The same sequence on ENFORCE=0
   succeeds from the kernel mechanism (FALLBACK-1).
6. `spl_kernel_task_stays_kernel` — a kernel test task calling `Syscall::sys_set_affinity` and a
   `Scheduler::set_affinity_err` caller both leave `place_rpc` flat while the mechanism result is
   unchanged (S4/D4; the existing `sched_affinity`/`smp_sched`/`test_cap_tcb` bodies stay green).
7. `spl_rpc_bound` — the PD is wedged (TCB suspend or fault-inject kill): the place resolves within
   `CONFIG_SCHED_POLICY_SRV_RPC_TIMEOUT_TICKS`, the user task still receives the mechanism result
   (ENFORCE=0 and ENFORCE=1 both — FALLBACK-3), `stats().rpc_timeout`/`fallback` advance,
   `DAEMON+31` appears, `ResourceTracker` delta is 0.
8. `spl_owner_dead_purge` — a helper user task spends part of its move budget then dies: the
   `OWNER_DEAD` tombstone is drained on the next place, the row is purged
   (`stats().owner_dead_sent` evidence), and the recycled id starts with a clean budget.
9. `spl_pd_restart_epoch` — `schedfault` kill (FAULT-INJECT builddir): the next place falls back
   and is counted, `epoch()` +1 after the supervisor restart, the new pid is adopted, the next user
   place is admitted again, tracker delta 0 (task/message-queue/notify/cap). The **in-flight**
   restart race (a reply for request-epoch *n* arriving after the epoch bumped to *n+1*) is covered
   **by construction** — bounded RPC plus the identity drop of S6/F4 -> `KERNEL` fallback — and is
   deliberately not a timing-flaky test case.

**Existing classes to run, in this order, one at a time (knob-0 default first, then the ON builddir):**
`sched_affinity` (the mechanism oracle — must stay green **unmodified**), `sched_admission`,
`sched_admission_verify`, `sched_edf`, `scheduler_core`, `scheduler_sporadic`, `smp_sched`,
`capability` (TCB_CONFIGURE affinity leg is deliberately not routed), `servers` + `supervisor`
(new daemon row, watch quota, restart class), `ipc` (wire path + reply routing), `deadline`
(a bounded RPC must not blow the SS budget), `selftest`; the ON builddir adds
`sched_policy_srv`, `sched_policy_live`, `servers`, `supervisor`, `deadline`. Arch matrix:
`x86_64` + `aarch64` + `riscv64` for knob 0 and knob 1 (shared-code change); the release leg
must stay `all` 84/84 with an identical symbol set at knob 0.

**Per-prefix measured timeouts (size from measured walls, never guesses):**
`src/kernel/test/sched-testhistory.txt` (existing file, prefix `sched` — covers
`sched_policy_srv`/`sched_policy_live` plus the existing `sched_*` classes),
`scheduler-testhistory.txt`, `servers-testhistory.txt`, `ipc-testhistory.txt`,
`deadline-testhistory.txt`, `capability-testhistory.txt`. Last elapsed x 1.5, 60 s when no row
exists. One `test_history.py "auto:<class>" "<row>"` per run, including failures and timeouts.

**Host parity (QE):** `tools/meson/tests/test_sched_policy_wire_parity.py` — parse
`kSchedPolicyWireVersion`, `sizeof(SchedPolicyRpc)` and the field offsets, and the
`SchedPolicyClass`/`SchedPolicyReason` values from `src/kernel/task/sched_policy_srv.hpp` and
`SCHED_POLICY_WIRE_VERSION`, `SCHED_POLICY_MAX_OWNERS`, `SCHED_POLICY_MAX_CLASSES`,
`SCHED_POLICY_OWNER_MOVE_BUDGET`, `SCHED_POLICY_CLASS_*`, `SCHED_POLICY_REASON_*` from
`userspace/sched-policy.c`; assert equality plus the pinned 48 B / offset-32 / offset-40 layout;
register it in `tests/meson.build` `host_tests` (the `srv-pd-parity.py` precedent). This is the
mechanical stop for kernel<->userspace mirror drift (S2-3).

**Flip gate (commit 4, policy-gated):** `sched_policy_srv` + `sched_policy_live` green on
`testbed` at knob 1 on all three arches; the ON-leg `all` count == the post-flip default `all`
count; release `all` 84/84 with the knob-0 symbol identity; the measured ON-leg enabled
`SPORADIC_SERVER` count and the supervisor watch install result recorded on #568 (must be
`<= CONFIG_MAX_DAEMONS` = 16, else the flip waits on F9/#562).

---

## SIL 3 / SAFETY RISKS

- **[S1-1] Blocking IPC inside the scheduler lock / quiesce window / IRQ-off region.** A
  `send_sync` inside `set_affinity_err` would park a task that holds `scheduler_lock_` with
  `quiesce_enter()` active — instant deadlock and an unbounded stop of every CPU's dispatch.
  *Mitigation:* S3/D1 — the seam is at the **call site**, above `set_affinity_err`, and
  `set_affinity_err` is not edited at all (S1 OFF-identity proves it). Gate: `objdump` identity of
  that function; audit-grep the new TU for
  `SchedulerLockGuard`/`IrqGuard`/`quiesce_enter`/`scheduler_lock_`.
- **[S1-2] Use-after-free of the target TCB across the RPC.** `sys_set_affinity` resolves the
  target, then blocks up to 5000 ticks; if the target dies and is reaped in that window the stale
  pointer reaches `set_affinity_err`, whose `ENSURE(validate_task_ptr)` **panics in every build**
  (baseline fact 3). *Mitigation:* S5 — capture `generation` before, re-resolve after, compare;
  mismatch/null -> frozen failure with no mutation; the post-RPC target must satisfy the **full S7
  liveness predicate**, including `state != TERMINATED/REAPED` (a corpse keeps id, slot, magic and
  generation, so null+generation alone would let a dead-object write through). Pinned by
  `sps_stale_target_forced` (generation conjunct) and `sps_dead_target_zombie` (state conjunct) on
  the deterministic fault-inject seam (#361 precedent).
- **[S1-3] Policy PD widening a placement (authority inversion).** A hostile or buggy PD returning
  `0xFFFF` could otherwise place a user task on CPU1 (shared-TSS corruption) or bypass the
  admission gate. *Mitigation:* S9/D5 — the PD returns an **envelope that is intersected**, and the
  unchanged clamp chain (up-mask, user→CPU0, running-refuse) plus `admission_check_cpu_locked`
  still run afterwards. No code path lets a reply substitute for a mechanism step. Pinned by
  `spl_query_envelope` (the PD cannot see or emit anything but a 64-bit mask).
- **[S1-4] Parked caller hang on PD death.** *Mitigation:* `send_sync_bounded_err` already carries
  the INV-MK-11 death wake (F7) plus the 5000-tick bound; expiry returns `IPC_ERR_TIMEOUT` -> typed
  fallback + `DAEMON+31` (fail-noisy). `spl_rpc_bound` asserts bounded resolution and tracker
  delta 0.
- **[S1-5] Placement denial bricking a running system.** Under ENFORCE=1 a dead/denying PD must not
  make a task un-runnable. *Mitigation:* D6 — a deny only refuses a **change**; the task keeps its
  current mask and keeps running (nothing is dequeued, nothing is blocked). FALLBACK-3 keeps the
  kernel leg live when the PD is unreachable *even at ENFORCE=1*. The PD row is Restartable (never
  Critical, S14), so the supervisor restores service.
- **[S1-6] Routing breaks a kernel-path client.** *Mitigation:* S4 — routing requires
  `syscall_is_user_task()` and excludes the self leg; the balancer, boot admission, drivers,
  TCB_CONFIGURE (99) and every existing affinity test call the mechanism directly and are gate
  classes on both knob legs.
- **[S1-7] PID reuse misroute.** *Mitigation:* S7 generation-tagged PID cell; a mismatch reports
  `alive() == false` and the place fails closed to the kernel leg. Reply identity (epoch + owner
  id/gen + **target id/gen** + op echo) rejects any non-protocol answer.
- **[S1-8] IPC or a lock from teardown.** *Mitigation:* S8 — `note_dead_owner()` is an atomic ring
  append plus a counter, identical in shape to the four latches directly above it in `cleanup()`;
  the drain happens later in task context.
- **[S2-1] Daemon-table saturation.** A new enabled `SPORADIC_SERVER` row consumes one of
  `CONFIG_MAX_DAEMONS = 16` and one supervisor watch (baseline fact 6: several servers already
  default to 1 on DEBUG). *Mitigation:* knob-gated row (absent at 0); the ON permutation count and the
  watch install are measured and recorded before the flip; a bound raise belongs to F9/#562.
- **[S2-2] ON-leg perturbation of unrelated classes** (extra daemon, SDF sums, supervisor epoch/count
  expectations, one extra blocking RPC on the affinity path). *Mitigation:* knob-0 default gates run
  first and identically; ON legs are recorded separately; count-row edits are QE-owned and named in
  the handoff.
- **[S2-3] Wire mirror drift kernel <-> userspace.** *Mitigation:* one struct mirrored in two files
  with `static_assert`s on both sides, a "bump in the same commit" comment, and the host parity
  pytest; `DAEMON+31/32/33/34` make a mismatch visible at runtime instead of silent.
- **[S2-4] Latency regression on SET_AFFINITY.** One bounded RPC now precedes the move.
  *Mitigation:* no in-tree deadline or bench client uses the syscall today (baseline fact 9); the
  5000-tick Q5 interim guard is unchanged and documented; the fallback leg keeps the historical cost;
  `deadline` runs on the ON builddir.
- **[S2-5] `shell.cpp` shared-file touch.** *Mitigation:* verbatim `syncfault` shape, double
  `#if`-guard; `schedfault` must be absent from the default builddirs (`nm`/help gate) and
  present only in the fault-drill builddir.
- **[S2-6] New TU / new PD missing from a source list.** *Mitigation:* verified — kernel TUs are
  discovered by `find` (`src/meson.build`) and userspace ELFs by the `userspace/*.c` glob
  (`packaging/meson.build:86-147`); no build-system edit. Gate: `bin/sched-policy.c.elf` exists
  in all three arch builddirs and the initrd staging lists it.
- **[S2-7] Missed `switch` arm / stale count.** *Mitigation:* `-Wswitch` on `PdRole` plus the two
  `static_assert` anchors in `tcb_control.cpp` plus the `server_params_valid` ceiling make a
  partial role addition a build failure in three independent places.
- **[S3-1] Pre-existing cross-task affinity authority gap.** Today any user task may re-pin **any**
  task id (no ownership/authority check in `sys_set_affinity`). This issue makes the gap *closable
  by policy* under ENFORCE=1 but does **not** fix it in the kernel, because fixing it would change
  OFF-leg behaviour (S1 forbids that). *Mitigation:* explicit non-claim in
  `docs/specs/sched-policy-srv.md` and in the #568 issue comment; file a follow-up issue
  ("SET_AFFINITY lacks an ownership check; ENFORCE=1 masks it only") in the same session.
- **[S3-2] dmesg code collision.** *Mitigation:* append at `DAEMON+31/32/33/34` after the `+30` tail;
  `catalog_table_valid` enforces uniqueness at build time; 1-in-64 rate-limited WARNs.
- **[S3-3] Doc/contract drift** between the header, the spec and §3.5/T-1. *Mitigation:* one verbatim
  contract block referenced from all three; the parity table in the spec is the review artifact.
- **[S3-4] Style/format gate.** *Mitigation:* project file-header block on both new files,
  `#pragma once`, descriptive names, all variables initialized, no `new`/`delete`/`malloc`;
  `python3 tools/validate_style.py` -> `Errors: 0` before every commit.
- **[S3-5] False completeness claim** ("placement is externalized"). *Mitigation:* stated as a
  non-goal — T-1 rows 77/78/79 stay KEEP; the clamp chain, the admission gate, the balancer and
  TCB_CONFIGURE stay kernel mechanism. F15 moves the *verdict*, not the dispatcher.
- **[S3-6] Flip bundled with behaviour.** *Mitigation:* commit 4 touches only the default value and
  status text (post-flip default counts must equal pre-flip ON-leg counts exactly); single-revertable.

---

## OPEN QUESTIONS

- **Q1 - Flip scope in this issue.** The plan assumes debug 1 / release 0 in commit 4 after QE green
  (the F12/F13 precedent), with the release leg deferred. If the owner wants both legs flipped here,
  the gate becomes the full 2x3 matrix before commit 4. **Blocks:** commit 4 only.
- **Q2 - Route syscall 99 `TCB_CONFIGURE`'s affinity field?** D4 says no (cap-gated admin authority
  must not be overrulable by a policy PD; partial-application hazard flagged in
  `audits/design-review-557-code-r1.md` S3). If the owner wants it routed, it is one added branch
  at the same seam plus a second `sched_policy_live` case. **Blocks:** nothing in this plan.
- **Q3 - Should the PD's envelope table be seeded from the SDF rows?** §7.1:476-478 requires each row
  to carry a core-affinity mask (Q11-A, "placement hint for future #167 pinning only"). Read
  precisely, that mask **is** the #167 pinning hint — a *separate future surface* consumed by the
  pinning work at M12+, not the sched-policy PD's envelope; `RowBounds` has no such field today and
  §7.1's sentence carries no F15 obligation. This plan therefore keeps the PD's policy table
  self-contained, and the deferral **does not contradict §7.1** (no row obligation is dropped — the
  §7.1 mask lands with #167, where its consumer exists). If the owner wants the SDF seed now, it
  lands as a separate structural commit before commit 3 and changes step 12's table source only.
  **Blocks:** nothing in this plan.
