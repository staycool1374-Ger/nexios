# PLAN: #704 — Boundary quarantine: MemPool rewind exemption for a live AP-current task

**REVISION r4** — 2026-12-14, revised against plan audits
`audits/report-20261214-123403-plan-704.md` (r1 → **REJECTED**, 5 × S1 + 1 × S2 + 4 × S3),
`audits/report-20261214-125538-plan-704-r2.md` (r2 → **REJECTED**, 2 × S2 + 2 × S3; all five r1 S1s
accepted), and `audits/report-20261214-133833-plan-704-r3.md` (r3 → **REJECTED**, 1 × S2 + 6 × S3;
**D1-D4 accepted as resolved**). r4 fixes the one remaining S2 — a **nested-lock self-deadlock** in the PMM
quarantine pair — and six exactness notes. Everything accepted earlier is kept verbatim; r4 deltas are
marked **(r4)**.

Issue: #704 (`bug`, `kernel:scheduler`, `severity:S2`, `sil3-relevant`). Branch `main`.
Pipeline: **full** (plan audit → code audit). PRODUCTION change.
Predecessor: #678 (`e5c09506d`) — the freeze/repair/publish machinery this change extends.
Artifact scope: the kernel half of ask (a); asks (b)/(c) stay in their lanes (this plan supplies the test
structure for (b) and the spec hook for (c)).

## REVISION LOG (r1 -> r2)

| # | Finding (audit) | r2 correction |
|---|---|---|
| C1 | **[S1] Pass order contradiction**: Pass A consults `quarantined_is()` while Pass F (which populates `g_exempt`) runs after Pass B ⇒ every foreign AP current panics, quarantine is dead code. | **Exact order fixed and made binding: F → A → B** (§M0.1), with the reason stated at the call site, and Pass F's own dependence on nothing but the captured array (available before anything else). Pass A/B skip `quarantined_is()`; Pass F never consults A/B. |
| C2 | **[S1] No state/object gates**: TERMINATED zombies admitted and forced RUNNING; attached pool-backed objects / buf handles / IPC topology ignored ⇒ partial quarantine by its own definition. | **Complete admission gate (§M2)**: a 4-row state table (RUNNING ⇒ admit; TERMINATED/REAPED ⇒ skip, drain path; alive-not-executing ⇒ skip-and-reclaim, with the ownership evidence per row) plus an **object/handle gate** (`task_obj_head_`, `buf_list_head`, `blocked_on_queue`/`blocked_next`/`blocked_prev`, `reply_wait`) re-checked **every cycle**, fail-closed if a previously quarantined task leaves the admitted class or acquires an object. |
| C3 | **[S1] Recapture launders the panic**: cycle N+1 sees the live foreign task as a *member* while its pool bytes are excluded ⇒ silent corruption, no panic. | **New binding rule (§M4b): the foreign task is deregistered around the whole recapture** (`detach_foreign_task` → all captures → `admit_foreign_task`), so it can never enter the captured task array / id table / fields / rq pod. Membership is therefore *stable across cycles* (always foreign ⇒ always re-quarantined ⇒ the fail-closed guarantee never evaporates). The rejected alternatives (re-derive from a create-time baseline record; capture-faithfully) are recorded with their S1 reasons. |
| C4 | **[S1] Lifecycle incoherent**: pri-link neutralisation forced `remove()`'s early return (never removable); the pin defeated `free()`/drain with no retry ⇒ permanent leak, test 8(vi) unpassable. | **pri links kept valid** (only runq/edf links+flags neutralised, §M5). **New step `unpin_stale_exemptions()` runs before `drain_zombie_list()`** so a dead quarantine block is unpinned *then* freed by the drain — roll-back happens on the **next** boundary (test 8(vi) now passable), and the drain's pinned-rotate-skip (`scheduler_lifecycle.cpp:319-331`) can no longer strand a corpse forever. |
| C5 | **[S1] Missing layer**: per-task PML4 (`PMM::alloc_page`, all arches) and the riscv64 L1 deep-copy page are never quarantined ⇒ INV-Q-2's completeness claim false. | **New L4 layer** (`t->page_table_` and everything `clone_kernel_pml4` allocated) via one arch-owned seam `VMM::quarantine_private_tables(pml4) noexcept -> size_t` (VMM walks its own tables: 1 page on x86_64/aarch64, PML4 + L0[0] subtree on riscv64). INV-Q-2 rewritten to name four layers and to be *provable* per arch; return 0 = fail closed. |
| C6 | **[S2] Test 8 underspecified**: no execution site for post-boundary assertions; (i)/(iv) rest on unstated premises. | **Test 8 restructured (§TEST 8)**: two **in-body explicit `snapshot_restore()` calls** give the assertions an execution site; (i) weakened to registry identity + AP liveness; (iv) restated as rsp-in-own-stack + stack canaries (robust to a tick switch); the body is **pause-spin only** (no yield/block). |
| C7 | **[S3] L2 expected-dead for the admittable class** | Stated as such (§P2): in-harness kernel creations take the HHDM fallback (`if (!Scheduler::in_test_harness())`, task.cpp:1492-1508) ⇒ `slot_va == 0` for every admittable task; P2 is insurance with a named trigger list, and the window it would open (BSP-local rewrite+invlpg, no AP shootdown) is written down. |
| C8 | **[S3] capture_pool_meta aliasing contract unstated** | Stated as INV-Q-14: the copy-back is defined only because `out` aliases the snapshot buffer whose bits are baseline by the INV-Q-5 induction; MemPool must never read the snapshot (layering) and must never no-op the copy (laundering). |
| C9 | **[S3] Single-CPU no-op overstated** | §M6 rescoped: the no-op holds for a **joined** suite on 1 CPU; an unjoined BSP task is foreign on any CPU count and is quarantined identically. |
| C10 | **[S3] Admission hardening / citations** | Added: `kernel_stack`/`kernel_stack_top` page-alignment + kernel-half checks, `slot_size == round_up(stack,4K) + 4K` consistency, `page_table_ != 0`, one-shot scope = **per boot** (rst `#678` R29b), `id_table_insert` return **checked** (fail closed), the healthy-suite premise named for lock-free appends, and `SmpQuiesceGuard` re-anchored to `test_smp_sched.cpp:80-85`. |

## REVISION LOG (r2 -> r3)

| # | Finding (audit r2) | r3 correction |
|---|---|---|
| D1 | **[S2] ROLLBACK**: the step-22-only revert path is **unsafe** — without the unpin, a joined-then-reaped corpse is drain-spared (pinned rotate-skip), its pin is then cleared by `restore_pool_meta`'s `write_pinned_bitmap`, the block lands on the free list and is **recycled while `all_tasks_`/`id_table_` still list the corpse**, and the next drain frees a live block: a **UAF, not a leak**. Also: a P4-only revert leaves one-arg call sites against two-arg skip-list signatures ⇒ the tree does not build. | **The step-22-only path is struck.** Rollback is now **all-or-nothing at P4** (P4 reverts whole or not at all; the P4 commit is the only commit that changes call sites). **Every new skip-list parameter carries a default** `= SnapshotSkipList{}` (step 3) so a P4-only revert **compiles** and is inert by construction, and the ROLLBACK section states the recovery ladder without the unsafe intermediate. |
| D2 | **[S2] step 25 vs step 16 contradict**: step 16 says cap-exhaustion ⇒ 0 ⇒ fail closed; step 25 turns a 0/non-OK into log + `record_failure` and continues — two dispositions, and the escaping task would keep running with recyclable frames/page tables (the plan's own S1). | **ONE rule (INV-Q-2, r3): validation at freeze (where the panic lives) / apply failure = panic.** **Cap exhaustion is structurally impossible**, now proved: the L4 set is *exactly* PML4 + ≤1 L1 + ≤512 L2 = **≤ 514 = the cap** (an L1 has exactly 512 entries, each either a leaf or one L2), and L3's `pages` ≤ 32 (the largest tier, 128 KiB) < 64. The applier compares against the **freeze-time frame count** recorded in the entry and panics on any mismatch; `record_failure` is removed from both call sites. |
| D3 | **[S3] Test 8 premises** need scoping: P-D, (ii)/the log-only current observation, and (vi)'s exact −1. | (a) P-D rescoped to *"no restore while a foreign task is live, other than the two the test issues"* (the runner's own per-test restore runs with T already joined ⇒ harmless, and that is why the r2 phrasing was too strong). (b) (ii) and the log-only observation now state the premise explicitly: nothing higher-priority is runnable on CPU1 ⇒ the AP keeps T current across post-boundary ticks; the **assertion** stays registry identity regardless. (c) (vi) gated on the boundary not having performed a daemon reload (the harness's own vfs-touched flag); the churn-independent assertions (pinned/reclaimed) carry the test when a reload happened. |
| D4 | **[S3] Documentation hygiene ×4**: per-boot one-shot scope stated only for the unpin logs; `SmpQuiesceGuard` anchored at :80-85 and :622-623 with no role separation; `test_isolate.hpp` missing from AFFECTED FILES; G12 double-counts `task_count()` (the foreign set is already in it). | All four fixed: step 31 states **per-boot** scope for *every* one-shot in this change (census, class-C, quarantine, row-S, unpin); the two `SmpQuiesceGuard` cites are labelled (definition vs usage, §M5.2); `src/kernel/test/test_isolate.hpp` added to AFFECTED FILES; **G12 restated** as `Scheduler::task_count() + new_admissions_this_freeze <= CONFIG_MAX_TASKS` with `new_admissions` = row-Q entries **not already members**. |
| D5 | **[S3] Row-S evidence** never names the armed-target re-enqueue gate. | Added to the row-S evidence: the re-enqueue path resolves its target through `find_task()` against the **restored** set, so a non-member foreign task can never be re-added to a queue — the gap the r2 text left open. |

## REVISION LOG (r3 -> r4)

| # | Finding (audit r3) | r4 correction |
|---|---|---|
| E1 | **[S2] Step 14 composes a deterministic self-deadlock**: "implement both under `pmm_lock_`" + "the applier calls [the validator] first" is a **nested `IrqSpinLockGuard` acquisition** on a non-recursive lock with IF=0 already held ⇒ `lock_irq_atomic()` spins forever with no owner check or timeout (spinlock.hpp:94-117); hangs on the first quarantined boundary. | **Non-nesting composition stated explicitly (step 13/14 + every lock-bearing step re-aligned):** the **validator is lock-free** (it reads only its arguments and boot-immutable `constinit` bounds — `window_base_page_`/`window_end_page_` (pmm.hpp:456-458), `page_table_pool_start_/end_` (:439-441) — plus `handover_owns()`, itself documented lock-free: table written once at boot, never mutated, pmm.cpp:719-729); the **applier acquires `pmm_lock_ exactly once`** and calls a private **lock-free core**, never the public validator. VMM's per-frame calls are sequential take/release with no VMM lock held (step 16); MemPool is unaffected (its validator is called by the harness with no lock held, and its applier never calls back). |
| E2 | **[S3] G12 "not already members"** has no defined membership domain (every row-Q candidate is in `all_tasks_` and outside the snapshot set), and the admit-failure path was unspecified. | **G12 restated to the snapshot-count formulation:** `snapshot_set_size + |Q| <= CONFIG_MAX_TASKS` — both terms are known at freeze (`snapshot_set_size` is the captured count read at :486-490, `|Q|` the row-Q admits of *this* freeze), and `|Q|` is exactly what gets **appended** to a restored set of that size. **Admit failure is fail-closed (panic)** and stated as such; the admit-time `size >= MAX_TASKS` + checked-insert-with-undo remains the real backstop, with G12 as the freeze-time pre-check that keeps the panic from firing *after* the world is half-rewound. |
| E3 | **[S3] `entry.table_frames` has no record step**, and the structural bound lives only in INV-Q-2/step 15, so a future layer has no template for where it belongs. | **Explicit record in step 19** (`entry.table_frames = n` from G5, on the admit path, before the append) and the bound is **attached to the applier** (step 25): a comment + `ENSURE(count <= kMaxPrivateTableFrames)` where `kMaxPrivateTableFrames = 1 + 1 + 512` is declared next to the seam, with the derivation inline — the template any future layer must follow. |
| E4 | **[S3] Test 8**: `canary_touch()` unspecified (a *rewriting* canary makes (iv) vacuous), and the (vi) gate's flag has no named accessor. | `canary_touch()` is specified as **verify-only** — the 4 words are written **once before the loop** and each iteration only *reads* them into a checksum, never writes; (vi)'s gate names `kernel::gs::get_vfs_touched()`. |
| E5 | **[S3] Step 24/30 belt interaction**: a quarantined AP current still matches #678's carry-live belt predicate, so the belt's "late current" one-shot mislabels a steady-state foreign task as an anomaly (the re-repair is idempotent, so it is only a triage-confusion defect). | The stack-loop belt branch **skips quarantined tasks** (`quarantined_is(t)` added to its condition — their stacks are already covered by the INV-Q-10 VA clause and their scheduling state was never rewound) and emits one informational, per-boot `[SMP-RESTORE] quarantined current confirmed id=<id>` instead of the "late current" anomaly line. |
| E6 | **[S3, r3 residual] No mechanical guard behind the code-audit checklist** for "every shipped call site passes its skip list". | **DEBUG post-condition tripwires at every apply site** (step 31b): after the pool restore, after the PMM/VMM applies, and after the kslot call, `CONFIG_DEBUG` only, assert the *effect* for each `g_exempt` entry (`is_block_pinned && !is_block_reclaimed`; `bitmap_test` over the frame range; L4 count match; slot mapping present). A silently skipped or default-argument call site therefore fails loudly in debug instead of degrading to an unprotected boundary. Control-flow-neutral (CODING_STYLE §6 permits added debug invariant checks). |

Kept unchanged from r1/r2/r3 (audit-verified): the ownership rule, the phase split with the P4 landing gate, the
persistence ("roll-back, never permanent") rule, the fail-closed admission core and its freeze-time
placement, the untouched `pin_block` `ENSURE` (VULN-008 stays closed), the rollback story, the 3-arch
matrix, the WARN-only accounting.

---

## RETRIEVAL ARTIFACTS (mandatory, before the first source read)

| Query | Tool | Disposition |
|---|---|---|
| "MemPool restore_pool_data free list pin_block snapshot restore" | graphify `query_graph` | **used** — `restore_pool_data`/`restore_pool_meta`/`capture_pool_*`/`pin_block`/`is_block_pinned`/`is_block_reclaimed` (mempool.hpp:221-261); confirmed the pool API family has exactly one production consumer (test_isolate). |
| "test_isolate snapshot_restore freeze_remote_currents task restore ordering" | graphify `query_graph` | **used** — `snapshot_restore()` (test_isolate.cpp:1194), `freeze_remote_currents()` (:475), `repair_frozen_entries()` (:549), `publish_carry_live()` (:585); the restore chain hangs off the harness only. |
| "MemPool allocator bitmap pinned_bitmap refcount free list invariants" | graphify `query_graph` | **used** — no public "mark-allocated" seam exists (⇒ new API, P1); `reserve()` is documented as *"the only sanctioned path that pins an initially-free block"* (mempool.hpp:177-184) ⇒ the exemption must be its restore-time twin, not a liberalised `pin_block`. |
| `shortest_path("restore_pool_data", "snapshot_restore()")` | graphify | **used** — 4 hops through `kslot_backend.cpp`: the graph independently corroborates that one boundary chain owns the MemPool **and** the kslot window. |
| vault `jarvis`: "mempool", "snapshot", "smp" | obsidian `search_vault` | **used** — `audits/plan-678-smp-restore.md` (predecessor: INV-SMP-RESTORE-1..9, the step-8 panic rationale, the follow-up text that became this issue), `audits/plan-555.md` (INV-DERIV-6: the byte-rewind is an ownership reset, not a copy), `audits/attribution-573-pools1.md` (pool free-list forensics). |
| vault `jarvis`: "restore_pool_data", "freeze_remote_currents", "pin_block" | obsidian `search_vault` | **used** — `audits/done/memory_audit-28-07-2026.md` VULN-008 created the `ENSURE(!freed)` gate; this plan adds a **separate named** entry point instead of weakening it. `audits/plan-555.md`'s reset-before-rewind ordering pattern is reused for the recapture rule (C3). |
| vault `jarvis`: "test harness spec join discipline", "ResourceTracker leak detection" | obsidian `search_vault` | **ignored** (0 matches — the vault hosts `audits/*` only). In-tree `docs/specs/test-harness.md` §1/§2.3/§3/§7 read directly; §3 corrects a premise: `check()`'s return value is **ignored** (WARN-only, never a FAIL) — that decides the accounting design. |
| `prompts/LEARNINGS.md` Active cautions, #573/#661/#349 rows | read | **used** — "memset-zeroed TCBs: set every non-zero sentinel at all 4 sites"; "gate the invariant, not the claim" (#661); "fail closed on unmeasurable inputs"; "zero kernel diff ⇒ zero regressions". |
| audit `report-20261214-123403-plan-704.md` | read (r2 input) | **used** — C1-C10; every prescription adopted, with the two alternatives it offered resolved explicitly (C3: exclusion chosen over re-derivation; C2: state table rather than "admit everything"). |

---

## SCOPE, AND THE CENTRAL FINDING (r2: four layers, all proven in-tree)

The issue proposes a MemPool skip list so an AP-offloaded task "survives a boundary". Verified against the
tree, the TCB block is **one of four** owners of that task's live footprint, all rewound by the same
`snapshot_restore()`:

| # | Layer | Owner (evidence) | Rewound by | Consequence if not exempted |
|---|---|---|---|---|
| **L1** | TCB block (context, `isr_depth_save`, msg queue, FPU state, `task_obj_*`) | `MemPool::alloc(sizeof(TaskControlBlock))` | `restore_pool_data` (mempool.cpp:330-340) + `restore_pool_meta` (:272-312) | bytes destroyed; block re-freed; `pin_block` trips `ENSURE(!is_block_freed)` (:367-368) — the issue's conviction. |
| **L2** | Kernel-stack **window slot** (PTEs + bump/free-list) — *vacuous for the admittable class, see C7/P2* | `alloc_kslot` (task.cpp:819-859) — **only when `!in_test_harness()`** (:1492) | `kslot_snapshot_restore` (task.cpp:915-932) rewrites all window PT pages + invlpg (x86_64 kslot_backend.cpp:171-188), rolls `s_kslot_bump`/`s_kslot_list` | stack mapping erased; VA re-issuable. |
| **L3** | Physical stack frames | `PMM::alloc_contiguous` (task.cpp:1444 for `create`, :1710 for `create_user`), tier-sized (:1428, INV-BUD-9) | PMM bitmap+owner+`free_pages_` memcpy (:1642-1648), `rebuild_free_list` (:1748) | frames re-allocatable ⇒ UAF/aliasing of the live stack. |
| **L4** | Per-task **page tables**: the private PML4 on every arch, plus (riscv64) the deep-copied L0[0] subtree | `VMM::clone_kernel_pml4()`: `PMM::alloc_page()` (vmm_clone.cpp:38-43); riscv64 `PMM::alloc_user_page()` for L1/L2 (:76-135); stored as `t->page_table_` (`install_page_table`, task.cpp:1525) | same PMM rewind as L3 | the AP's active page table is marked free and handed out ⇒ cross-task page-table aliasing. |

**Consequence (unchanged from r1, now proven for four layers):** a MemPool-only exemption that retired the
panic would convert a clean detected failure into an undetected AP stack/page-table UAF — an S1 regression.
The kernel half of #704 is a **four-layer boundary quarantine** under one ownership rule, phased so that
every intermediate commit is safe and the panic is retired only when all layers are in place.

Two further tree facts decide the rest (both verified):

1. **The recapture would launder an exemption into permanent state** — `snapshot_restore` unconditionally
   re-captures pool data/meta (:2434/:2439) *and* the task set/fields/id table/rq pod (:2421-2453). A pin
   installed at :1809 would be baked into the immutable `PoolMeta`; and the admitted task would enter the
   captured task array. Both are handled by §M4 (§M4b is the C3 fix).
2. **The scheduler will not accept a current outside the restored set** — `Scheduler::restore_percpu()`
   validates `current[c]` by `id_table_find(t->id) == t` and silently falls back to that CPU's idle task
   (scheduler_snapshot.cpp:150-161). A quarantined task must therefore be **re-admitted** to
   `all_tasks_`/`id_table_` — which is also what `alloc_id()`'s "skip LIVE ids" logic already assumes
   (scheduler_id_table.cpp:73-95, whose comment names this exact crossed-snapshot AP-idle defect).

---

## MECHANISM (normative)

### M0 — The ownership rule and the exact freeze order **(r2: C1)**

**INV-Q-1 (ownership).** The restore may rewind bytes, free-list entries, PTEs or physical frames **only**
for tasks whose TCB pointer is a member of the captured snapshot task array
(`g_snapshot + off_sched_tasks()`, count `*reinterpret_cast<const uint64_t*>(g_snapshot + off_sched_misc())`
— the read `freeze_remote_currents()` already performs at :486-497). Everything else is *foreign*. No site
may invent a second membership notion.

#### M0.1 — Binding order inside `freeze_remote_currents()` (r2)
```
Pass F  (foreign sweep)      -- runs FIRST, populates g_exempt[] + g_skip + g_exempt_count
Pass A  (registry currents)  -- consults quarantined_is() (safe: F already ran)
Pass B  (live superset)      -- skips quarantined_is()
```
- **Why F first:** F's only inputs are the captured array and the live `all_tasks_`; it depends on neither
  A nor B. A depends on F (it must know whether a non-member current is quarantined). Running A first is
  the r1 contradiction: `g_exempt` is empty, so `!member && !quarantined_is(t)` degenerates to `!member`
  and every foreign AP current panics (audit C1). The three calls stay adjacent statements with a comment
  naming this order as load-bearing (same discipline as #678's INV-SMP-RESTORE-1 adjacency).
- **Pass F** iterates `task_at(i)` for `i < task_count()`, applies the §M2 table, and never consults A/B.
- **Pass A** (`c = 1..CONFIG_MAX_CPUS-1`): skip null / `t == current_task()` / bad magic; if `member` →
  the unchanged class-A append (`{c, FROZEN_A, t, ctx, depth}`); else if `quarantined_is(t)` → record
  `c` on that entry and **append nothing** (a quarantined task is never context/scheduling-repaired: nothing
  rewound it, and `repair_frozen_entries`'s INV-7 gate would reject it); else → `frozen_contract_violation`
  (the shape is a registry current that `all_tasks_` does not contain — unquarantinable by construction,
  and correctly fatal).
- **Pass B** keeps r1's membership (RUNNING / idle / AP-queued) and adds `!quarantined_is(t)` to its skip
  clause so a quarantined task is not double-classified.

#### M0.2 — Restore order around the freeze (r2)
```
(a) Scheduler::quiesce_enter()
(b) freeze_remote_currents()            // F -> A -> B   (INV-Q-1)
(c) unpin_stale_exemptions()            // NEW (C4): before the drain, see M5.3
(d) clear deferred-switch globals ...
(e) drain_zombie_list()                 // (r1: :1296) - now able to free un-pinned corpses
... (unchanged middle) ...
(f) PMM quarantine                       (L3 stack frames + L4 tables)
(g) kslot quarantine                     (L2, no-op for the admittable class)
(h) MemPool restore data+meta (with g_skip)
(i) scheduler restore_state / restore_task_fields / repair_frozen_entries /
    rebuild_all_tasks / admit_foreign_task  (L0)
(j) publish_carry_live / RSP-match re-id / stack loop / TCB-writer guards
(k) recapture: detach_foreign_task -> all captures -> admit_foreign_task   (M4b, C3)
(l) g_exempt_prev = g_exempt
```

### M1 — Who supplies the skip list, and in what form *(unchanged from r1)*
One supplier: `snapshot_restore()`; `snapshot_create()` passes an empty list. Fixed-capacity POD in
`.bss`:
```cpp
static constexpr size_t kSnapshotSkipMax = CONFIG_MAX_TASKS;   // 64
struct SnapshotSkipList { const void *block[kSnapshotSkipMax]; size_t count; void clear() noexcept; };
```
Type-agnostic on purpose: `MemPool` never learns what a TCB is. TCB/magic/id/state/object validation is
the harness's (§M2); the memory layer validates *block ownership* only (§M3).

### M2 — The complete admission gate **(r2: C2, C10)**

Pass F classifies every live task into exactly one of four rows. The gate is applied **every cycle** to
every foreign task that is still alive (a previously admitted task can leave the RUNNING class or acquire an
object later — see the re-check rule).

| Row | Predicate (in this order) | Action |
|---|---|---|
| Z | `state == TERMINATED` or `REAPED` | **skip** — the zombie path owns it: `drain_zombie_list()` at (e) runs **before** every allocator restore and frees it; a terminated task holds no live stack. If it is still `is_current_on_any_cpu`, the drain's own AP-live spare (`scheduler_lifecycle.cpp:301-316`) applies — unchanged behaviour. |
| Q | `state == RUNNING` **and** `is_current_on_any_cpu(t)` or not-registry-current (a RUNNING label is the W1/W2 label of a physical runner, per #678 INV-8) | **admit** (full gate G1-G12 below) ⇒ quarantine |
| P | alive, **not** RUNNING, **and** `MemPool::is_block_pinned(t)` | **fail closed** — it was quarantined in an earlier cycle and has left the admitted class (blocked/ready/sleeping). Rewinding it would dangle a live registry member; keeping it needs object coverage this plan does not have. Panic with reason `quarantined task left the RUNNING class`. |
| S | alive, not RUNNING, not pinned | **skip-and-reclaim** (pre-#704 behaviour, and provably safe — see the evidence column below) |

**Evidence for row S (the audit demanded a proof, not an assertion).** A task that is not executing holds no
live state that the boundary can destroy:
- Its TCB block is unreferenced once `restore_state()` reinstalls the captured task array and id table (no
  `all_tasks_`/id-table/queue entry survives; `rebuild_all_tasks()`/rebuild_ready_queue() route only on the
  restored set), so rewinding its bytes and freeing its block cannot be observed.
- Its attached objects (`task_obj_head_`, task.hpp:1112-1119) are reachable **only** from its own TCB (the
  list is documented as the per-task single source of truth, walked by `cleanup()`), so orphaning them is a
  bounded leak that the pool rewind reclaims — not a dangling reference.
- Its IPC wait state cannot dangle: `blocked_on_queue` points *into another TCB's* MessageQueue
  (task.hpp:1127-1132), and that queue is itself rewound to the snapshot bytes by the same restore, so the
  sender list reverts to a state that never contained this (post-capture) task.
- Its timer/wheel/sleep registrations are reset unconditionally (`TimerWheel::snapshot_reset`,
  `PosixTime::snapshot_reset`, test_isolate.cpp:1334/:1349).
- **(r3, D5) It can never be re-dispatched after the boundary**: every re-enqueue / armed-target path
  resolves its target through `find_task()` against the **restored** id table (`scheduler_id_table.cpp:37-39`),
  so a non-member foreign task cannot be re-added to a run queue — the wakeup is lost, the task is not
  resurrected, and nothing re-establishes a reference to its block. That gate, not the queue rewind alone, is
  what makes "never re-dispatched" true.

**The object/handle gate (row Q only — the audit's C2 second half).** A *running* task can touch its
attached state at any instant, so admittance requires all of:
| Gate | Check | Failure |
|---|---|---|
| G7 | `t->task_obj_head_ == nullptr && t->task_obj_tail_ == nullptr` | fail closed: `pool-backed object attached (task_obj_head)` |
| G8 | `t->buf_list_head == -1` (`BufferPool` handles are rewound at step (f)/BufferPool restore) | fail closed: `buffer handle held` |
| G9 | `t->blocked_on_queue == nullptr && t->blocked_next == nullptr && t->blocked_prev == nullptr` | fail closed: `IPC sender-chain linked` |
| G10 | `!t->reply_wait` | fail closed: `reply-wait outstanding` |
Rows G7-G10 are re-checked for every previously quarantined task at every freeze (it is a member, so it
could have acquired an object since); a newly failing gate is row P's fail-closed panic.

**The rest of the gate (G1-G6, G11-G12) — unchanged in intent from r1, hardened per C10:**
| Gate | Check (fail closed on any failure) |
|---|---|
| G1 | `magic == TCB_MAGIC`, `id != UINT64_MAX` |
| G2 | `!is_user_` (a user task adds cloned PML4 user entries, user stack frames and user pages — out of scope by decision, see OPEN QUESTIONS) |
| G3 | `stack_phys_ != 0`; `kernel_stack`/`kernel_stack_top` **page-aligned** and in the kernel half (≥ `arch::HHDM_OFFSET`); `pages = (top - base)/PAGE_SIZE` in `1..64` (tier-sized, INV-BUD-9 — never `CONFIG_STACK_SIZE`) |
| G4 | `PMM::quarantine_frames_validate(stack_phys_, pages) == OK` (window-contained, not `handover_owns`, **not** inside `[pool_start(), pool_end())` — the pool bitmap is recaptured every cycle and would make the exemption permanent) |
| G5 | `page_table_ != 0` and `n = VMM::quarantine_private_tables_validate(page_table_)` with `n >= 1` (L4). **`n` is recorded in the entry as `table_frames`** and the apply call must return exactly `n` (r3, D2: the count is the freeze-time contract, not an unchecked post-hoc value) |
| G6 | `kstack_slot_va_ == 0` **or** (page-aligned, wholly inside the window, and `kstack_slot_size_ == round_up(pages*PAGE, PAGE) + PAGE`). `slot_va == 0` is the legitimate HHDM-fallback layout (task.cpp:1509-1516) and also the riscv64 resting state. |
| G11 | `MemPool::snapshot_skip_validate(...) == OK` (§M3) |
| G12 | **(r4, E2) snapshot-count formulation — the only unambiguous one:** `snapshot_set_size + |Q| <= CONFIG_MAX_TASKS`, where `snapshot_set_size` = the captured task count (the `:486-490` read) and `|Q|` = row-Q admits **of this freeze**. Rationale: the restore installs a set of `snapshot_set_size` tasks and each row-Q admit is **appended** to it, so the post-admit size is exactly that sum; `AllTasksRegistry::rebuild()` has a hard `buf[CONFIG_MAX_TASKS]` bound (all_tasks_registry.cpp:249-257). Neither r3's "`task_count()` + new admissions" (every row-Q candidate is already inside `task_count()`, so it was vacuous) nor r2's form is used. **Admit-failure path: `admit_foreign_task()` returning false is fail-closed — panic** (step 29); the admit-time `size >= MAX_TASKS` + checked-insert-with-undo is the *real* enforcement and G12 is the freeze-time pre-check that keeps that panic from firing after the world is half-rewound |

**Placement:** all of it runs inside Pass F, i.e. before any restore step (INV-Q-12 unchanged). A rejected
task panics with the failed gate named.

### M3 — How the list is validated (fail-closed, before any byte is written) *(unchanged from r1)*
`MemPool::snapshot_skip_validate(const SnapshotSkipList &, size_t &bad_index)` → `MemPoolError`, taking
`mempool_lock_`, checking in order: `count <= kSnapshotSkipMax` (`EXEMPT_OVERFLOW`); `block != nullptr`
and `find_owner_pool` hit (`INVALID_PTR`); block-base aligned and `block_idx < block_count`
(`EXEMPT_UNALIGNED`); **live-bitmap ownership** `!is_block_freed(block_idx)` (`EXEMPT_FREED` — the
VULN-008 check, done in the validator); no duplicate `(pool,idx)` (`EXEMPT_DUPLICATE`). `MemPool` never
panics for a caller-supplied list (`CODING_STYLE` §5.1); the harness converts a non-OK code into
`frozen_contract_violation()` with `error_string<>()` in the message.

### M4 — Persistence across cycles *(r1 rule, + M4b for C3)*
**The exemption never persists. It is re-derived per restore, rolls back on the first cycle in which the
task is no longer live-foreign, and is never captured.** Installed by `restore_pool_meta` (L1) /
`kslot_quarantine` (L2) / `quarantine_frames` + `VMM::quarantine_private_tables` (L3/L4) during restore
N; discarded unconditionally at the top of restore N+1 because each installer overwrites its state from the
immutable snapshot before applying the new list ⇒ **a stale exemption is impossible by construction**
(INV-Q-6). Contrast with the baseline TCB pins, which *are* permanent by design (captured inside
`snapshot_create`'s pin loop, :791-797, before the meta capture at :840); #704 changes none of that.

#### M4b — The recapture must not capture the foreign task **(r2: C3)**
Because the admitted task is a `all_tasks_` member from step (i) onward, the recapture at :2367-2464 would
otherwise write it into `tasks_snap`/`idtable_snap`/`task_fields`/`rqpod` — after which cycle N+1 sees it
as a **member** (Pass F skips it, no re-quarantine, no panic) while its pool bytes are excluded by the skip
list ⇒ silent stale-member corruption, exactly the guarantee failing open.

**Chosen: exclude it, for the whole capture set.** Before `Scheduler::capture_state(...)` (:2421) run
`Scheduler::detach_foreign_task(*t)` for every `g_exempt` entry; after the last capture that walks the
registry (the `PMM::capture_pool_snapshot` at :2463 — which does not walk tasks, so the re-admit can follow
`capture_rqpod` at :2453) run `admit_foreign_task(*t)` again. That keeps **every** captured array
self-consistent (they all walk the same filtered registry), avoids the field-array misalignment that any
post-hoc filtering would cause (`capture_task_fields` indexes in task order; `restore_task_fields` re-applies
by the same index), and makes the property *stable*: the task is never part of the captured world, so it is
foreign at every future freeze and every future boundary re-quarantines it.
- Idempotence: `id_table` removal sets `ID_TOMBSTONE` at the task's probe slot (scheduler_id_table.cpp:112-116)
  and re-insertion walks to that same slot ⇒ no tombstone accumulation across cycles.
- Premise (stated): the detach window is inside the quiesce window with the BSP IF=0, and nothing in it
  resolves a task by id on behalf of the AP.

**Rejected alternatives, recorded:** (i) *re-derive membership from a create-time baseline record* — the
task's captured fields would then be re-applied over a task that keeps running (the #678 defect class:
a stale `context`/`state` on a live runner); (ii) *capture the foreign task faithfully* (bytes + fields) —
identical defect, now with the whole boundary depending on it; (iii) *fail closed at recapture* — safe but it
would make the shape single-boundary and test 8(vi) unpassable, contradicting the issue's intent.

### M5 — Lifecycle: admission, removal, dead-block reclaim **(r2: C4)**

**M5.1 — `admit_foreign_task`** (public test-isolation seam, scheduler_test registry file):
```
if (!validate_task_ptr(t)) return false;                      // G1
if (find_task(t->id) == t) return true;                       // idempotent
if (all_tasks_.size() >= MAX_TASKS) return false;             // G12 (belt; freeze checked it)
all_tasks_.append(t);                                          // sets valid pri_next_/pri_prev_/all_bucket_
if (!id_table_insert(t->id, &t)) { all_tasks_.remove(t); return false; }   // C10: return CHECKED, undo on failure
if (t->id >= next_task_id_) reset_next_task_id(t->id + 1);     // alloc_id() also skips live ids
t->state = RUNNING;
if (t->in_ready_queue_) ... clear flags;  runq_next_/runq_prev_/edf_next_/edf_prev_ = nullptr;
return true;
```
**pri links stay VALID** (C4): `append()` rewrites both links and `all_bucket_` against the *restored* list,
so a later `AllTasksRegistry::remove()` takes its normal path (all_tasks_registry.cpp:85-107) — r1's
neutralisation forced the early return at :89-90 and made an admitted task permanently unremovable. Only the
**runq/edf** links are neutralised: they point into pre-restore queue nodes that no longer exist, and the
queue flags must match (`in_ready_queue_`/`in_edf_queue_` cleared). `safe_tcb` already guards a stale
splice on the remaining pri links.
**`detach_foreign_task`** is the exact inverse: `all_tasks_.remove(t)` + `id_table` tombstone
(`id_table_remove`), no field writes. Both are no-ops for a task that is not a member.

**M5.2 — Naming the lock-free premise (C10).** Both seams mutate `all_tasks_`/`id_table_` without
`scheduler_lock_`; they are called only from inside the BSP IF=0 quiesce window, and only for a task that
the AP cannot be creating/registering (it is the task itself, already registered). The **healthy-suite
premise** of #678 INV-6 applies and is named here, **widened to the registry itself (r4, E5 second half)**:
no in-window block/dispatch of the quarantined task, no concurrent `add_task`/`terminate` for it, **and no
AP-side task creation or destruction at all** — an AP `add_task`/reap racing Pass F's `task_at()` iteration
is the same hazard class the premise already covers for the quarantined task (and is the same assumption the
pre-#678 snapshot already makes when it captures the task array, test_isolate.cpp:2411-2424). Value-
idempotence alone would not cover a structural append; the quiesce + single-writer premise does.
**(r3, D4) Precedent cites, with their roles separated:** `SmpQuiesceGuard` at
`test_smp_sched.cpp:80-85` is the **RAII primitive** (definition — enter/exit pairing, no sleeps or polls
may span the window); `test_smp_sched.cpp:622-623` is the **usage example** the form is copied from (a test
holding the quiesce window across synchronous queue surgery). The first cite justifies the construct, the
second justifies this plan's in-window registry surgery.

**M5.3 — `unpin_stale_exemptions()` (new; runs at (c), before the drain).** `g_exempt_prev` holds the
previous cycle's `{block, t}` set. For each prev entry whose block is **not** in this cycle's `g_exempt`:
```
if (!p.t) { MemPool::unpin_block(p.block); continue; }
if (p.t->magic != TCB_MAGIC) { unpin; continue; }                 // block already gone: pin is stale
if (Scheduler::is_current_on_any_cpu(p.t)) { one-shot log "stale exemption still current: kept"; continue; }
if (p.t->state == TERMINATED || p.t->state == REAPED ||
    Scheduler::find_task(p.t->id) != p.t) { MemPool::unpin_block(p.block); }
else { one-shot log "stale exemption alive: kept"; }              // unreachable by M2, kept as a belt
```
Why before the drain: `drain_zombie_list()` **rotates past pinned corpses forever**
(`if (MemPool::is_block_pinned(task))`, scheduler_lifecycle.cpp:319-331, "Baseline-owned (pinned) zombies
are never freed") and `MemPool::free()` warn-and-keeps a pinned block (mempool.cpp:162-172). Without this
step a joined task's block would be stranded for the rest of the boot and test 8(vi) would be unpassable.
Ordering is therefore binding: unpin → drain → (the drain frees and poisons normally, `track_mempool_free`
included) → the pool restore rewinds the now-free block. Roll-back of a dead task's block happens on the
**same** boundary that observes its death, which is what test 8(vi) asserts.
**Safety of unpinning:** a `g_exempt_prev` block was allocated after the snapshot, so it can never be a
baseline task's block (baseline blocks were allocated before it and are pinned at create), and the guards
above refuse any entry that could still be running.

### M6 — Single-CPU behaviour **(r2: C9, rescoped)**
On 1 CPU `current_on_cpu(1..7) == nullptr`, so no foreign task can be a registry current; **for a joined
suite** the foreign set is empty and the mechanism is a structural no-op (empty skip list = byte-identical
memcpy paths; `quarantine_frames`/`quarantine_private_tables`/`kslot_quarantine` uncalled). An
**unjoined** test task on the BSP is foreign on *any* CPU count and is quarantined identically — that is the
mechanism working as designed, not a no-op, and it is exercised on single-CPU boots too (which is a
*coverage* benefit: the code path is not AP-exclusive). The r1 claim of an unconditional no-op is withdrawn.

### M7 — No new lock, no new allocation, no AP-dependent wait *(unchanged from r1)*
`mempool_lock_` (already held by all four pool entry points), `pmm_lock_` (already held by the PMM seams),
the `arch::IrqGuard` the kslot policy already uses (task.cpp:830/:851/:862), and VMM's existing table-walk
seams. No path takes two of them at once; no lock is held across a cross-CPU wait; every loop is bounded
(`POOL_COUNT`=9, `block_count <= 320`, `CONFIG_MAX_TASKS`=64, `KSLOT_POOL_SIZE`, riscv L0[0] ≤ 513 pages,
bounded by `VMM`'s walk). No allocation: all lists are fixed `.bss` arrays.


---

## AFFECTED FILES **(r2: +VMM seam)**

- `src/kernel/memory/mempool_errors.hpp` — four new codes (`EXEMPT_OVERFLOW`, `EXEMPT_UNALIGNED`,
  `EXEMPT_FREED`, `EXEMPT_DUPLICATE`; the not-pool-owned case reuses `MEMPOOL_ERR_INVALID_PTR`).
- `src/kernel/memory/mempool.hpp` — `SnapshotSkipList`/`kSnapshotSkipMax`; skip-aware signatures for the
  four capture/restore entry points; `snapshot_skip_validate()`; private `pin_block_exempt_locked()`;
  INV-Q-3/4/14 documented at the declarations.
- `src/kernel/memory/mempool.cpp` — implementations; `pin_block`'s `ENSURE(!is_block_freed)` **unchanged**.
- `src/kernel/memory/pmm.hpp`/`pmm.cpp` — `quarantine_frames_validate()` + `quarantine_frames()` (L3).
- **`src/kernel/memory/vmm.hpp` + `vmm_clone.cpp` (r2, new — L4)** —
  `VMM::quarantine_private_tables_validate(uint64_t pml4_phys)` and
  `VMM::quarantine_private_tables(uint64_t pml4_phys) -> size_t` (frames quarantined, 0 = fail closed).
  `vmm_clone.cpp` is the natural home (it is the allocator of exactly these pages);
  **no new .cpp file ⇒ no `gen.mk` regeneration and no build-system change.**
- `src/kernel/task/task.hpp`/`task.cpp` — `kslot_quarantine()` (L2); no backend TU change.
- `src/kernel/task/scheduler.hpp` + `scheduler_registry.cpp` (or the existing scheduler test-seam TU) —
  `admit_foreign_task()` and `detach_foreign_task()` (L0, §M5.1). `restore_percpu`/`restore_state`
  untouched (option (e) still rejected).
- `src/kernel/test/test_isolate.cpp` — the whole harness half (§STEP P4).
- **`src/kernel/test/test_isolate.hpp` (r3, D4 — was missing)** — declare the QE-facing test-only predicate
  `bool snapshot_foreign_admissible(const TaskControlBlock &t, const char **reason)` used by test 9 (thin
  wrapper over G1-G12 + the row-P rule, no side effects), beside the existing `snapshot_create`/
  `snapshot_restore` declarations (test_isolate.hpp:29-30).
- `docs/specs/test-harness.md` — §1, §2.2, §2.3 (order + the four layers + the unpin-before-drain rule),
  §3 (declared leak), §7 (INV-Q rows).
- `audits/plan-704.md` — this artifact.

Not touched: asm, arch HAL, build system, snapshot layout, `test_*.cpp` (QE-owned).

---

## INVARIANTS & CONCURRENCY BOUNDARIES **(r2: INV-Q-2 rewritten, INV-Q-13..17 new)**

- **INV-Q-1 (ownership — unchanged).** As §M0.
- **INV-Q-2 (layer completeness, r2 — now provable per arch).** For every quarantined task, **all four**
  layers are exempted in the same restore, or the shape fails closed before any restore step:
  L1 block (§P1), L2 slot *if it has one* (G6 — vacuous for the admittable class, see P2), L3 stack frames
  (`stack_phys_`, contiguous), L4 page tables (`page_table_` + everything `clone_kernel_pml4` allocated,
  enumerated by `VMM`). Enforced structurally: the freeze admission validates every layer's prerequisites
  (G3-G6, G11) *before* appending to `g_exempt[]`, and the P4 landing gate forbids merging the retirement
  without P1-P4's production halves.
  **(r3, D2) ONE failure disposition:** validation happens **once, at freeze**, and that is where the
  fail-closed panic lives; at **apply** time a failure return is *impossible by design* (the freeze-time
  `table_frames` / `pages` are re-checked against values that cannot change — the PMM window, pool and
  handover bounds are `constinit` boot constants, and the L4 set is structurally bounded at
  1 + 1 + 512 = 514 = cap), so an apply failure is an `ENSURE`-class panic (`CODING_STYLE` §5.1). **There is
  no log-and-continue path and no `record_failure` path anywhere in the quarantine.**
  **(r4, E1/E6) Two mechanical guards on top of that rule:** every public quarantine entry point acquires at
  most **one** lock and never calls another public validator while holding it (lock-free validator +
  lock-once applier, step 14), and every apply site is followed by a `CONFIG_DEBUG` **post-condition
  tripwire** (step 31b) that asserts the *effect* per entry, so a call site that forgot its skip list, or was
  edited to a defaulted one, fails loudly in debug instead of degrading to an unprotected boundary.
- **INV-Q-3 (block state after the pool restore — unchanged).** Skipped block: `!freed ∧ pinned ∧
  off-free-list ∧ free_count accounted`, established by *clearing the freed bit before setting the pin* so
  the existing rebuild loop (`if (is_block_pinned(j)) continue;`, mempool.cpp:302-303) excludes it.
- **INV-Q-4 (`pin_block`'s gate untouched — unchanged).** The exemption uses `pin_block_exempt_locked()`
  only; VULN-008 stays closed.
- **INV-Q-5 (persistence = roll-back, re-derived — unchanged).** As §M4; plus M4b so the property cannot be
  laundered by the recapture.
- **INV-Q-6 (no stale exemption — unchanged).** Each installer overwrites its own state from the immutable
  snapshot before applying the current list.
- **INV-Q-7 (registry coherence — r2 rewrite, C4).** An admitted task is appended **after**
  `rebuild_all_tasks()` with **valid pri links** (so `remove()` works normally at any later terminate),
  CLEARED runq/edf links+flags (so no splice into a pre-restore queue), `state = RUNNING`, present in
  `id_table_` (checked insert) and below `next_task_id_`. Its removal path is the ordinary one; nothing in
  the harness ever relies on `remove()`'s early-return branch.
- **INV-Q-8 (accounting — unchanged).** No tracker mutation on the exempt path; counters are baseline-rewound
  (`:1361-1369`) before the allocator restores ⇒ the leak is invisible to the counters, cannot be
  double-counted, and is bounded (1 block + stack_pages + 1 PML4 + riscv subtree + 1 slot per **executing**
  foreign task).
- **INV-Q-9 (no AP wait; bounded write set — unchanged, premise named per C10).** §M5.2.
- **INV-Q-10 (stack-loop byte safety — unchanged, rationale re-anchored).** The loop must skip an entry whose
  saved `kernel_stack` VA lies inside any quarantined task's `[kernel_stack, kernel_stack_top)`. Note the
  *actual* mechanism for the admittable class: in-harness stacks are HHDM aliases of the frames
  (task.cpp:1509-1516), so the alias risk is **frame reuse** (the foreign task receiving the frames of a
  baseline task whose stack is in the captured list), not kslot-slot reuse. Both are covered by the same
  VA-range clause.
- **INV-Q-11 (no layout change — unchanged).** All skip/quarantine state lives in harness `.bss`;
  `off_*`/`total_size()` untouched ⇒ snapshot-buffer compatible.
- **INV-Q-12 (freeze-before-restore fail-closed — unchanged).** All gates run in Pass F; an unquarantinable
  shape panics before any restore step, with the failed gate named.
- **INV-Q-13 (recapture exclusion, r2 — C3).** Between `detach_foreign_task()` and the matching
  `admit_foreign_task()`, **no** capture entry point runs that walks `all_tasks_`/`id_table_`: the
  captured task array, id table, task-fields array and per-CPU rq pods must all describe the same filtered
  set. Binding by source adjacency inside the recapture block, with the comment naming it.
- **INV-Q-14 (capture aliasing contract, r2 — C8).** `capture_pool_meta`'s skip copies the block's bit
  *from the destination `out`* back over the freshly captured scratch. This is well-defined **only because
  `out` aliases the snapshot buffer and the bits it currently holds are baseline by the INV-Q-5 induction**
  (every capture is either `snapshot_create`'s first capture, or a recapture that follows the restore which
  wrote those same bits). Two prohibitions follow: `MemPool` must never read the snapshot buffer for a skip
  decision (layering — it only ever sees the `out` it was handed), and the copy must never be dropped
  (that would launder the live exemption into baseline state).
- **INV-Q-15 (state-class stability, r2 — C2/C4).** A task is quarantined for as long as it is **alive and
  foreign**; a previously quarantined task that leaves the RUNNING class (or acquires a gated object) is a
  **fail-closed** shape, never a silent rewind (row P). Detected by the pinned bit, which is the only
  cross-cycle evidence needed — no history array.
- **INV-Q-16 (dead-block reclaim, r2 — C4; r3 adds the rollback rule).** `unpin_stale_exemptions()` runs
  **before** `drain_zombie_list()`; therefore (a) the drain's pinned-rotate-skip can never strand a quarantine
  corpse, (b) a joined task's block is freed and poison-tracked by the ordinary path, and (c) roll-back is
  observable on the first boundary after the task dies. **No live foreign block is ever unpinned**: the
  guards of §M5.3 refuse anything that may still be executing, and a `g_exempt_prev` block can never be a
  baseline block (allocated post-capture; baseline blocks are pinned at create).
  **(r3, D1) No build of this tree — shipped, hot-fixed or rolled back — may exist with pins installed and no
  unpin path.** Dropping the unpin while keeping the pins turns a stranded corpse into a *recycled live
  block*: `restore_pool_meta`'s bitmap write clears the pin and frees the block while `all_tasks_` still lists
  the corpse, the block is recycled onto a new TCB, and a later drain frees that live task's block. The unit
  of rollback is therefore the whole of P4 (see ROLLBACK).
- **INV-Q-17 (single-CPU honesty, r2 — C9).** As §M6: no unconditional no-op claim.
- **Concurrency boundary summary (unchanged).** BSP IF=0 (`arch::IrqGuard` :1197, `[IRQ-INV]` net :1204);
  `quiesce_enter()` is the first scheduler-touching statement (:1283); the AP keeps running the foreign task
  and its ISRs for the whole window; every decision is sampled once in Pass F and never re-read from
  AP-mutable state.

---

## STEP-BY-STEP CHANGES

Anchors are current-tree lines; re-anchor by the quoted landmark comments.

### P1 — MemPool snapshot-skip list (production; inert with an empty list) — **unchanged from r1**

1. **`mempool_errors.hpp`**: add, after code 7, `EXEMPT_OVERFLOW, 8`, `EXEMPT_UNALIGNED, 9`,
   `EXEMPT_FREED, 10`, `EXEMPT_DUPLICATE, 11` with messages ("Snapshot skip list too long" /
   "Snapshot skip: pointer is not a block base" / "Snapshot skip: block is on the free list" /
   "Snapshot skip: duplicate block"). `error_string` follows the X-macro automatically.
2. **`mempool.hpp`**: `kSnapshotSkipMax = CONFIG_MAX_TASKS` + `struct SnapshotSkipList` per §M1 in the
   test-isolation group (:197), documented as *"filled by `snapshot_restore()` only … an empty list is the
   production/joined-suite path and must be byte-identical to pre-#704 behaviour."*
3. **`mempool.hpp`**: the four declarations take `const SnapshotSkipList &skip = SnapshotSkipList{}`
   **(r3, D1: the default is load-bearing — it is what makes a P4-only revert compile and inert; the code
   audit must still verify every *shipped* call site passes its list explicitly, so the default is a rollback
   affordance, not a convenience)**; add
   `snapshot_skip_validate(const SnapshotSkipList &, size_t &bad_index) noexcept` (doc listing §M3's five
   checks + INV-Q-3's post-condition) and private `pin_block_exempt_locked(size_t pool_idx, size_t
   block_idx) noexcept` beside `push_block_locked` (:289) with the INV-Q-3/4 rationale.
4. **`mempool.cpp` — `capture_pool_data`** (:316): whole-pool `memcpy` when no skip hit; per-block copy
   otherwise; hits leave the destination bytes **untouched**.
5. **`mempool.cpp` — `capture_pool_meta`** (:256): capture into a `.bss` static `PoolMeta` scratch, then
   for each skip hit copy the **old `out` bit** (freed + pinned word) back over the scratch, then
   `out = scratch`. **Comment must name INV-Q-14** (the aliasing contract) — *r2: C8*.
6. **`mempool.cpp` — `restore_pool_data`** (:330): same shape as step 4, hits not written.
7. **`mempool.cpp` — `restore_pool_meta`** (:272): after the two `write_*_bitmap` calls (:283-288) and
   **before** the rebuild loop (:299-310), apply each hit through `pin_block_exempt_locked` (clear freed →
   set pinned, no `ENSURE` on the freed bit, comment saying so). No other line changes.
8. **`mempool.cpp` — `snapshot_skip_validate`**: `IrqSpinLockGuard`, the five §M3 checks in order, sets
   `bad_index`, side-effect free.
9. **`mempool.cpp` — `pin_block_exempt_locked`**: `ENSURE(pool_idx < POOL_COUNT)`,
   `ENSURE(block_idx < block_count)` (both impossible-by-design: they come from `find_owner_pool`), then
   `clear_block_freed` + `set_block_pinned`.

### P2 — kslot slot quarantine (production; **expected-dead insurance** for the admittable class) — *r2: C7*

10. **`task.hpp`** (`/// @name kslot snapshot support`, :1665-1680): declare `bool kslot_quarantine(uint64_t
    slot_va, uint64_t slot_size, uint64_t stack_phys, size_t stack_pages) noexcept` with a doc block that
    **(a)** states the contract (purge the restored free list of overlapping entries, raise the bump floor,
    re-map the stack pages via `kslot_backend::map_window_page`, must run after
    `kslot_snapshot_restore()`), **(b)** states that it is **currently unreachable for admittable shapes**
    because in-harness `create()` takes the HHDM fallback (`if (!Scheduler::in_test_harness())`,
    task.cpp:1492-1508) ⇒ `kstack_slot_va_ == 0`, and **(c)** names the triggers that would re-activate it:
    a boot-time (pre-harness) task dispatched to the AP, a future in-harness kslot enablement, or user tasks
    becoming admittable.
11. **`task.cpp`** (after `kslot_snapshot_restore`, :932): implement per step 10 — `arch::IrqGuard`; reject
    `slot_va == 0`/misalignment/out-of-window; unlink every `s_kslot_list`/`s_kslot_pool` entry whose
    `[va, va+size)` intersects the slot (bounded by `KSLOT_POOL_SIZE`, returning them to
    `s_kslot_free_head`); raise `s_kslot_bump` to `slot_va + slot_size`; re-map
    `slot_va + PAGE + i*PAGE -> stack_phys + i*PAGE` for `i < stack_pages` (guard page stays unmapped).
    **Hazard note in the comment (C7):** the re-map is a BSP-local PTE rewrite + `invlpg` with **no AP
    shootdown**; a stale TLB entry masks the change (luck) and a stale-PTE alias is silent — if this path
    ever becomes load-bearing, it must be replaced by a skip *inside* `kslot_snapshot_restore` (no
    erase-then-remap window) or by a broadcast invalidation. Tracked in the follow-up issue.
12. No backend change: `map_window_page` already invlpg's and is a no-op out of window (x86_64
    kslot_backend.cpp:117-135), which step 11's validation excludes.

### P3 — PMM frames (L3) + VMM page tables (L4) — *r2: C5*

13. **`pmm.hpp`** (test-isolation group, :349-363): declare `quarantine_frames_validate(uint64_t
    first_phys, size_t pages)` and `quarantine_frames(uint64_t first_phys, size_t pages)`, both returning
    `errors::PmmError`. Doc: validate = page-aligned, `pages` in `1..64`, wholly inside
    `[window_base_page_, window_end_page_)`, not `handover_owns()`, **not** intersecting
    `[pool_start(), pool_end())`; apply = per frame, if `!bitmap_test(i)` then `bitmap_set(i)` (the
    paired helper that maintains `free_pages_` *and* INV-PMM-1's window-clear counter — never poke the bitmap
    directly), clear any USER owner bit; idempotent.
    **(r4, E1) Lock discipline, stated in the header doc:** `quarantine_frames_validate` is **lock-free** by
    contract — it reads only its arguments plus **boot-immutable** state: the `constinit` window bounds
    (`window_base_page_`/`window_end_page_`, pmm.hpp:456-458), the `constinit` pool bounds
    (`page_table_pool_start_`/`page_table_pool_end_`, :439-441), and `handover_owns()`, which is itself
    documented lock-free ("the table is written once at freeze (boot, single thread) and never mutated after",
    pmm.cpp:719-729). `quarantine_frames` **acquires `pmm_lock_` exactly once** and must not call the public
    validator while holding it (see step 14).
14. **`pmm.cpp`** **(r4, E1 — the composition is non-nesting by construction)**: implement both beside
    `restore_pool_snapshot` (:1562-1577) as a **free-standing lock-free validator** plus an **applier that
    takes `pmm_lock_` exactly once**:
    ```
    // ONE private core. Lock-free by contract: it reads only its arguments and the constinit bounds.
    // The apply=true branch MUTATES the bitmaps and therefore REQUIRES pmm_lock_ held by its caller;
    // it never takes the lock itself and never calls a public entry point.
    static errors::PmmError quarantine_core(uint64_t first_phys, size_t pages, bool apply) noexcept;

    errors::PmmError PMM::quarantine_frames_validate(uint64_t first_phys, size_t pages) noexcept {
        return quarantine_core(first_phys, pages, /*apply=*/false);   // no lock taken at all
    }
    errors::PmmError PMM::quarantine_frames(uint64_t first_phys, size_t pages) noexcept {
        sync::IrqSpinLockGuard lock(pmm_lock_);                      // the ONLY acquisition on this path
        return quarantine_core(first_phys, pages, /*apply=*/true);   // no nested take
    }
    ```
    **Why this shape is mandatory (state it in the comment):** `SpinLock::lock_irq_atomic()` spins with no
    owner check and no timeout (spinlock.hpp:94-117) and the outer guard has already masked interrupts, so a
    second acquisition of `pmm_lock_` from inside it can never be released — a deterministic **self-deadlock
    on the first quarantined boundary**. The applier therefore repeats the (cheap, argument-only) checks in
    its lock-free core instead of calling the public validator; the *authoritative* validation remains the
    **freeze-time** G4 call (step 19), where the panic lives (INV-Q-2, r3/D2).
    Same rule, other two layers: **VMM** holds no lock across its per-frame calls (step 16, sequential
    take/release); **MemPool** is unaffected — its validator is called by the harness with **no** lock held
    (it takes `mempool_lock_` itself), and its applier never calls back into a validator.
15. **`vmm.hpp`** **(r3, D2)**: declare `static size_t quarantine_private_tables_validate(uint64_t
    pml4_phys) noexcept;` and `static size_t quarantine_private_tables(uint64_t pml4_phys) noexcept;` in the
    test-isolation group, with the doc: *"issue #704 L4. **Validate** returns the number of frames it *would*
    quarantine and writes nothing (0 = rejected/not enumerable ⇒ the caller fails closed at freeze); **apply**
    returns the number of frames quarantined, which must equal the validate value. Enumerate the PMM-owned,
    task-private page-table pages reachable from this PML4: the PML4 itself on every arch, plus (riscv64) the
    deep-copied L0[0] subtree allocated by `clone_kernel_pml4` (vmm_clone.cpp:69-135). Boot-shared lower-half
    tables copied by value are **not** quarantined (boot pages, not task-owned).
    **Bound is structural, not defensive: PML4 + ≤1 L1 + ≤512 L2 = ≤ 514 frames = `kMaxPrivateTableFrames`**
    (declare the constant next to the seam, so every future layer has one place to add its own derivation) — an L1 has exactly 512
    entries, each either a leaf or one L2, so the set cannot exceed 1 + 1 + 512; the cap is the *derivation*
    of that maximum, not a budget, and cap-exhaustion therefore cannot occur. A non-1 count on x86_64/aarch64
    is a defect, not a shape."*
16. **`vmm_clone.cpp`**: implement, re-using the file's own descriptor helpers (`PAGE_PRESENT`,
    `PAGE_USER`, read/write/exec masks, `VMM::sv39_pte_phys`) so the arch decoding stays where
    `clone_kernel_pml4` already does it (no arch `#if` outside this TU).
    **(r4, E1) Lock discipline:** the walk reads page tables through the HHDM alias exactly as
    `clone_kernel_pml4` does (**no VMM lock**, no `pmm_lock_`), and each frame is quarantined by a
    **sequential** `PMM::quarantine_frames(phys, 1)` call that takes and releases `pmm_lock_` on its own.
    There is therefore no nesting, no lock order between VMM and PMM, and no lock held across the walk — which
    is also why the walk's `ENSURE(count <= kMaxPrivateTableFrames)` cannot interact with the PMM path:
    - x86_64/aarch64: validate the PML4 is a window page and not already quarantined; return 1 after
      `PMM::quarantine_frames(pml4_phys, 1)`; document why the kernel-half entries are boot-shared by value
      (task.cpp:1519-1524) and the user entries are zero for a kernel task (G2 excludes user tasks).
    - riscv64: quarantine the PML4, then walk `L0[0]`: 1GB leaf / absent ⇒ done; table ⇒ quarantine the L1
      page and every present L2 page it points at. **No partial-quarantine branch is needed (r3, D2):** the
      walk is bounded by the structure (≤ 512 L2 entries per L1), so the apply either completes or the
      freeze-time validate already refused the shape. If a defensive bound is kept, hitting it is
      `ENSURE`-class (impossible by design), never a silent 0.
17. **No new TU** ⇒ no `gen.mk`/meson change; `vmm_clone.cpp` already includes `pmm.hpp` (:22).

### P4 — harness: admission, wiring, panic retirement, spec

18. **State** (beside `g_frozen`, :408-418): `struct ExemptEntry { uint64_t cpu; TaskControlBlock *t;
    void *block; uint64_t stack_phys; uint64_t stack_pages; uint64_t pml4; uint64_t slot_va; uint64_t
    slot_size; uint64_t table_frames; };`  (pml4 = the freeze-time `t->page_table_`; table_frames = the
    freeze-time L4 validate count — the apply-time contract of step 25, r3/D2)
    `static ExemptEntry g_exempt[CONFIG_MAX_TASKS]; static uint64_t g_exempt_count;`
    `static struct { void *block; TaskControlBlock *t; } g_exempt_prev[CONFIG_MAX_TASKS];`
    `static uint64_t g_exempt_prev_count;` `static MemPool::SnapshotSkipList g_skip;` (all `.bss`).
    Helpers: `quarantined_is(const TaskControlBlock*)` (pointer scan, early-out),
    `quarantined_kstack_covers(uint64_t va)` (INV-Q-10), `exempt_admitted_count()` (for G12).
19. **Pass F — the foreign sweep** (new, **first** statement group inside `freeze_remote_currents()` after
    `g_frozen_count = 0; g_exempt_count = 0; g_skip.clear();`):
    - Read the captured array + count once (the reads at :486-490) into locals.
    - For `i < Scheduler::task_count()`: `t = task_at(i)`; skip null/bad magic; if `member_of_captured(t)`
      → continue. Classify by §M2's table (Z/Q/P/S) and act:
      - **Z** → `continue` (drain owns it).
      - **P** → `frozen_contract_violation(t, 0, "quarantined task left the RUNNING class")`.
      - **S** → `continue` (reclaimed by design; add the one-shot
        `[SMP-RESTORE] foreign task id=<id> not executing - reclaimed` for observability).
      - **Q** → evaluate G1-G12 in order; on the first failure `frozen_contract_violation(t, 0, <gate>)`;
        on success: **`entry.table_frames = n`** where `n` is G5's validate return (**r4, E3 — record it
        explicitly on the admit path, before the append**, so step 25's apply-time comparison is never
        against an uninitialised field), then append the entry, push `t` into `g_skip`, one-shot
        `[SMP-RESTORE] quarantined foreign task id=<id> block=0x.. stack=0x.. pages=<n> pml4=0x.. tables=<n> slot=0x..`.
        Record `g_skip.count == g_exempt_count` as a post-condition of the pass (the DEBUG tripwire of
        step 31b asserts it).
    - Note in the comment that row Q's gate includes the **object/handle** gates G7-G10 and that they are
      re-evaluated every cycle (a member can acquire an object later ⇒ row P next time).
20. **Pass A** (:477-506): replace `if (!member) frozen_contract_violation(t, c);` with
    `if (!member) { if (!quarantined_is(t))
    frozen_contract_violation(t, c, "current not in snapshot set"); else { <record cpu>; continue; } }`
    **(r4, E5-adjacent) "record cpu" is a bounded linear scan over `g_exempt[0..g_exempt_count)` comparing
    `entry.t == t`** (no index is carried between passes; the bound is `CONFIG_MAX_TASKS`), writing
    `g_exempt[idx].cpu = c`; if no entry matches (impossible: `quarantined_is(t)` just scanned the same
    array) emit the one-shot `[SMP-RESTORE] quarantined current without entry ptr=0x..` and continue — do
    **not** append a class-A entry in any case.
21. **Pass B** (:511-534): add `quarantined_is(t)` to the skip condition; no other change.
22. **`unpin_stale_exemptions()`** (new static fn, §M5.3) + the call at (c) of §M0.2 and the
    `g_exempt_prev` copy at the end of `snapshot_restore()` (right before the post-check canaries,
    :2467). One-shot logs are per boot (`static bool`, same scope rule as #678 R29b — state it in the
    comment).
23. **`frozen_contract_violation()`** (:453-466): add `const char *reason`; append `" reason="` + reason;
    keep the existing message prefix and the `panic("snapshot_restore: live AP task absent from restored
    snapshot set")` text byte-identical (QE test 8's negative half matches it). Doc: the panic now covers
    only *unquarantinable* shapes, listed by gate id.
24. **`publish_carry_live()`** (:585-...): the `at_freeze` lookup (:592-597) also scans `g_exempt` by
    `cpu`; a quarantined AP current must not be misread as a class-C completion.
25. **PMM quarantine call** **(r3, D2 — ONE disposition: apply failure is fatal)**: new statement between
    the PtPool restore block (:1734-1741) and `PMM::rebuild_free_list()` (:1748): per entry
    `PMM::quarantine_frames(stack_phys, stack_pages)` **and** `n = VMM::quarantine_private_tables(pml4)`
    (L3 + L4), then check `n == entry.table_frames`. **Any non-OK return or count mismatch is
    `panic()`** — the same fail-closed terminator shape as `frozen_contract_violation()`, with
    `reason=quarantine apply failed layer=<L3|L4>`. There is **no** `record_failure` and **no**
    log-and-continue here: a partially quarantined task would keep running with recyclable frames/page tables,
    which is the exact S1 this plan exists to prevent. The comment must state *why it cannot fire*
    (freeze-time validation + `constinit` bounds + the structural 514 cap), i.e. this is an
    impossible-by-design `ENSURE`, not a policy choice.
    **(r4, E3) The structural bound lives at the applier, not only in the rationale:** the call site carries
    the derivation inline (`PML4 + ≤1 L1 + ≤512 L2 = 514 = kMaxPrivateTableFrames`) and the applier holds
    `ENSURE(count <= kMaxPrivateTableFrames)` — that pair is the template any future quarantine layer must
    copy (bound next to the apply, derivation in the comment, `ENSURE` instead of a cap-exhaustion branch).
    `pmm_lock_` is **not** held here: step 14's applier takes it exactly once per call, and this loop issues
    one call per entry (sequential take/release — no nesting, r4/E1).
    **(r4, E6)** Immediately after the loop, the DEBUG tripwire of step 31b asserts the effect for every entry.
26. **kslot quarantine call**: immediately after `kernel::kslot_snapshot_restore(...)` (:1753-1760), per
    entry with `slot_va != 0`; a `false` return is **panic** under the same single rule as step 25 (r3, D2).
    The step-31b DEBUG tripwire covers this site too. `kslot_quarantine` takes only its own `arch::IrqGuard`
    — no nesting with `pmm_lock_`/`mempool_lock_` (r4, E1).
27. **MemPool wiring**: `restore_pool_data(g_snapshot + off_mempool_data(), g_skip)` and
    `restore_pool_meta(i, meta[i], g_skip)` at :1805/:1809; `snapshot_create`'s capture passes `{}`
    (:841-842) and the recapture passes `g_skip` (:2434/:2439) with the INV-Q-5 comment. **All four shipped
    call sites pass their list explicitly** (the `= SnapshotSkipList{}` default exists only for the P4-revert
    state, r3/D1); the step-31b DEBUG tripwire is the mechanical check that they did.
28. **Recapture exclusion (INV-Q-13)**: immediately before `Scheduler::capture_state(...)` (:2421) loop
    `Scheduler::detach_foreign_task(*entry.t)`; immediately after the `capture_rqpod` loop (:2453) loop
    `Scheduler::admit_foreign_task(*entry.t)`. Comment: *"INV-Q-13 — the foreign task must not enter ANY
    captured array; a member at cycle N+1 would be silently rewound while its bytes are skipped (C3)."*
29. **`admit_foreign_task` / `detach_foreign_task`** in the scheduler (`scheduler.hpp` +
    the registry TU), exactly as §M5.1: valid pri links kept, runq/edf neutralised, checked
    `id_table_insert` with undo, `next_task_id_` bumped, `state = RUNNING`, idempotent, no-op for a
    non-member on detach. Doc must name: test-isolation seam only, the healthy-suite premise (§M5.2), and
    that `repair_frozen_entries`' INV-7 gate never applies to these tasks.
    **(r4, E2) Admit-failure path, at both call sites (step 28's re-admit and here): a `false` return is
    fail-closed — `panic` with `reason=admit failed id=<id>`.** G12 makes it unreachable (it pre-checks
    `snapshot_set_size + |Q|`), and the seam's own `size >= MAX_TASKS` + checked-insert-with-undo is the real
    enforcement; a failure therefore means the pre-check was wrong, i.e. a harness bug, and must be loud
    rather than a silently unregistered runner.
30. **Stack loop + TCB writers (r4, E5)**: (a) the kernel-stack loop (:2032-2034) gains
    `quarantined_kstack_covers(saved_kstack)` as its own clause (INV-Q-10, HHDM frame-reuse rationale);
    (b) the "Validate per-task context.rsp" guard and the post-restore frame scan gain `||
    quarantined_is(t)`;
    (c) **the #678 belt branch must exclude quarantined tasks**: its condition becomes
    `else if (!frozen_remote_is(t) && !quarantined_is(t) && t != Scheduler::current_task() &&
    Scheduler::is_current_on_any_cpu(t))`, because a steady-state quarantined AP current *does* satisfy
    `is_current_on_any_cpu` (the carry-live publish just installed it) and would otherwise fire the
    `[SMP-RESTORE] late current id=..` **anomaly** line and run an idempotent re-repair for a normal case.
    For a quarantined match the branch instead emits the one-shot, clearly-labelled
    `[SMP-RESTORE] quarantined current confirmed id=<id>` (informational; the stack is already covered by
    clause (a) and the scheduling state was never rewound, so no repair is due).
31. **Census** (in the `CONFIG_DEBUG` observability block beside `frozen_census_log_once()`, :2409):
    one-shot `[SMP-RESTORE] quarantined n=<count> ids=[..] cpus=[..]` (≤16 ids + `+N more`) and
    `[SMP-RESTORE] reclaimed n=<count>` for the stale-unpin path. Release silent.
    **(r3, D4) Scope, stated once for the whole change:** *every* one-shot in #704 — the quarantine census,
    the reclaimed census, the row-S "not executing - reclaimed" line, the class-C line, the unpin
    kept/unpinned lines, and the M5.3 belt logs — is a `static bool` latch, i.e. **per boot**. Each
    `qemu_test.py` run is a fresh boot, so the gate reads each line's first fire; a *suppressed* second fire
    inside one boot must never be read as "no event" (take evidence from whole-run logs, one boot per run).
    **(r4, E6) 31b — DEBUG post-condition tripwires (every apply site; belt-and-suspenders behind the
    code-audit checklist).** Guarded by `#if defined(CONFIG_DEBUG)`, control-flow-neutral, and **only
    diagnostics** (a failure means "a call site was skipped or defaulted", never a policy decision):
    `ENSURE(g_skip.count == g_exempt_count)` **before** the pool restore (catches a site that forgot the
    list); after `restore_pool_meta` for each entry
    `ENSURE(MemPool::is_block_pinned(entry.block) && !MemPool::is_block_reclaimed(entry.block))`;
    after the PMM apply `ENSURE` every frame of `[stack_phys, stack_phys + pages*PAGE)` reads
    `bitmap_test() == true` **and** every L4 frame the entry recorded is allocated; after the kslot call
    `ENSURE` the slot's stack pages are mapped. These assert the **effect**, so a reverted/edited single site
    fails loudly in debug instead of silently leaving one layer unprotected.
32. **`docs/specs/test-harness.md`**: §2.2 (four-layer ownership statement + "not captured, never
    rewound"); §2.3 (the §M0.2 order verbatim, marking (c) unpin-before-drain and (k) the recapture
    detach/admit as binding); §3 (declared bounded leak, WARN-only); §7 (INV-Q-1..17 rows incl. Q-13/Q-14/
    Q-15/Q-16); §1 (ask (c) hook: *"join/drain before returning remains the contract for every AP-affine
    test; quarantine contains the shape, it does not license abandoning tasks."*).


---

## CROSS-ARCH IMPACT **(r2: L4 is a real per-arch implementation, not a hole)**

| Arch | L1 MemPool | L2 kslot | L3 frames | L4 page tables | Evidence required |
|---|---|---|---|---|---|
| x86_64 | identical | real code, **expected-dead** (in-harness `create()` ⇒ HHDM, `slot_va == 0`) | identical | `VMM::quarantine_private_tables` → 1 page (PML4); kernel-half entries are boot-shared by value (task.cpp:1519-1524), user entries zero for kernel tasks | full: `smp`, `smp_multicpu` (KVM), `mempool`, `pmm`, `memory_static_pools`, `stack_alloc`, `scheduler_core`, `ipc_core`, `selftest` |
| aarch64 | identical | same expected-dead path (same `in_test_harness()` gate; the window backend is real when it applies) | identical | same: 1 page (aarch64 `clone_kernel_pml4` copies kernel entries; kernel-half tables boot-shared) | build+link debug/release; `mempool`, `pmm`, `stack_alloc`, `core_sched`, `selftest`. `smp_multicpu` is a documented hole here (#525) — the code path is shared and compiled, the *test* is out of scope. |
| riscv64 | identical | no-op by construction (`snapshot_bytes() == 0`, riscv64 kslot_backend.cpp:38-40; `wire_window_tables` fails ⇒ `alloc_kslot` 0) | identical | **real walk**: PML4 + the deep-copied `L0[0]` L1/L2 subtree (vmm_clone.cpp:69-135), cap 1+513, cap-exhaustion = fail closed (0) | build+link debug/release; `mempool`, `pmm`, `selftest`, `core_sched`; the L4 unit test runs here (it is the only arch where the walk does more than 1 page) |

Uniform: `CONFIG_MAX_CPUS == 8`, `CONFIG_MAX_TASKS == 64`, `CONFIG_KSTACK_WINDOW_SIZE == 16 MiB`
(nexios_config.h:58/64/1136); `stack_phys_` contiguity at every birth site (task.cpp:1444/:1710);
`page_table_` set at every birth site (:1525). The `L0[0]` descriptor decode lives in `vmm_clone.cpp`,
the same TU that allocates those pages — no arch `#if` is added to the harness, and no fallback branch
exists: a failed validation is the documented fail-closed panic on every arch.

Non-issue, verified: the PCID/ASID allocator is **not** part of the snapshot (only
`arch::pcid_test_reset()`, :1329, a test seam), so a quarantined task's `pcid_` cannot be re-issued —
no context-id aliasing. (State this in spec §7.)

---

## TEST STRATEGY

Stub-first, QE-owned. **The dev lane writes no test code**; the developer supplies the stub bodies +
docstrings, QE implements and runs them on `testbed`.

### 8. `smp_restore_remote_current_survives` — the acceptance test, restructured **(r2: C6)**

A test body cannot assert after it has returned, so the boundary is **driven from inside the body**:
`snapshot_restore(name)` is a public harness entry point (declared `test_isolate.hpp:30`) and calling it
from the body is the same sequence the runner performs — the caller's own frame lives on the *local
current* task's stack, which the restore spares by construction (stack loop `t == current` clause).

**Premises the test must establish (not assume):**
- **P-A** a second CPU is online (else `JARVIS_TEST_PASS` early-return: nothing to assert).
- **P-B (r3, D3)** the abandoned task is the *only* AP-affine runnable task while abandoned, **and nothing
  higher-priority is runnable on CPU1** while it is abandoned — that is what makes the AP keep T as its
  current across post-boundary ticks (so the informational `current_on_cpu(1)` observation and assertion (ii)
  hold); the *asserted* identity in (i) does not depend on this, only the observation does.
- **P-C** the task body is a **pause-spin only**: `while (!stop) { canary_touch(); arch::pause(); }` —
  **no yield, no block, no scheduler call**. (A yield would switch the task away and invalidate any
  "still current" or "rsp unchanged" premise; the assertions below are written to survive a tick switch
  anyway, but the body must not add more.)
- **P-D (r3, D3, scoped)** **no restore runs while a foreign task is live other than the two this test
  issues** — that is the property that matters. The runner's own per-test `snapshot_restore` after the body
  returns runs with T already joined (step 6) and is therefore harmless; the r2 phrasing ("the only restores
  are the two the test issues") was stronger than necessary and is withdrawn.

**Body sequence and its execution sites:**
1. Create the task (kernel, `create`), `set_affinity(*t, 0x2)`, `add_task`, bounded poll until
   `current_on_cpu(1) == t` (the `poll_ap_idle` shape, inverted; test_tlb_shootdown.cpp:134-146 for the
   budget idiom). Record `block = t`, `id = t->id`, `pre_free_count = MemPool::pool_free_count(<TCB pool>)`.
2. The body writes 4 canary words at fixed offsets inside its own stack (near `kernel_stack_top - 256`,
   before any deep call) **exactly once**, then sets a `started` flag. **(r4, E4)** The loop body's
   `canary_touch()` is **verify-only**: it *reads* the 4 words into a checksum/sticky flag and **never writes
   them** — a rewriting canary would overwrite any rewind before assertion (iv) reads it back and make that
   assertion vacuous.
3. The test **abandons** it (no join, no drain).
4. **Boundary 1**: `snapshot_restore("smp_restore_remote_current_survives#1");` ← the execution site.
5. Assertions (all inside the body):
   - **(i) registry identity** — `Scheduler::find_task(id) == t` (*replaces* r1's "== `current_on_cpu(1)`",
     which a timer tick can legitimately break; the id-table hit is exactly what proves re-admission and,
     with it, that `restore_percpu` accepted the AP's current). Log-only observation:
     `current_on_cpu(1) == t` (informational, never asserted).
   - **(ii) (r3, D3)** `t->magic == TCB_MAGIC`, `t->state == RUNNING` — the state assertion relies on
     P-B: if a higher-priority task were runnable on CPU1 the AP could have switched T away and back, leaving
     the label transiently non-RUNNING; with P-B established, RUNNING is the stable post-boundary label of a
     task the AP is running.
   - **(iii)** `MemPool::is_block_pinned(t)` true **and** `MemPool::is_block_reclaimed(t)` false.
   - **(iv) no stack rewind / no context rewrite** — `t->context.rsp ∈ [kernel_stack, kernel_stack_top)`
     **and** the 4 canary words still hold (read through the HHDM alias of `stack_phys_`), which is the
     actual property and is robust to a switch-away-and-back.
   - **(v) AP liveness** — sample `arch::per_cpu[1].irq_entry_tsc` twice across a short TSC wait (the
     `smp_verify_ap_ticks_when_present` idiom, test_smp_verify.cpp:57) and assert it advanced; no
     `ISR=0xE0` in the log (the #678 wedge signature).
   - **(vi) declared leak (r3, D3)** — the **churn-independent** part is asserted unconditionally:
     `is_block_pinned(t)` / `!is_block_reclaimed(t)` (already (iii)). The `pool_free_count` delta is asserted
     as **exactly −1 only when the boundary performed no daemon reload** (`kernel::gs::get_vfs_touched()`
     for that restore is false — **r4, E4 names the accessor**); with a reload in the same boundary the daemon TCB churn nets a different
     delta in the same pool class, so the delta is *logged* against the expect value instead of asserted —
     the ResourceTracker rows for the boundary stay WARN-only either way.
6. **Join**: clear the body's `stop` flag (volatile), bounded poll for termination, then `poll_ap_idle()`
   (x86 only; test_tlb_shootdown.cpp:134).
7. **Boundary 2**: `snapshot_restore("smp_restore_remote_current_survives#2");` — the cycle in which
   `unpin_stale_exemptions()` unpins the dead task's block and `drain_zombie_list()` frees it (INV-Q-16).
8. **Roll-back assertions** (the C4 fix makes these passable): `MemPool::is_block_reclaimed(block)` true,
   `Scheduler::find_task(id) == nullptr`, `!MemPool::is_block_pinned(block)`.

### 9. `smp_restore_foreign_rejected` — the fail-closed half, no panic triggered
Call an exported test-only predicate (`bool snapshot_foreign_admissible(const TaskControlBlock &, const char
**reason)`, declared in `test_isolate.hpp` for QE) and assert one rejection per gate: G2 user task,
G5 (task whose `page_table_` was replaced with a non-window value), G6 (out-of-window slot),
G7 (`task_obj_head_` set via `test_ss_deadline.cpp`'s SporadicServer fixture), G8 (`buf_list_head` set),
G12 capacity, row **P** (a pinned TCB whose state is READY). Each asserts the reason string and that no
state changed. **This is the test that makes "the panic remains only for genuinely unvalidatable shapes" a
checked claim.**

### 1-7. Layer unit tests (unchanged in substance from r1)
1. `mempool_snapshot_skip_restore` — A skipped (bytes = sentinel, pinned, off-free-list, `free_count` −1),
   B rewound.
2. `mempool_snapshot_skip_validate_errors` — one assertion per code (+ the validator writes nothing).
3. `mempool_snapshot_skip_capture_does_not_launder` — the captured pinned/freed word for A equals the
   pre-exemption value; the captured data buffer keeps the old bytes (INV-Q-14).
4. `pmm_quarantine_frames_allocates_and_accounts` — bitmap set, `free_pages_` −1, INV-PMM-1 recount
   consistent, idempotent, and `free_page()` afterwards restores the count.
5. `pmm_quarantine_frames_rejects_pool_and_window` — pool-range and out-of-window both `PMM_ERR_INVALID`,
   no change.
6. **`vmm_quarantine_private_tables_l4`** (r2, new) — create a task, note `page_table_`; snapshot the PMM
   state; `quarantine_private_tables` returns ≥1, the PML4 page reads allocated, and (riscv64) the L0[0]
   L1/L2 pages too; a null / non-window PML4 returns 0 and changes nothing.
7. `kslot_quarantine_remaps_and_bumps` + `kslot_quarantine_rejects_bad_slot` — kept **even though the
   path is expected-dead for admittable shapes** (C7): they are its only current coverage and they are what
   keeps it honest if a trigger ever activates it.

### Existing classes (x86_64 debug first)
`mempool`, `memory_static_pools` (reserve/roll-back semantics must be untouched), `pmm`, `stack_alloc`,
`scheduler_core`, `core_sched`, `smp`, `ipc_core` (most boundary-dense — a registry/block regression
shows up here first as a TIMEOUT), `selftest` (joined single-CPU structural no-op), `smp_multicpu`
**KVM, 15 consecutive runs** (the #678 gate shape; watch `[SMP-RESTORE] quarantined` and the absence of
`[SMP-RESTORE] live AP task ... absent` on the healthy suite).
Every run appends its `test_history.py` row (one per class; `STATUS:` on abnormal ends).
3-arch build/link: `tools/meson/build.sh` debug **and** release × x86_64/aarch64/riscv64 (6 green).

### Acceptance evidence for #704 (paste list)
`git diff --stat` of the four commits (no test files); the 15/15 KVM tally with per-run lines and the
temp-log path; test 8's PASS plus the two boundary excerpts (`[SMP-RESTORE] quarantined …`, no panic) and
test 9's rejection table; the 6-leg build matrix; QE's per-class `PASSED/FAILED` counts.

---

## SIL 3 / SAFETY RISKS **(r2: 3 new S1/S2 rows; C1-C5 mitigations folded in)**

- **[S1] A partial quarantine is worse than a panic** (the whole of §SCOPE) — INV-Q-2 now names **four**
  layers with a per-arch provable enumerator (L4's `VMM` seam), the gate validates every layer before any
  restore step, and the P4 landing gate forbids retiring the panic without P1-P4's production halves.
- **[S1] Pass-order regression** (A before F ⇒ dead code + mass panics) — the order is (r2) stated as a
  binding three-statement adjacency with the reason at the call site (§M0.1) and is one of the two things a
  reviewer must check first.
- **[S1] A quarantined task leaving the RUNNING class is silently rewound** (row P) — fail closed, detected
  by the pinned bit (no history array), covered by test 9's row-P case. This is the honest limit of the
  mechanism: the supported shape is *"a task that keeps running across the boundary and is joined later"*.
- **[S1] A dead quarantine block stranding forever** (drain's pinned rotate-skip, `scheduler_lifecycle.cpp:
  319-331`) — INV-Q-16: unpin **before** the drain, with three guards against unpinning anything that may
  still be running; test 8(vi) is the executable form.
- **[S1] A quarantined block could be both free-listed and pinned** — INV-Q-3's order (clear freed → set
  pinned → rebuild skips pinned) plus the §M3 live-state proof; the validator and the appliers run in the
  same BSP IF=0 window under the join-discipline premise (test-harness.md §2.3).
- **[S1] Frames/pages freed twice or counted twice** — quarantine only *sets* bits through `bitmap_set`
  (the paired counter helper, INV-PMM-1) and is idempotent; the pool-range rejection keeps
  `restore_pool_snapshot`/`post_snapshot_overlay_apply` from fighting the main bitmap; test 4 asserts the
  free-after-quarantine path.
- **[S1] Registry corruption via re-admission** — valid pri links (so `remove()` takes its normal path),
  neutralised runq/edf (so no splice into a dead queue), **checked** `id_table_insert` with undo on failure,
  capacity checked at freeze against `rebuild()`'s bound, `alloc_id` skips live ids.
- **[S1-class] Nested acquisition of `pmm_lock_` on the quarantine path** (r4, E1) — `SpinLock::lock_irq_atomic()`
  has no owner check and no timeout (spinlock.hpp:94-117), so an applier that called the public validator
  while holding the lock would self-deadlock deterministically on the first quarantined boundary (a hang, not
  a corruption, and reachable only when a foreign task exists). Prevented structurally: the validator is
  lock-free by contract (argument-only + `constinit` bounds + the documented-lock-free `handover_owns`), the
  applier takes the lock exactly once and calls a lock-free core, VMM's per-frame calls are sequential
  take/release, and MemPool's validator is only ever called with no lock held. Code-audit checklist item:
  exactly one acquisition per public entry point, and no public-validator call under a held lock.
- **[S2] A partially applied quarantine** (r3, D2) — impossible by design (structural 514 cap, `constinit`
  bounds, freeze-time validation) and, if a future change breaks that, **fatal**: the apply path panics rather
  than continuing (step 25/26). The residual risk is a future caller adding a layer whose failure is not
  folded into the same rule; mitigated by the rule being stated once, in INV-Q-2, and by the code-audit
  checklist item "no log-and-continue in the quarantine".
- **[S2] Coupled rollback** (r3, D1) — the pins and their unpin are one behavioural unit, so P4 cannot be
  partially reverted; a hot-fix that disables the unpin but keeps the pins is a UAF generator. Mitigated by
  stating the unit of rollback (ROLLBACK + INV-Q-16) and by the `= SnapshotSkipList{}` defaults that let the
  *whole* P4 revert compile.
- **[S2] The recapture detach window** (INV-Q-13) leaves the task unregistered for ~40 statements — premise:
  nothing in that window resolves a task by id on the AP's behalf; the AP's own runner is the *outgoing*
  task, and its save target is a pointer fixed at arm time (not an id lookup). Failure mode if the premise
  breaks: an id lookup returns `nullptr` ⇒ a log-only miss, not a corruption; the window is inside quiesce.
- **[S2] The quarantine could mask a genuine harness bug** (a task that should have joined is tolerated) —
  the per-boundary census (step 31), the declared-leak assertion in test 8(vi), row S's one-shot
  "not executing - reclaimed" line, and spec §1's sentence. An unattributed leak is a test bug.
- **[S2] VA aliasing in the kernel-stack loop** (INV-Q-10) — for the admittable class the mechanism is
  **HHDM frame reuse**, not slot reuse; the VA-range clause is the single guard and test 8(iv) exercises it
  (canaries survive, including when the frames were recycled).
- **[S2] A quarantined task terminating between two boundaries leaks its block for at most one cycle** —
  bounded, declared, and reclaimed by INV-Q-16's unpin→drain on the next boundary.
- **[S3] L2 is expected-dead code with a real hazard if ever relied upon** (C7) — kept as insurance, with
  the trigger list on the declaration and the "no AP shootdown" hazard written at the implementation; the
  preferred future form (skip inside `kslot_snapshot_restore`) is named there.
- **[S3] `VMM`'s riscv64 L4 walk caps at 1+513 pages** — on cap exhaustion it returns 0 ⇒ fail closed
  (no partial quarantine). On riscv64 a kernel task's L0[0] subtree is bounded by the boot MMIO/identity
  shape in practice; the cap is insurance, and a firing means a shape the plan does not admit.
- **[S3] Duplicate `kslot_snapshot_capture` at :996 and :1000** (pre-existing, idempotent) — **do not fix
  in this diff**; note it on the issue as a separate clean-up (a drive-by edit would invalidate the capture
  ordering argument).
- **[S3] `CONFIG_DEBUG` poison (0xDD) is not applied to an exempted-then-freed block** — free-block
  contents are irrelevant (first 8 bytes rewritten by the rebuild), and no scan dereferences pool bytes.
- **[S3] Release/debug parity** — quarantine is not debug-gated; only the census logs are `CONFIG_DEBUG`
  (#678 R5 precedent). One-shot latches are **per boot** (R29b): read gate evidence from whole-run logs.
- **[S3] WCET** — bounded, test-boundary only: O(64) compares, ≤9×320 block scans, ≤64+1 frames (≤513 on
  riscv), ≤16 page maps. No serial on the healthy path except one-shot logs.

---

## ROLLBACK

**(r3, D1 — rewritten; the r2 "revert only step 22" path is STRUCK because it is not a leak, it is a UAF.)**
Why the intermediate is unsafe: without the unpin, a joined-then-reaped corpse stays pinned, so
`drain_zombie_list()` rotates past it forever (`scheduler_lifecycle.cpp:319-331`); the next
`restore_pool_meta()` writes the snapshot's `pinned_bitmap` and `freed_bitmap`, which **clears the pin and
puts the block on the free list while `all_tasks_`/`id_table_` still reference the corpse** (it was never
drained); the block is then recycled onto a new task's TCB, and the *next* drain frees that live task's block
⇒ use-after-free, not an r1-style leak. Hence:

- **P4 reverts WHOLE OR NOT AT ALL.** It is the only commit that changes call sites, and it is a single
  behavioural unit (freeze sweep + admission + quarantine calls + unpin + recapture detach/admit + panic
  retirement). There is **no** supported intermediate "keep the pins but drop the unpin".
- **A P4-only revert compiles and is inert, by construction:** every new skip-list parameter carries the
  default `= SnapshotSkipList{}` (step 3), so the reverted one-arg call sites still link; `quarantine_frames`,
  `VMM::quarantine_private_tables`, `kslot_quarantine`, `admit_foreign_task`, `detach_foreign_task` and
  `snapshot_foreign_admissible` then have **no caller** — that is the documented rollback state (dead
  test-isolation seams), not the shipped state. Behaviour returns to *exactly* today's: the freeze panics for
  every foreign shape, no pin is taken, no block is stranded.
- **Full revert**: P4 first, then P1-P3/P3's VMM seam in any order (each is additive; `pin_block`,
  `restore_percpu`, `restore_state` and `all_tasks_`/id-table behaviour for baseline tasks are unchanged).
- **No snapshot-layout change** (INV-Q-11) ⇒ any point of the series boots against an existing snapshot.
- **No host state, no new build target** (the VMM seam lives in `vmm_clone.cpp`), no config knob.
- **If the KVM gate regresses after P4**: triage by the census lines first. A `quarantined` line on a suite
  that never abandoned a task ⇒ the ownership/state predicate is wrong ⇒ **revert P4 as a unit** (P1-P3 stay,
  inert). A `reclaimed` line followed by a wedge ⇒ the unpin fired too early ⇒ **also revert P4 as a unit**
  (there is no partial unwind worth the UAF risk) and re-diagnose against the guards of §M5.3. **Never widen
  the predicate to make a test pass**, and never ship a state where pins exist without their unpin.

---

## OPEN QUESTIONS

- **None blocking.** Decisions recorded rather than asked:
  1. **User tasks are out of scope by decision** (G2): a user task's footprint spans cloned PML4 *user*
    entries, user stack frames, user pages and user capability state, none of which this change exempts ⇒
    fail closed with the existing panic and a named gate. File as a tracked follow-up
    (`.github/ISSUE_TEMPLATE/`); the P4 commit message carries its number (the #678 discipline). It is a
    *tested* rejection, not a silent gap (test 9).
  2. **L2 (kslot) ships as insurance, not as a live path** (C7), with the trigger list on the declaration
    and a tracked follow-up for the shootdown hazard if it ever becomes load-bearing.
  3. **Ask (c)** stays with its lane; its spec hook is step 32's §1 sentence.
