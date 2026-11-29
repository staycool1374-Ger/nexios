# DESIGN-193 — Userspace frame/region manager (mem-mgr PD)

- **Issue:** #193 (parent); child #563/F10 landed (M4 bootstrap).
- **Normative anchors:** `docs/specs/microkernel-transition.md` §4.2, §4.3, §5.1–§5.4, §7.2, §7.3,
  §8.2, §9.1, §9.3, §10 (D2/D4/D7), §12, §14 (M4/M12 rows), §15 (F9/F10/F21), §16 (Q7/Q12).
- **Landed prerequisites read for this design:** M4 handover (`memory/untyped_handover.*`,
  `PMM::freeze_pools`, `Scheduler::apply_boot_handover`); retype/Untyped
  (`cap/untyped.*`, `cap/object_sizing.hpp`, `cap/derivation.hpp`, `cap/frame.*`);
  F9/#562 bound rows (`nexios_config.h`, `sdf_role_bounds`); R-MEM (#575 latch + supervisor
  seam, #639 window-scoped PMM accounting); #516/#634 death funnel and the Q12 two-phase policy;
  PD infrastructure (`driver_pds.*`, `block_srv.*`, `time/timer_srv.*`, `userspace/*-pd.c`).
- **Document class:** design only — no implementation plan, no code, no test edits (QE owns
  `testbed`).
- **Retrieval record:** graphify query "mem-mgr Untyped retype frame manager CAP_RETYPE handover"
  (BFS d3, 236 nodes) — USED for the `cap::retype` call graph, `UntypedMem::create_subrange`,
  `HandoverStatus`, `PMM::free_page` and `DerivationTable` edges. Vault searches "193 mem-mgr
  frame manager Untyped" and "microkernel memory manager Untyped retype handover design" — 0 hits,
  ignored (no prior µk memory-manager note exists; §8.2 is the only normative text, so no vault
  precaution constrains this design beyond the spec).
- **Revision record:** rework of the design-audit REJECT `audits/report-20261129-085741-193-design.md`
  (F-1…F-11). Changed: reclaim order fixed to 107 → FREE with a donation receipt and one fold point
  (§3.3/§5.4); the death-path dispose-to-PMM fallback deleted and replaced by a reserved death slot
  plus a bounded holding ring (§7.4); PINNED enforced at the fold point for FREE *and* direct 107
  (§3.3/§3.4); the §6 bound arithmetic re-derived and Q-1 closed as "no amendment" (§6/§6.1); the
  header-draw residual reconciled in one place (§5.5); the kernel→manager call shape and the
  single-accounting rule stated (§5.5.1); the supervisor pressure endpoint composed (§2.1/§6.1) with
  Q-3 = direct pulse (§7.3); the app-task and BUDGET_SET residuals extended (§5.3); F-11 sweep
  (§2.3, §4.3, §4.4, §8.1, §8.3, §10).
- **Tree facts re-verified for this revision:** `MEM_PRESSURE_WATCH = 105` / `MEM_PRESSURE_RECV =`
  `106` are **live** and `MAX_SYSCALL = 107` (`syscall/syscall.hpp:148–150`) — 107 is the next free
  number and 105/106 are not gaps; `CONFIG_CAP_MAX_UNTYPED` is a **shared system-wide** live count
  that includes children (`cap/untyped.cpp:43–56, 94`); `claim_once()` is a one-shot irreversible
  CAS (`cap/untyped.cpp:125`); `sdf_role_bounds()` returns `untyped_quota = 0` for every role today
  (`boot_sdf.cpp:713–727`, values-only); `CAP_GRANT`'s destination is a `CapType::CNode` **cap held
  by the caller** (`syscall_handlers_cap.cpp:46–64`); `ElfError::NOMEM` exists
  (`elf/elf_shared.hpp:108`); `PdRole` count is 15 (`boot_sdf.hpp:127`).

---

## 1. Baseline: what M4 shipped, and the exact gap #193 closes

| Concern | M4 / landed state (verified) | #193 delta (M12) |
|---|---|---|
| Ownership handover | `PMM::freeze_pools()` always runs at end of composition; under `CONFIG_MEM_MGR_BOOTSTRAP=1` the largest ≤64 free runs are marked allocated and minted as `UntypedMem` caps into the **root (PID 1)** CSpace (`untyped_handover::boot_handover`), all-or-nothing with a slot/Untyped capacity pre-check. | Handover must terminate at the **mem-mgr PD**, not the root task, and must publish cap identity (slot + generation) so a userspace owner can address its own caps. |
| Transfer seam | `untyped_handover::transfer_all_to(dst)` exists, two-phase, refuses second transfer / bad target / stale slot. Unused in M4. | Consume it at end of composition against the role-resolved mem-mgr task, and publish the memory-map page in the same IRQ-off block. |
| Kernel allocation | Pools frozen; `CONFIG_STATIC_POOLS_ONLY` deny covers the 14 PMM entry points; BufferPool PMM fallback removed; MemPool stays allocatable (fixed-size pools, pinned blocks). | Enforce creation: retype-only for kernel objects, no PMM on any client path, MemPool header consumption accounted as a pool bound. |
| Budgets | `Scheduler::charge_task_memory`, `PMM::is_over_budget`; `apply_boot_handover` subtracts handed pages from the global budget. | Per-task budget enforced **inside the mem-mgr** on every allocation op; the kernel-side check is kept as the second line of defence. |
| R-MEM | `mem_pressure` latch (zero-alloc, one-shot, 8 reasons), supervisor seam `service_pending()` with a ≤2-tick bound, window-scoped PMM counters (#639). | Pool-dry reporting **hook** defined (§7.3) and built by #635 — not by this issue. |
| Frame creation | `FRAME_CREATE` (63) allocates from PMM; deny-gated only under `CONFIG_STATIC_POOLS_ONLY`. | 63 becomes a permanent typed deny; frames come from retype-from-Untyped. |

**The gap in one sentence:** M4 moved ownership of free memory to a task, but nothing consumes it —
there is no userspace owner, no RPC, no budget enforcement, no return path, and every client
creation syscall still reaches the kernel's own allocators.

### 1.1 The one mechanism gap this design must resolve (G-1)

The in-tree primitives make memory **monotonic**: `cap::retype()` permanently transfers a carved
region to the target object (`claim_once()` sets `retyped_`, the parent then owns nothing), and
every dispose path (`FrameCap`, `CarvedObjectCap`, `UntypedMem`) returns frames to the
**kernel PMM bitmap** — from which, under `CONFIG_STATIC_POOLS_ONLY`, nobody may ever allocate
again. A naive "client allocates, client frees" cycle therefore *loses* frames permanently: they
become PMM-free-but-unreachable, inflate `free_pages_` (falsifying the INV-PMM-1 waterline) and
break the §8.2 assertion "PMM free count unchanged".

**Decision G-1:** reclaim is a **donation back to the owning ancestor** (the mirror of the forward
grant), implemented as one new kernel entry, `UNTYPED_RETURN` (§5.4). Rationale: §4.2 already
sanctions reclaim only through the parent Untyped's derivations, and a donation re-parents the cap
onto the mem-mgr's derivation edge instead of disposing it to PMM. No allocation, no PMM mutation,
bounded per call, and it cannot name memory the caller does not already hold. **The arm admits no
dispose fallback on any reachable path — client path or death path:** a capacity refusal is a typed
answer with the frames *held* (§7.4), because one silent dispose re-creates the permanent leak this
mechanism exists to remove.

---

## 2. Bootstrap interface (what the PD receives at handover)

### 2.1 Handover contract H-2 (supersedes the M4 root-task target)

Composed **pre-freeze** (the bootstrap exception: INV-MK-1 applies only *after* handover):

1. the mem-mgr task's TCB, VSpace root, page tables, image frames and stack — kernel-composed as
   today, since no userspace owner exists yet;
2. its SDF row caps (§6): one `CapType::CNode` cap (GRANT right) per client, one Notify endpoint
   (the region-return doorbell), **one Notify endpoint naming the supervisor's pressure endpoint**
   (the dry-report target of §7.3 — without it the PD has no authority to report at all, which is
   F-6), and the one-page **memory-map page** (`CapKind::DMA_REGION` rendered PD-side, kernel side
   via the HHDM alias — the `block_srv` window precedent);
3. its role identity cell: `tcb_control_set_mem_mgr_pid(mem_mgr_task)` (the accessor already
   exists and is already consumed by the Q9 "never suspend mem-mgr" predicate).

   Composed cap classes are **four** — 16 client CNODE caps, 1 region-return doorbell Notify,
   1 supervisor pressure Notify, 1 memory-map Frame — and each has its own §6.1 slot line. The
   composed set and the slot budget are the same list: a cap added to this list without a §6.1
   line fails `sdf_check_bounds` at compose (`SDF_ERR_CSPACE_EXCEEDED`), so the two cannot drift.

Published **at end of composition**, inside the existing `IrqGuard` block in `taskdefs.cpp`
right after `PMM::freeze_pools()`:

4. `untyped_handover::transfer_all_to(*mem_mgr)` — the M5 seam, now consumed. If the mem-mgr
   task is absent (knob off) the caps stay with the root task, so M4 behaviour is unchanged.
5. `mem_mgr_boot::publish_map(*mem_mgr)` — writes the frozen `MemMapPage` and then a
   completion flag as its **last** release-ordered store, then Notify-pulses the doorbell.

### 2.2 MemMapPage (fixed layout, one page, read-only to the PD)

    struct MemMapEntry {                 // 32 B; CONFIG_MEM_HANDOVER_MAX_RUNS = 64 entries
        uint64_t phys;                   // run base, PAGE_SIZE aligned
        uint64_t pages;                  // run length in pages
        uint64_t handle;                 // encoded cap handle in the PD CSpace
        uint32_t slot;                   // split for stale-slot detection
        uint32_t gen;
    };
    struct MemMapPage {
        uint32_t magic;                  // 'MEMP' | layout version
        uint32_t runs_total, runs_capped;
        uint64_t pages_handed, pages_retained, reserved_pages;
        int32_t  handover_result;        // errors::MemHandoverError
        uint32_t return_doorbell_slot;
        uint32_t entry_stride;
        MemMapEntry entries[CONFIG_MEM_HANDOVER_MAX_RUNS];
    };

Why a page and not a new syscall: a handle embeds an unpredictable slot **generation**
(`cap::encode_handle`), so a userspace PD cannot construct one; the kernel already knows it
(`HandoverRun.slot/gen`) and can hand it over as data. Forging is non-amplifying — a handle
resolves only inside the caller's own CSpace (`cap::lookup`) — and the map page is a read-only
frame, not an authority. A `CAP_INFO(slot)` syscall was considered and rejected: a new certified
number for data the compose path can carry for free.

### 2.3 What the PD does with it (fail-closed acceptance)

- `handover_result != OK` or `runs_total == 0` → the PD **refuses to serve** and reports pool-dry
  through the #635 hook (§7.3). It does not cope silently.
- **No synthetic retype probe, so no probe rollback is claimed (F-11).** `claim_once()`
  (`cap/untyped.cpp:125`) is an irreversible CAS, so a "probe carve" would spend the work-handle
  watermark and its slot with nothing to roll back to. Probe-then-delete is therefore impossible by
  construction and is not offered. Instead:
  (a) the **compose path** validates that every published slot/gen pair resolves to a live
  `UntypedMem` covering the published range — kernel side, before the map page's completion flag is
  stored; a failure downgrades that run to `runs_capped` and the PD sees the degradation in the
  page rather than in a surprise carve;
  (b) the PD treats the **first real carve's** typed failure (`MEM_ERR_RETYPE_*` /
  `MEM_ERR_CSLOT` / `MEM_ERR_UNTYPED_FULL`) as the fail-closed acceptance test: it answers
  `MEM_ERR_FAILSAFE` from then on, reports dry once, and never retries blindly.
- `runs_capped != 0` → typed degradation: those pages are kernel-retained by contract; the PD
  records the shortfall in its inventory and reports it once at BIND.
- `HandoverStatus` is never used to re-derive the inventory; the page is the single source of
  truth (the kernel keeps its own copy for accounting and tests).

### 2.4 State the PD keeps (all static, zero heap)

    RegionRec regions[CONFIG_MEM_MGR_MAX_REGIONS];   // 48
    ClientRec clients[CONFIG_MEM_MGR_MAX_CLIENTS];   // 16
    GrantRec  grants [CONFIG_MEM_MGR_MAX_GRANTS];    // 64 live grants
    /* per region: one watermark + one occupancy bitmap (4 KiB) */
    /* per grant:  phys, pages, owner_id, gen, state, PINNED flag (§3.4) */
    HoleRec   holes   [CONFIG_MEM_MGR_MAX_HOLES];      // 4 hole remainders (§6.1)
    HoleRec   quarantine[CONFIG_MEM_MGR_MAX_QUARANTINE]; // 4 pinned-overlap holds (§3.3)
    Donation  unclaimed[CONFIG_MEM_MGR_UNCLAIMED];     // 4 drained-but-unpresented gifts (§3.3)

Sizing: 48 × (32 B + 4 KiB) ≈ 194 KiB of BSS, 64 × 40 B grants, 16 × 48 B clients,
4 + 4 + 4 small fixed records — all
compile-time (`mk_inv_static_bounds` shape, INV-MK-2). The PD links **no heap**: its `_sbrk`
returns `-ENOMEM` unconditionally (build flag `-DMEMMGR_NO_SBRK`) and a QE leg asserts it
issues zero `SYS_BRK` calls. The manager must not be its own client.

---

## 3. Frame and region management

### 3.1 Model

- **Region** = one handed-over run (identity = `phys` + `pages` + provenance index). Regions are
  never merged in v0. A region carries a `work_handle` (the current *remainder* Untyped cap), a
  monotonic `watermark_phys` (the carve cursor — this **is** the "range and watermark only" model
  of §4.2), an occupancy bitmap for returned holes, and up to `CONFIG_MEM_MGR_MAX_HOLES` **hole
  remainders** (§6.1): a fold that cannot coalesce with the abutting watermark is representable
  again only as one further Untyped remainder, and that count is budgeted rather than assumed.
- **Frame** = one `CONFIG_PAGE_SIZE` unit. **Allocation granularity is one page**; a request asks
  for 1..`kMemRpcMaxPages` (16) **contiguous** pages. Larger requests iterate the op, so the wire
  bound stays 48 B and per-call work stays bounded (INV-MK-3, INV-RT-4).
- Alignment: `CONFIG_PAGE_SIZE` — the only alignment `object_sizing` accepts today. Colour is
  not interpreted as policy in v0 (the PD has no cache-colour knowledge); the flag is honoured
  only as low-address-first versus high-address-first placement inside the run.

### 3.2 Allocation (one path, budget-first)

    ALLOC(client, pages, kind, flags):
      1. identity check against the kernel-stamped sender            -> MEM_ERR_IDENTITY
      2. budget_check(client, pages)                                 -> MEM_ERR_BUDGET
      3. grants[] slot available?                                    -> MEM_ERR_GRANTS_FULL
      4. smallest fit: region watermark or hole can serve?           -> MEM_ERR_EXHAUSTED
                                                                        (+ dry hook, §7.3)
      5. CAP_RETYPE(work, kind, pages*4 KiB, rw|grant, &gen, &child) -> MEM_ERR_RETYPE_*
      6. CAP_GRANT(target cap -> client CNode cap), and record the
        grant's PINNED flag (§3.4)                                  -> MEM_ERR_NO_TARGET
                                                                         (rollback: CAP_DELETE)
      7. CAP_DELETE our own target slot; adopt child as work_handle;
         advance watermark or clear the hole bits
      8. reply {status=0, handle=<client-side handle>, phys, count}

Ordering rule: **budget and capacity checks precede the first mutation.** The only post-mutation
failure is the grant install (step 6), and it is rolled back inside the same call — no partial
grant, no half-advanced watermark.

### 3.3 Return path — ordered two-step protocol (107 → FREE), one fold point

The return is **two client calls, each a complete operation of its own**. The kernel entry is the
transport and the receipt authority; the manager is the single fold point. No call contains a step
that requires the other call to be issued mid-flight (F-3).

**Step 1 — `UNTYPED_RETURN` (107), in the donor's syscall context:**

      1. resolve the handle in the caller's own CSpace          -> MEM_RETURN_BAD_HANDLE
      2. kind must be Untyped|Frame of handover origin           -> MEM_RETURN_NOT_OWNED
      3. ancestor walk to a mem-mgr region Untyped
         (depth <= CONFIG_CAP_MAX_DEPTH = 8)                     -> MEM_RETURN_NOT_OWNED
      4. a free client return slot available?
         (CONFIG_MEM_MGR_RETURN_SLOTS = 4, §6.1)                 -> MEM_RETURN_SLOT_FULL
      5. install the cap there; mint receipt = {slot, seq, gen};
         consume the caller's handle; Notify-pulse the doorbell
         with an item carrying the origin bit (client gift)
      6. reply {status=0, receipt, phys, pages}

`MEM_RETURN_SLOT_FULL` is backpressure, not an error class: the caller still holds its cap (no
state changed anywhere), retries after the doorbell drains, and the condition is one of the four
dry points (§7.3). The kernel never folds, never frees and never touches the PMM here.

**Step 2 — `FREE{handle, receipt}` (MemRpc, §4.1 wire mapping):**

      1. identity: kernel-stamped sender vs owner_id            -> MEM_ERR_IDENTITY
      2. handle must name a live grant of this client           -> MEM_ERR_NOT_YOURS
      3. a well-formed receipt is presented                     -> MEM_ERR_NO_RECEIPT
      4. the drained doorbell item for this gift carries the
         same {slot, seq, gen} triple                           -> MEM_ERR_STALE_RECEIPT
      5. drain validation, all of it, before any bitmap touch:
         provenance (phys inside the originating region),
         kind, generation, and PINNED (§3.4)                    -> quarantine, below
      6. fold: set/clear hole bits, coalesce with the abutting
         watermark remainder or adopt one hole remainder (§6.1),
         release the client's budget charge, CAP_DELETE our
         installed copy of the gift
      7. reply {status=0, phys, pages, fold_gen} — the fold is
         synchronous, so the caller learns the authoritative
         outcome inside the same call

The FREE handler drains the doorbell **first** (step 4 needs the item), then matches. That is the
only place a range ever re-enters the allocatable bitmap.

**Wire states — every interleaving of the two calls is defined:**

| State | Meaning | Answer / effect |
|---|---|---|
| 107 then FREE with a matching receipt | the normal path | fold inside the FREE call; `fold_gen` returned |
| 107, then the donor **dies** before FREE | the kernel's death arm installs into the reserved death slot and pulses with the item's **origin bit = death** (§7.4) | the manager folds on **provenance alone**, no receipt expected, because the donor CSpace is gone and its cap can never be presented again. The origin bit is what distinguishes this from the row below — the manager never infers death |
| 107, FREE arrives later (donor alive, slow) | gift parked, origin bit = client | folded when presented; bounded by `CONFIG_MEM_MGR_UNCLAIMED` = 4, beyond which the manager stops draining (doorbell stays asserted) and answers `MEM_ERR_BUSY` (retry). It does **not** fold on provenance in this case: an unclaimed client gift waits, because the client may still present its receipt |
| FREE with a live handle but no receipt | protocol violation / stale caller | `MEM_ERR_NO_RECEIPT`; nothing folded, the grant stays live and the budget charge stays |
| FREE twice | the second presentation cannot match a doorbell item | `MEM_ERR_STALE_RECEIPT` (the first fold consumed the item and deleted our copy) |
| 107 for a cap the caller does not hold / not of handover origin | not a gift | `MEM_RETURN_NOT_OWNED` / `MEM_RETURN_BAD_HANDLE`, no state change |
| 107 of a PINNED (DMA-live) range | the kernel cannot know DMA state (§5.4) | the install **succeeds**; the drain **refuses** at step 5 — the range goes to `quarantine[]`, never into the allocatable bitmap, one dmesg row and one dry report; released only by `UNPIN` after the domain is unwound (§3.4, spec §10 D2) |

**Double release is structural, not policed:** a fold requires a receipt, a receipt is minted only
by a successful install, and the install consumes the donor's handle — so a second presentation
cannot carry a matching triple, whatever the client does. Arbitrary free order is supported through
the hole remainders and the bitmap, at the cost of fragmentation, which is a **typed condition**
(`MEM_ERR_FRAGMENTED`) plus a dry-hook report — never a silent inability.

Observable invariant across the whole 107 → FREE cycle: PMM free count, the window-scoped counter
(#639), the cap-object count and the PMM bitmap are all unchanged — the point of
`mm_usermgr_alloc_no_pmm_delta` and `mm_usermgr_return_recycles`.

### 3.4 Revocation semantics

- Revoking the mem-mgr's working Untyped destroys every object carved from it (§4.2, INV-MK-7),
  so it is **never** on a serving path: it exists only in the shutdown / fail-safe drive (§7.2),
  where "everything dies" is the intent.
- Per-client reclaim uses `CAP_DELETE` on the derivation (slot-only, N6) plus `CAP_REVOKE` on
  that client's grant subtree — never a revoke of the region root, which would cascade into
  unrelated clients sharing the region.
- **In-flight DMA — spec §10 D2, INV-MK-9.** D2's order (mask the IRQ, bounded wait, detach the
  domain, *then* release the frames) is the caller's, and the manager never assumes it happened:
  absence of proof is a deny.
- **The pinned registry lives in the manager** (§2.4: `GrantRec.pinned` plus the region's pinned-range
  mask), written at hand-out time — `GRANT` / RETIRE (`GRANT` with `flags bit1 PINNED`, the
  driver-facing form) and `ALLOC` with `PINNED` for a manager-mediated carve — and cleared only by
  `UNPIN` after the unwound-domain evidence. `FREE` on a pinned range answers `MEM_ERR_PINNED`
  with no state change.
- **Enforcement sits at the single fold point, not at a syscall (F-2).** The kernel entry cannot
  refuse a gift (it does not know DMA state, §5.4) and does not have to: §3.3 step 2 drains and
  refuses **any** gift whose range overlaps a pinned range, whether it arrived through FREE or
  through a direct 107. The refusal is a drop — the range goes to `quarantine[]`, the allocatable
  bitmap and the region watermark are untouched, one dmesg row and one dry report are emitted — so a
  DMA-live frame is never re-parented and never re-granted. That is the whole of D2's requirement at
  the manager's boundary, and it is why §5.4 says "the server refuses" about both entry paths.
- A region root is replaced only when `grants[]` holds no entry referencing it **and** no quarantine
  entry covers it.

---

## 4. Client RPC surface (INV-MK-3: every message fits 48 B)

### 4.1 Wire struct MemRpc (exactly 48 B, `static_assert(sizeof(MemRpc) == 48)`)

    struct MemRpc {              // mirrors the BlockRpc / TimerRpc shape
        uint8_t  op;             // MemRpcOp
        uint8_t  flags;          // bit0 ZERO, bit1 PINNED, bit2 LOW_FIRST, bit3 EXACT
        uint16_t pages;          // 1..kMemRpcMaxPages (16)
        uint32_t epoch;          // proxy epoch (server purges on increase)
        uint32_t owner_id;       // hint; the kernel-stamped sender is authoritative
        uint32_t owner_gen;      // hint; reconciled by the epoch purge
        uint64_t handle;         // grant target / returned cap handle
        uint64_t phys;           // reply: region base
        uint64_t arg;            // op-specific (break VA, budget pages, unpin token)
        int16_t  status;         // reply: typed MemMgrError (0 = ok)
        uint16_t obj_kind;       // retype target (CapType) for RETYPE_REQUEST
        uint32_t rsvd;           // zero
    };

Receipt and fold-generation encoding reuse existing fields — no size change, the
`static_assert(sizeof(MemRpc) == 48)` is untouched: a `FREE` request carries the gift handle in
`handle` and the 64-bit donation receipt in `arg` (`slot:8 | seq:40 | gen:16`); the `FREE` reply
carries the folded base in `phys`, the folded page count in `pages` and the completion generation
in `owner_gen` (a hint on a request, the authoritative fold generation on a reply). No new op
number is added for the receipt — the op set below is final.

Ops: `BIND=0, ALLOC=1, FREE=2, RETYPE_REQUEST=3, GRANT=4, STATS=5, BUDGET_SET=6, BREAK=7,
UNPIN=8, PURGE_EPOCH=9`. Two service classes:

- **manager-served** (ALLOC / FREE / RETYPE_REQUEST / GRANT / UNPIN / BREAK): the manager budgets,
  carves and hands out authority.
- **client-local retype** (§5.1): once a client holds a region grant, `CAP_RETYPE` (56) is called
  by the client itself and the manager is not in that loop at all. That is the whole point of M12:
  policy once, mechanism afterwards at capability speed.

### 4.2 Identity, budgets, isolation

| Requirement | Enforcement point | Failure / deny shape |
|---|---|---|
| Identity is unforgeable | kernel-stamped sender on the Call path (§5.2); the PD compares `owner_id` against the stamp and never trusts the payload | mismatch → `MEM_ERR_IDENTITY`, no state touched, dmesg row |
| Generation staleness | PD epoch (`BIND` / `PURGE_EPOCH`, `timer_srv` precedent) plus capability generations: a dead client's CNode dies with its CSpace, so a stale handle cannot resolve | `MEM_ERR_STALE_EPOCH` — the PD answers, it never drops silently |
| Per-task budget | `clients[i].budget_pages` charged at ALLOC step 2 (and at RETYPE_REQUEST), released on confirmed FREE, reconciled from `STATS` | `MEM_ERR_BUDGET`, no carve, no partial grant; the client gets a typed error and the system survives |
| Second line of defence | `Scheduler::charge_task_memory` + `PMM::is_over_budget` stay for anything the kernel still attributes | PMM deny → `BUDGET_DENY` pressure latch (already wired) |
| **Single accounting** (kernel-originated grants) | the **manager** charges the target task's `clients[i].budget_pages` once (§5.5.1); the retained kernel-side check is **verify-only** on these two paths — it never charges again and never denies | divergence → dmesg row + a `STATS` mismatch counter; the allocation stands (one authority per page: the manager) |
| **BUDGET_SET authority** | deferred to M14: no authorized caller exists before proc-mgr composes app CSpaces (§5.3 residual 3), and a kernel-stamped sender is identity, not authorization | `MEM_ERR_POLICY` for every caller in Stages A–C; SDF-declared budgets are static by construction, so nothing is lost |
| Partition isolation | grants keyed by (owner_id, handle); FREE/GRANT resolve only inside the caller's own grant table | `MEM_ERR_NOT_YOURS`; a guessing sweep costs denials, never an information leak |
| RPC bound (INV-MK-3) | proxy uses a bounded call (interim `kRpcGuardTicks = 5000`, Q5); the PD is a passive server woken by Notify | silence → typed timeout at the proxy; server death → `PEER_DIED` (INV-MK-11); no unbounded `send_sync` on a server path |
| No kernel memory to deliver the RPC | queues are embedded in TCBs; both Notify endpoints (doorbell + supervisor pressure), the CNode, the map page and the 16 client CNode caps are composed pre-freeze (§2.1) | `no_kernel_alloc_on_ipc` (#193 acceptance 1): PMM / task / queue counter delta 0, descriptor delta per §5.5 |
| Bounded work per call | at most one retype (16 pages), two installs, one doorbell item per call | deferral beyond the queue bound → `MEM_ERR_BUSY`, never a strand |

### 4.3 Typed OOM, never a panic

Every exhaustion below is reachable by legitimate operation, so per CODING_STYLE §5.1 it must be a
typed error and never `ENSURE`/`ASSERT`:

`MEM_ERR_EXHAUSTED` (no region can serve) · `MEM_ERR_BUDGET` · `MEM_ERR_FRAGMENTED` ·
`MEM_ERR_GRANTS_FULL` · `MEM_ERR_CSLOT` (own slot exhaustion during a grant) ·
`MEM_ERR_UNTYPED_FULL` (`CONFIG_CAP_MAX_UNTYPED` hit mid-carve) · `MEM_ERR_QUOTA` ·
`MEM_ERR_PINNED` · `MEM_ERR_NOT_YOURS` · `MEM_ERR_NO_TARGET` · `MEM_ERR_BUSY` ·
`MEM_ERR_POLICY` (no BUDGET_SET authority, §4.2/§5.3) · `MEM_ERR_FAILSAFE` ·
`MEM_ERR_UNSUPPORTED` (**Stage A only** — FREE's typed answer until the reclaim flip enables it;
the error arm and the reply are removed at Stage B, §9) · protocol-receipt family
`MEM_ERR_NO_RECEIPT` · `MEM_ERR_STALE_RECEIPT` (§3.3).

The kernel entry's own family lives in the same header and is deliberately separate:
`MEM_RETURN_OK` · `MEM_RETURN_NOT_OWNED` · `MEM_RETURN_BAD_HANDLE` · `MEM_RETURN_SLOT_FULL`
(backpressure — the caller keeps its cap and retries after the drain; never a frame loss).

A new X-macro header `kernel/memory/mem_mgr_errors.hpp` owns these (module error-header rule), so
the server TU may not return a bare `-1`. The server's *death* is the only system-level failure
event, and §7 owns it — never a panic inside the server.

### 4.4 Failure shapes by op (summary)

| Op | Deny shape |
|---|---|
| ALLOC | BUDGET / GRANTS_FULL / EXHAUSTED / FRAGMENTED / CSLOT / UNTYPED_FULL / NO_TARGET / IDENTITY / FAILSAFE |
| FREE | NOT_YOURS / PINNED / **NO_RECEIPT** / **STALE_RECEIPT** / IDENTITY / STALE_EPOCH / BUSY (unclaimed list full) / **UNSUPPORTED (Stage A only)** |
| RETYPE_REQUEST | TARGET_UNSUPPORTED (non-carvable kind) / SIZE_MISMATCH / RANGE_EXCEEDED / QUOTA / BUDGET |
| GRANT | NO_TARGET / NOT_YOURS / DEPTH_EXCEEDED (derivation depth 8) |
| BUDGET_SET | POLICY (no authorized caller before M14 — §4.2/§5.3 residual 3) / RANGE (above the SDF bound) |
| any | TIMEOUT (proxy bound) / PEER_DIED (server death) |

---

## 5. Retype-only creation path (M12 policy)

### 5.1 The rule

After handover a kernel object exists only as the result of `CAP_RETYPE` from a user-held
Untyped; the kernel never allocates from PMM or from an unattributed pool on a client's behalf
(INV-MK-1). Two creation shapes remain:

- **client-local retype** — the client owns a region Untyped and carves its own frames / page
  tables (`CAP_RETYPE` 56, per-invocation target since F1 #554). No server, no kernel pool.
- **manager-mediated retype** — `RETYPE_REQUEST`, where the manager carves and grants. Used for
  clients that must not hold a whole region, and by the kernel paths of §5.5.

### 5.2 FRAME_CREATE (63) retirement

- The dispatch slot becomes `sys_unimplemented` permanently (the F20/#572 precedent for 36),
  **not** knob-gated. Every caller gets `SYS_ERR_NOT_SUPPORTED`.
- Replacement: `ALLOC{obj_kind=Frame}` plus `FRAME_MAP` (64) client-side, or client-local retype.
  `FRAME_MAP` / `FRAME_UNMAP` (64/65) stay KEEP and unchanged (§3 T-1).
- In-tree callers to migrate: `libc/cap/nexios_cap.c`, the SHM paths in
  `syscall_handlers_shm.cpp`, and the test seams (QE-owned, testbed).
- 63 is a retired number and is never reused (§3.1 of the spec).

### 5.3 BRK / GETRLIMIT / SETRLIMIT (44-46) become mem-mgr RPC

- `BREAK` replaces `sys_brk`: the PD answers the new break VA (or `MEM_ERR_BUDGET`) and the
  extension is granted as one contiguous region.
- `GETRLIMIT` / `SETRLIMIT` become `STATS` / `BUDGET_SET`. `BUDGET_SET` requires a minted
  authority cap from the supervisor/proc-mgr; a client raising its own limit is denied
  (`MEM_ERR_POLICY`). §12 forbids runtime failover into kernel code, so only a compile-time
  choice exists.
- **Honest scope limit — three residuals, not one (F-9/F-10).** App tasks hold no CNode cap naming
  the mem-mgr, and IPC carries no capability field (`Message` is `sender_id / type / data /
  buf_handle` only). The same barrier blocks *every* op, not just BRK, so all three are recorded
  here with the shape that serves them meanwhile:
  1. **44–46 (BRK / GETRLIMIT / SETRLIMIT).** They keep their kernel implementation behind
     `CONFIG_MEM_MGR_SRV=0`; the RPC form lands when proc-mgr composes app CSpaces (M14).
  2. **ALLOC / FRAME_MAP reachability for uncomposed app tasks.** Before M14 an app task cannot
     reach the manager at all, so **the retained kernel allocators keep serving it** — behind the
     compile-time knob `CONFIG_MEM_MGR_APPS=0` (default 0, the `CONFIG_TIMER_SRV` precedent; §12
     forbids a runtime failover, so a knob is the only legal form). Consequence, stated plainly:
     **INV-MK-1 remains VIOLATED for the app-task class until M14.** Stage C's "retype-only on
     every path" therefore means *every composed path*; the app-task path is this residual, and the
     `CONFIG_STATIC_POOLS_ONLY=1` gate is scoped to a composition containing no app tasks (§9).
  3. **BUDGET_SET.** The policy op needs an authority cap, and a cap cannot cross a cap-free
     `Message`. The kernel-stamped-sender alternative is **rejected**, not overlooked: a sender
     stamp is *identity*, never *authorization*, so allowlisting the supervisor's PID would make the
     op reachable by whoever runs as that PID — ambient authority, which spec §8.6 forbids.
     **Decision: deferred to M14** with the same residual note; until then every BUDGET_SET answers
     `MEM_ERR_POLICY` and SDF-declared budgets stay static (they are static today, so nothing is
     lost).

### 5.4 New mechanism: UNTYPED_RETURN (107) — the reclaim doorbell

- **Number (F-11 annotation):** 107 is the next free number and there is no gap to explain —
  `MEM_PRESSURE_WATCH = 105` and `MEM_PRESSURE_RECV = 106` are **live** (R-MEM #575,
  `syscall/syscall.hpp:148–150`), `MAX_SYSCALL` is currently 107, and it becomes 108 with this
  entry (§8.3 gate 2). Nothing is renumbered and no number is reused.
- Signature: `UNTYPED_RETURN(handle, flags)` -> `{status, receipt, phys, pages}`. It takes a cap
  the caller holds (Untyped or Frame of handover origin), verifies the derivation ancestor is the
  mem-mgr's region Untyped (bounded walk, depth <= `CONFIG_CAP_MAX_DEPTH` = 8), installs it into
  one of the manager's `CONFIG_MEM_MGR_RETURN_SLOTS` return slots, **mints the donation receipt**
  (§3.3 step 1), consumes the caller's handle, and Notify-pulses the doorbell. The kernel never
  folds, never frees and never touches the PMM.
- Fail-closed: foreign or unknown ancestor → `MEM_RETURN_NOT_OWNED`; bad handle →
  `MEM_RETURN_BAD_HANDLE`; no free return slot → `MEM_RETURN_SLOT_FULL` (backpressure; the caller
  keeps its cap and retries after the drain, bounded and reported as a dry point).
- **DMA-live ranges are covered on both entry paths (F-2).** The kernel cannot refuse them — it does
  not know DMA state — and it does not need to: the *manager* refuses at the single fold point, so a
  direct 107 of a pinned range is quarantined exactly like a `FREE` of one (§3.3 step 2, §3.4).
  "The server refuses" therefore covers FREE **and** direct 107; there is no second, unvalidated
  door into the allocatable bitmap.
- Non-amplifying: the caller gifts only its own authority; the manager validates provenance, kind,
  generation and range before touching its bitmap. A hostile client can at worst fill the return
  slots — bounded (§6) and observable through the #635 hook.
- **Rejected alternative A — reverse CAP_GRANT:** it would hand every client GRANT-write authority
  into a critical server's CSpace: an amplifier plus a slot-DoS against the most trusted PD
  (INV-MK-7 spirit).
- **Rejected alternative B — kernel free-ring with a page-ownership bit:** it mutates PMM state on
  a client path, contradicts "no kernel help" and re-opens INV-PMM-1 accounting.

### 5.5 Kernel-internal creations (the residual INV-MK-1 list)

| Site | M12 shape | Deny / enforcement |
|---|---|---|
| `syscall_handlers_shm.cpp:sys_frame_create` | retired (§5.2) | slot is `sys_unimplemented` |
| `ipc/buffer_pool.cpp` PMM fallback | removed at M4; verify only | `BUFPOOL_EMPTY` typed deny + latch |
| `elf/elf_loader.cpp` page allocation | the kernel **asks** the mem-mgr for a region grant and maps pre-accounted frames; it never allocates (§5.5.1 for the call shape) | post-freeze PMM deny + typed `ElfError::NOMEM` (the in-tree error, `elf/elf_shared.hpp`) |
| `memory/vmm.cpp` page-table allocation on map | consume carved PageTable objects (`VSPACE_MAP` 102, landed F5); the PMM table fast path stays denied (F21/#573) | deny → typed map failure, target window left unmapped (§5.5.1) |
| MemPool header blocks (cap descriptors) | stays MemPool-backed in M12 — **the accepted, bounded residual** (below); charged to the row's object budget | `CAP_ERR_OBJECT_EXHAUSTED` → `MEM_ERR_EXHAUSTED` server-side; `MEMPOOL_EMPTY` latch |

**The header draw is the accepted bounded residual — reconciled here, in one place (F-5).** A retype
consumes one frozen-pool descriptor (`FrameCap` / `CarvedObjectCap` via `cap::retype()` →
`create_target()`), which is *not* part of the carved region. §5.4's "no allocation" is therefore
restated precisely, and §8.3 gate 4 narrowed with it:

- **Restated §5.4 claim:** *no PMM allocation, and no task / endpoint / queue / paging allocation, on
  any client path.* The descriptor draw is explicitly outside that claim.
- **Bound:** a descriptor exists only while its cap object is live, and the manager's live cap
  objects are bounded by its own `CONFIG_CSLOT_COUNT` = 64 slots (§6.1), each charged to the INFRA
  row's object budget (256). So ≤ 64 live headers for the *manager's whole lifetime*, not per call
  and not per client — the draw is bounded by a static slot budget, not by traffic.
- **Proof shape:** `mm_usermgr_alloc_no_pmm_delta` asserts PMM / window-counter / task / IPC-queue
  deltas are **0** *and* that the MemPool header delta **equals the live cap-object delta** (a
  header is released with its cap). Gate 4 is then a counter proof that is provable as written,
  instead of a claim the mechanism falsifies by construction.
- **Rejected arm (recorded so it is not re-proposed):** a pre-reserved descriptor pool
  (`mem_mgr_header_pool[]` filled at compose) would need a descriptor-source seam inside
  `cap::create_target()` — an object-model change, i.e. exactly the carve-the-descriptor-from-the-
  region non-goal (§9), with more audit surface than the bounded residual above.

#### 5.5.1 Kernel-originated grants: call shape and single accounting (F-8)

| Question | Answer |
|---|---|
| Issuing context | the **composing/loading task's own TCB**, in the exec / thread-create path that runs the ELF loader (`proc_elf`), after `apply_boot_handover`. Never an IRQ context, never the idle task, never inside a scheduler or queue lock — the caller must stay schedulable so the manager can run, which is what makes a bounded blocking call legal here at all |
| Call shape | `mem_mgr_srv::request_region_grant(target_tid, pages, kind)` — the existing proxy (the `timer_srv` / `block_srv` shape, in the §13 file list) sends `MemRpc{op=ALLOC, owner_id=target_tid}` on the manager endpoint and blocks on the reply. A kernel-originated op is recognized by the **kernel-stamped sender** (a reserved proxy identity), never by the `owner_id` payload field |
| Bound (Q5) | the same per-server bound as any other caller: interim `kRpcGuardTicks = 5000` (Q5, spec l.1027), replaced at API freeze by the manager row's SDF-declared bound. The exec path declares the bound it uses, so INV-MK-3 is not weakened for the one path that inverts the hierarchy |
| Manager dead / not bound / timeout | `PEER_DIED`, unbound (`CONFIG_MEM_MGR_SRV=0`, handover failed) or timeout → `ElfError::NOMEM` on the exec path, and a typed map failure with the target window left unmapped on the VMM path. Failure is terminal for *that load*, never for the system: no retry loop, and **no fallback to PMM** (that would be INV-MK-1 reintroduced through the back door) |
| **Single accounting** | **the manager charges the target identity**, once, at ALLOC step 2 against `clients[i].budget_pages`. The retained kernel-side `Scheduler::charge_task_memory` / `PMM::is_over_budget` becomes **verify-only** on these two paths: it may report a divergence (one dmesg row, the `STATS` mismatch counter) but it **never charges a second time and never denies**. One authority per page — the manager — and the `elf_loader` path is in the `mm_usermgr_budget_deny` leg |

### 5.6 CAP_RETYPE additive ABI extension (required by the manager)

`cap::retype()` installs the child-remainder Untyped but returns only the target index, so a
userspace caller cannot address its own working remainder and would leak a slot per carve. M12
extends syscall 56: **`arg3` (currently ignored) becomes an optional user out-pointer** receiving
the child handle. `0` keeps today's exact semantics (no behaviour change for existing callers), a
bad pointer fails closed through `CheckedPtr`, and an exact carve with a non-zero pointer writes
0. No new number, no new authority.

---

## 6. Q7 bound conflicts and their resolution

| Bound | Conflict | Resolution |
|---|---|---|
| `CONFIG_CAP_MAX_UNTYPED` = 64, a **shared system-wide live count that includes children** (`cap/untyped.cpp:43–56, 94`) | the manager owns all free memory as Untyped remainders, and a fold may need one remainder per hole | **No amendment needed: the demand sums to 45 of 64** (§6.1). Manager: 32 region remainders + 4 hole remainders + 1 in-flight carve = **37**. Region-holding clients (client-local retype, §5.1): `CONFIG_MEM_MGR_MAX_REGION_HOLDERS` = 2 × (1 region remainder + 1 carve remainder) = **4**. Reserve for debug/test seams and the `CONFIG_MEM_MGR_SRV=0` root task = **4**. Total **45**, headroom 19. **Binding constraint, named: the shared system-wide bound.** A per-task quota *cannot* bind — `sdf_role_bounds()` returns `untyped_quota = 0` for every role today (`boot_sdf.cpp:713–727`, values-only), and when M12 sets the manager row to 40 that is still < 64. **Client grants consume no Untyped at all:** a grant is a `Frame`/carved-object cap in the *client's* CSpace, charged to `CONFIG_MAX_PER_TASK_OBJECTS` (32/client) — a *different counter* from the Untyped live bound, which is why "16 clients × 32 = 512 potential live objects" is not a conflict with 64 and was never summed into it. Enforcement stays where it is (the live-count check in `alloc_object()`), plus a new composed-demand pre-check: `sdf_compose` sums the declared Untyped caps per row against `CONFIG_CAP_MAX_UNTYPED` and refuses with `SDF_ERR_BOUND_EXCEEDED`. **Q-1 is closed: no Q7 amendment.** |
| `CONFIG_CSLOT_COUNT` = 64 per CNode, "2 CNodes for infra servers" | the manager must reach 16 client CSpace roots, which reads like 16 CNodes | **No amendment to the CNode count either.** Q7's "2 CNodes" bounds CNode *objects owned per task*; the manager owns exactly **1** (its root). The 16 are `CapType::CNode` **cap references** in that root: `sys_cap_grant()` resolves its destination as a CNODE cap held by the caller (`syscall_handlers_cap.cpp:46–64`). Handle-resolution proof that they cannot extend addressable space: a user handle is `encode_user_handle(cspace_id, slot, gen)`, so it always resolves in the CSpace whose `cspace_id` it embeds; a cap *to a foreign CNode* yields a grant destination inside that task's 64 slots, never a 65th slot in the manager's. A second owned CNode would need its own `cspace_id` and a decode rule that does not exist. The 16 references cost 16 of the 64 slots — which is why §6.1 is the real constraint, and why regions are reserved rather than fragmented freely. |
| `CONFIG_MAX_PER_TASK_OBJECTS_INFRA` = 256 for mem-mgr/supervisor rows | landed by F9/#562 (`CONFIG_MAX_PER_TASK_OBJECTS` = 32 elsewhere) | the mem-mgr row reads INFRA; runtime quota enforced per task in retype and via `sdf_role_bounds().untyped_quota`; exceed → `CAP_ERR_QUOTA` → `MEM_ERR_QUOTA` |
| `CONFIG_CAP_MAX_DEATH_WATCHES` = 32 | supervisor watching 15+ PDs, plus clients for the manager | **the mem-mgr takes 0 death watches.** Reclaim on client death runs from the §10 D4 derivation funnel (§7.4), mirroring the PROC_MGR precedent ("hold releases run from the death funnel, never a death watch"). 32 remains sufficient for the supervisor's 15 rows plus spares. |
| `CONFIG_MEM_HANDOVER_MAX_RUNS` = 64 | 64 runs × 1 slot would consume the whole CSpace | cap handed runs at `CONFIG_MEM_MGR_MAX_RUNS` = 32; surplus runs stay kernel-retained and are reported as `runs_capped` in the map page (typed degradation, never silent) |
| `CONFIG_DRIVER_PD_MAX_CAPS` = 8 | the manager needs >= 16 client CNode caps | new row bound `CONFIG_MEM_MGR_MAX_CLIENT_CNODES` = 16 with its own `static_assert` and role-table sizing; `sdf_check_bounds` refuses an over-subscribed row before anything mints |
| `CONFIG_CAP_MAX_FRAME_MAPS` = 8 | per-task mappings, not allocations | unchanged: mappings stay per-task and transient (64/65 KEEP) |
| `CONFIG_MAX_TASKS` = 64 | one more PD row | one more task; no conflict |

### 6.1 CSpace budget arithmetic (mem-mgr, `CONFIG_CSLOT_COUNT` = 64)

    32  region remainder caps (one per run, replaced in place on each carve)
     4  hole remainders (CONFIG_MEM_MGR_MAX_HOLES; adopted from Untyped gifts, §3.3)
    16  client CNode caps (GRANT right: forward-grant destinations)
     4  client return slots (CONFIG_MEM_MGR_RETURN_SLOTS: 107 install targets + receipts)
     1  reserved death-path return slot (never counted against the client pool, §7.4)
     1  region-return doorbell (Notify)
     1  supervisor pressure endpoint (Notify — added by this revision, §2.1/§7.3)
     1  memory-map page (Frame)
     1  BIND endpoint (the SPSC window's proof slot)
     3  transient (target slot during a carve, child-install and rollback headroom)
    --
    64

The budget still sums to **exactly 64**, and the items that pay for the additions are named: the
pre-revision "2 proof / root spares" shrink to 1 (the BIND endpoint) and the "8 transient + 4 spare"
shrink to 3 transient, which funds the 4 client return slots, the reserved death slot and the
supervisor endpoint. The 4 hole remainders are also the row that bounds the 37-Untyped demand in §6.

**Client return slots are 4, not 16, on purpose.** A gift occupies a return slot only between 107 and
FREE, and the kernel refuses the 5th with `MEM_RETURN_SLOT_FULL` (bounded backpressure, §3.3). The
*reserved death-path slot* is excluded from that pool, so a client burst can never starve a dying
client's reclaim and a death burst can never consume the client-visible budget — the two failure
modes are structurally separated (F-1).

Slot exhaustion is a first-class typed condition (`MEM_ERR_CSLOT`) and a pressure report, never
a silent stall.

---

## 7. Supervisor interplay and the R-MEM hook

### 7.1 mem-mgr is critical (§9.3, Q12) — no survival

- A new `PdRole::MEM_MGR` row (appended last, `kPdRoleCount` increments with a
  `static_assert`), restart class **critical**, carrying an SDF-declared fail-safe contribution
  (safe outputs + quiesce order). `sdf_compose` **rejects** a critical/restartable row without
  one (§7.1, §9.3 R-MEM).
- The death path is unchanged mechanically: the funnel latches the record (INV-MK-6, <= 2 tick
  visibility, M1/#516), the supervisor observes, then drives the two-phase recovery — R-FAILSAFE
  state first (quiesce clients, stop granting), **then** reboot. A redundant mem-mgr is never an
  option: revoke-cascade makes survival incoherent (Q12, verbatim).
- Reboot-loop guard: the consecutive-early-death counter must be readable from the SDF row; the
  mechanism itself is #634's, not this issue's.
- A kernel recovery path is **forbidden** (INV-MK-1 / §12: no runtime failover into kernel
  allocation).

### 7.2 Fail-safe drive (what the manager does before the reboot)

Ordered, deniable, non-allocating: (1) latch `failsafe_engaged`, checked at ALLOC step 1;
(2) answer in-flight requests with `MEM_ERR_FAILSAFE`; (3) drain the doorbell **without folding** —
  every drained gift is re-parked in `quarantine[]`/`unclaimed[]` (both bounded, §2.4) and none is
  ever disposed, so the fail-safe drive cannot leak frames either;
(4) Notify the supervisor's fail-safe pulse; (5) park in receive. Nothing in this sequence
allocates, so it is safe in any pressure state.

### 7.3 Pool-dry reporting — hook only, do not build (#635)

- Reserve `MemPressureReason::MEM_MGR_DRY = 8` (reasons 0-7 are consumed today).
- **Q-3 DECIDED — direct pulse, no kernel relay (F-6).** The PD sends the **existing** pulse
  encoding `kMemPressurePulseBase | 8` to the supervisor's Notify endpoint, using the cap composed
  in §2.1 (slot line in §6.1). A kernel relay is rejected: it would need a new syscall number for a
  report the kernel deliberately does not interpret (last bullet here), and it would re-create the
  global memory view M12 removes.
- Detection points (four): no region can serve, remainders below `CONFIG_MEM_MGR_DRY_PCT`, the
  grants table full, the client return-slot pool full.
- **Timeliness is best-effort, bounded by PD schedulability — never the WARN-1 bound (F-7).**
  WARN-1 is a *kernel tick-tail* bound (spec §9.1 ll.816–824: latch at T → `service_pending()` at
  the next tick tail → dispatch). A PD-originated pulse first waits for the manager itself to be
  scheduled and to execute the send, which under load is unbounded by construction, so claiming
  "T to T+2" for it would be a liveness claim the mechanism cannot meet. The two channels are
  therefore stated as distinct, and both are honest:
  kernel-originated pressure → the `MEM_PRESSURE_RECV` (106) record, ≤ 2-tick WARN-1 bound;
  manager-originated pressure → an endpoint notification carrying the same pulse encoding,
  delivered whenever the manager runs, once per latch, with **no** kernel-tail bound claimed.
  §9.1's WARN-1 is neither weakened nor stretched by this hook.
- This design fixes: the reason byte, the pulse value, the four detection points, the once-per-latch
  rule and the rule that the PD must never allocate in order to report. #635 adds the supervisor's
  consume path and the SDF fail-safe rows.
- The kernel half is deliberately **not** extended: teaching the kernel mem-mgr internals would
  re-create the global view that M12 removes.

### 7.4 Reclaim on client death (§10 D4 + G-1)

**The dispose-to-PMM fallback is deleted (F-1).** There is no reachable path on which a reclaimed
frame is returned to the frozen bitmap: that path *is* the G-1 leak (§1.1), and it is exactly what
makes "typed degradation" and "PMM delta 0" mutually unsatisfiable in the same gate — the old
full-slot leg had to assert both at once and could not.

At `drain_task` / `complete_teardown`, a cap whose derivation ancestor is the mem-mgr's region
Untyped takes the **donation arm**, which is bounded, allocation-free and invariant-preserving at
every level:

1. **Reserved death-path return slot (first choice).** One return slot is permanently reserved for
   this arm (§6.1) and is *excluded* from the client-visible pool, so a client burst cannot starve a
   dying client's reclaim and a death burst cannot consume the client-visible budget. Install there,
   Notify-pulse the doorbell. The manager folds on **provenance alone** at its next service, because
   the donor CSpace is gone and no receipt can ever be presented (§3.3 wire-state 2).
2. **Bounded holding ring (second choice).** If the reserved slot is still occupied (the previous
   death donation has not been drained), the funnel parks the donation in a static kernel ring
   `mem_mgr_donation_pending[CONFIG_MEM_MGR_DONATION_RING = 8]`, each entry holding a **strong
   reference** to the cap object (`KernelObject::acquire`), not a CSpace slot and not a copy of the
   frames. The ring is drained by the same doorbell pulse the manager emits when it serves an item,
   so the retry is event-driven, not polled. Frames are *held*, never disposed.
3. **Both full — still no loss.** The funnel answers the death path with
   `MEM_RETURN_SLOT_FULL`, latches the dry report (§7.3) and **retains the frames**: the donation
   stays held and the retry remains doorbell-driven, exactly as in (2). A manager that never drains
   means the manager is dead, and a dead manager is R-FAILSAFE → reboot (Q12), where retained frames
   are beside the point. The invariant this buys is the one that matters: **no frame ever reaches
   the PMM bitmap on the reclaim path**, so the full-slot leg can assert the typed answer *and*
   PMM delta 0 simultaneously (§8.1, §8.3 gate 6).

Invariants: the death path performs no allocation, no PMM mutation and no fold; it holds no
spinlock across the install (lock order stays scheduler → queue → leaf; both the slot install and
the ring push are leaf operations); the ring is static (INV-MK-2) with a compile-time bound
(`static_assert(CONFIG_MEM_MGR_DONATION_RING <= 8)`). The pressure latch and the dmesg row survive
from the old text — they now describe the *bounded hold*, not a lossy fallback.

---

## 8. Verification shape

### 8.1 New class `mm_usermgr` (QE-owned on testbed; stub names only here)

| Stub | Asserts |
|---|---|
| `mm_usermgr_handover_inventory` | the map page matches `HandoverStatus` exactly (runs, pages, capped, reserve); every published slot/gen pair resolves to a live `UntypedMem` covering the published range (harness-side kernel inspection — **no client-side synthetic retype probe**, which `claim_once()` makes irreversible, §2.3); a stale slot/gen pair is refused; the first real carve succeeds on the first published run |
| `mm_usermgr_alloc_no_pmm_delta` | 64 ALLOC calls: `PMM` free pages, the window-scoped counter (#639) and the ResourceTracker cap-object count are unchanged before and after (INV-MK-1, #193 acceptance 1), **and the MemPool header delta equals the live cap-object delta** (§5.5 — the accepted bounded residual, asserted rather than assumed) |
| `mm_usermgr_budget_deny` | a client at its budget gets `MEM_ERR_BUDGET`; other clients unaffected; the grant count proves no carve happened |
| `mm_usermgr_oom_typed` | a manager partition exhausted → `MEM_ERR_EXHAUSTED`, kernel alive, no panic, no watchdog kill, other partitions serve normally |
| `mm_usermgr_partition_isolation` | a handle-guessing sweep across partitions yields only `MEM_ERR_NOT_YOURS` / `CAP_ERR_BAD_HANDLE`; no foreign phys is ever named |
| `mm_usermgr_return_recycles` | ALLOC → 107 → FREE(matching receipt) → ALLOC returns the same phys; PMM and window deltas are 0; a third party never observes the range in between. **Pinned leg (named here — F-11):** a `PINNED` grant refuses FREE with `MEM_ERR_PINNED`, and a *direct 107* donation of that same range is quarantined (no fold, bitmap untouched, one dry report) — proving the pin check lives at the fold point and not at a syscall |
| `mm_usermgr_return_protocol` | the §3.3 wire-state table, leg by leg: FREE without a receipt → `MEM_ERR_NO_RECEIPT` (grant still live, budget still charged); FREE twice → `MEM_ERR_STALE_RECEIPT`; 107 without FREE folded on the provenance arm; a full client pool → `MEM_RETURN_SLOT_FULL` with the donor's cap intact and no frame movement |
| `mm_usermgr_rpc_bound` | a silent server yields a typed timeout inside the declared bound; server death mid-call yields `PEER_DIED`; no strand, no unheld reply token |
| `mm_usermgr_death_reclaim` | kill a client holding three grants → tracker delta 0, frames back in the manager inventory, **zero `PMM::free_page` calls on the death path** (window-scoped counter #639 delta 0). Full-slot leg (§7.4 arm 3): with the client pool, the reserved death slot **and** all 8 ring entries occupied, the death path answers `MEM_RETURN_SLOT_FULL`, the frames are **held not disposed** (PMM delta 0, ring occupancy 8), and the doorbell-driven retry folds every one of them once the manager drains — the typed answer and the delta-0 proof asserted in the same leg |
| `mem_mgr_static_pools_leg` | with `CONFIG_STATIC_POOLS_ONLY=1` every post-init PMM entry denies while ALLOC / RETYPE / FREE still succeed (retype is not PMM) |
| `mm_usermgr_no_brk` | the PD issues zero `SYS_BRK` calls and its `_sbrk` returns `-ENOMEM` |
| `mm_usermgr_arch_parity` | the five core legs on `aarch64` and `riscv64` — the design is arch-neutral by construction, and this leg is the proof |

### 8.2 Existing classes to run per stage

`mem_handover`, `cap_untyped`, `cap_vspace`, `core_memory`, `capability`, `ipc`,
`servers`, `cap_broker`, `proc_elf` (exec path), `drivers` and `storage` (pinned DMA legs).
Discipline throughout (§13.2): every test under `test_isolate` snapshot/restore with
`ResourceTracker::check` delta 0, kill and restart cycles included.

### 8.3 M12 gate criteria (all of them, or M12 is not done)

1. The 2×3 matrix green: `scripts/run_all_classes.sh {x86_64,aarch64,riscv64} {debug,release}`.
2. `syscall_surface` asserts the exact set: 63 retired, 107 added (`MEM_PRESSURE_WATCH`/`_RECV` at 105/106 unchanged), `MAX_SYSCALL` = **108** (was 107).
3. `CONFIG_STATIC_POOLS_ONLY=1` green on all three arches with the new class.
4. Zero **PMM** allocation on any client allocation path — counter proof, not review: the PMM
   free count, the window-scoped counter (#639), the task/queue/endpoint counters and the IPC-queue
   delta are unchanged, **and** the MemPool descriptor delta equals the live cap-object delta (§5.5).
   PMM-only is the narrowed, provable claim; the descriptor draw is the accepted bounded residual.
5. Every exhaustion leg returns a typed error; a grep gate shows no `ENSURE` / `ASSERT` on a
   reachable-exhaustion branch in the new TUs (CODING_STYLE §5.1).
6. `ResourceTracker` delta 0 across kill/restart and across the full alloc/107/FREE cycle —
   **including the death path's full-slot leg** (§7.4): that leg asserts the typed
   `MEM_RETURN_SLOT_FULL` **and** PMM delta 0 in the same run, because the frames are held, not
   disposed. A leg that can only satisfy one of the two is a failed gate.
7. SIL 3 audit APPROVED on the diff (production paths only).

---

## 9. Staging and explicit non-goals

### Stage A — independently landable now (kernel allocators still present)

- New `PdRole::MEM_MGR` row, `CapKind::CNODE`, and `sdf_check_bounds` wiring; the manager
  task exists, BINDs and serves a fail-closed subset.
- Handover target moves from root to mem-mgr behind `CONFIG_MEM_MGR_SRV` (default 0, mirroring
  `CONFIG_TIMER_SRV`); map page and handle publication; `transfer_all_to` consumed.
- `MemRpc` with ALLOC / STATS / FREE, where FREE answers `MEM_ERR_UNSUPPORTED` until Stage B —
  an explicit typed deny, never a silent leak (a **Stage-A-only** error: it appears in §4.3, §4.4
  and the §10 matrix, and both the arm and the reply are deleted at Stage B).
- The reserved death-path return slot and the supervisor pressure endpoint are composed here — one
  §6.1 slot each, no behaviour, so the budget is exercised from the first landing.
- Budgets, identity, isolation, typed OOM, the `mm_usermgr` class.
- Gate: the new class green on three arches with kernel paths untouched, and the
  `CONFIG_MEM_MGR_SRV=0` build behaviourally identical.

### Stage B — the reclaim flip

- `UNTYPED_RETURN` (107) with the 4 client return slots, the doorbell, the receipt protocol
  (§3.3), the §7.4 death-donation arm (reserved slot + holding ring), FREE enabled, and the
  `CAP_RETYPE` child-handle extension (§5.6).
- **Delete the Stage-A `MEM_ERR_UNSUPPORTED` arm in the same change** — it must not survive the
  flip, or Stage B ships a dead error path the matrix no longer explains.
- Gate: `return_recycles`, `return_protocol` and `death_reclaim` green (full-slot leg included);
  PMM free count unchanged; the §6.1 slot budget proven under worst-case grant churn.

### Stage C — the creation flip (this is "M12")

- `FRAME_CREATE` (63) retired; retype-only creation enforced on every **composed** path (the ELF
  and VMM paths consume pre-accounted grants through §5.5.1); `CONFIG_STATIC_POOLS_ONLY=1` legs
  green **on a composition with no app tasks**; 44-46 moved for composed clients only.
- The three §5.3 residuals are declared, not implied: app-task ALLOC/FRAME_MAP keep the retained
  kernel allocators behind `CONFIG_MEM_MGR_APPS=0` (so INV-MK-1 stays VIOLATED for that class until
  M14 — written down, not glossed), 44-46 stay kernel-side behind `CONFIG_MEM_MGR_SRV=0`, and
  BUDGET_SET answers `MEM_ERR_POLICY` for everyone.
- Gate: §8.3 in full, plus the M5 supervisor restart protocol (§8.7 item 3).

### Explicit non-goals

No pager or external-pager semantics; no swap, overcommit, compaction or page migration; no NUMA
and no cache-colour *policy* (pass-through hint only); no supervisor-side mem-mgr restart; no
capability transfer over IPC messages (`Message` stays cap-free — that is a separate mechanism);
no change to FRAME_MAP / FRAME_UNMAP semantics; no huge pages; no IOMMU policy change; no fix of
#639 beyond consuming its window-scoped counter; no descriptor-from-region carve (§5.5 hole); no
single-arch shortcut — the design is arch-neutral by construction (INV-MK-10).

---

## 10. Consolidated deny matrix ("fail-closed everywhere")

| Condition | Detected at | Answer | System effect |
|---|---|---|---|
| client over budget | ALLOC step 2 | `MEM_ERR_BUDGET` | none |
| no region can serve | ALLOC step 4 | `MEM_ERR_EXHAUSTED` + dry hook | none, pressure visible |
| fragmentation | ALLOC step 4 | `MEM_ERR_FRAGMENTED` + dry hook | none |
| grants table full | ALLOC step 3 | `MEM_ERR_GRANTS_FULL` | none |
| own CSpace full | ALLOC step 5/7 | `MEM_ERR_CSLOT` + dry hook | rollback already complete |
| `CONFIG_CAP_MAX_UNTYPED` hit | inside `alloc_object()` | `CAP_ERR_CHILD_UNAVAILABLE` → `MEM_ERR_UNTYPED_FULL` | carve unwound, region intact |
| stale or absent client CSpace | ALLOC step 6 | `MEM_ERR_NO_TARGET` | target slot deleted |
| foreign handle | FREE step 2 / GRANT step 1 | `MEM_ERR_NOT_YOURS` | none |
| DMA-live range | FREE step 2 fast path, **and** drain validation step 5 for a direct 107 | `MEM_ERR_PINNED` / quarantine + one dry report | no fold, allocatable bitmap untouched (INV-MK-9, spec §10 D2) |
| FREE without a receipt | FREE step 3 | `MEM_ERR_NO_RECEIPT` | none; grant stays live, budget stays charged |
| receipt / doorbell mismatch or second FREE | FREE step 4 | `MEM_ERR_STALE_RECEIPT` | none; nothing folded |
| return slots full (client pool) | `UNTYPED_RETURN` step 4 | `MEM_RETURN_SLOT_FULL` | caller keeps its cap, retries after the drain (bounded), dry report |
| return slots + death slot + ring full | death funnel (§7.4 arm 3) | `MEM_RETURN_SLOT_FULL` + hold | frames **held**, no PMM mutation, doorbell-driven retry (typed answer and delta 0 co-asserted) |
| return of a foreign ancestor | `UNTYPED_RETURN` step 2/3 | `MEM_RETURN_NOT_OWNED` / `MEM_RETURN_BAD_HANDLE` | none, no PMM mutation |
| FREE in Stage A | FREE dispatch | `MEM_ERR_UNSUPPORTED` (Stage A only) | none; removed at Stage B |
| BUDGET_SET from anyone pre-M14 | BUDGET_SET dispatch | `MEM_ERR_POLICY` | none; SDF budgets are static |
| server silent / dead | caller proxy | typed timeout / `PEER_DIED` | client errors, kernel untouched |
| server death | death funnel | critical-restart class | R-FAILSAFE, then reboot (Q12) |
| failsafe engaged | ALLOC step 1 | `MEM_ERR_FAILSAFE` | quiesce, no allocation |

---

## 11. SIL 3 risk register (design level)

- **[S1] Free-path frame loss.** If FREE ships before `UNTYPED_RETURN`, freed frames land in a
  frozen PMM bitmap and become unreachable — a silent permanent capacity leak that also falsifies
  INV-PMM-1. *Mitigation:* Stage A ships FREE as `MEM_ERR_UNSUPPORTED`; the reclaim flip is a
  separate stage with its own gate (§9), and the return order is fixed at 107 → FREE (§3.3).
- **[S1] PMM / cap accounting divergence.** Any dispose-to-PMM on a serving path breaks "PMM free
  count unchanged". *Mitigation:* dispose is deleted from the design — one reclaim arm (§7.4) whose
  only capacity answers are a held slot and a bounded holding ring; counter assertions in four QE
  legs; tracker delta 0 including the full-slot leg (§8.1).
- **[S1] Double release of a returned cap.** A cap returned twice, or returned after `CAP_DELETE`,
  could free frames twice. *Mitigation:* the receipt is minted only by a successful install and the
  install consumes the donor's handle, so a second fold is structurally impossible (§3.3); on top of
  that, slot generation plus the provenance walk runs before any bitmap touch, and a rejected item
  is dropped with a dmesg row rather than retried blindly.
- **[S1] Budget bypass through a kernel-proxied path.** Kernel-originated ELF/VMM grants could hand
  out pages outside the target task's budget. *Mitigation:* single accounting — the manager charges
  the target identity once and the kernel-side check is verify-only on those paths (§5.5.1); the
  call is bounded by the per-server RPC bound and maps a dead manager to a typed load failure
  instead of a PMM fallback.
- **[S2] A blocked call into a userspace manager on the exec path.** The kernel now waits on a PD.
  *Mitigation:* the call is issued only from a schedulable task context (never IRQ, never idle,
  never under a scheduler or queue lock), bounded by Q5's interim 5000 ticks, and a dead/unready
  manager yields `ElfError::NOMEM` / a typed map failure — never a retry loop and never PMM
  fallback (§5.5.1).
- **[S2] Pinned-donation laundering.** A client donating a DMA-live range directly through 107 to
  skip the FREE-time pin check. *Mitigation:* the pin check lives at the single fold point, so 107
  and FREE are validated identically, and refusal quarantines rather than folds (§3.3, §3.4).
- **[S2] Death-storm capacity.** A burst of client deaths filling every return slot. *Mitigation:*
  a reserved death slot excluded from the client pool plus a bounded strong-reference ring; the
  overflow is a typed answer with the frames held, never a dispose (§7.4).
- **[S1] Revoke-of-region-root cascade.** A revoke reaching a shared region destroys unrelated
  clients' objects. *Mitigation:* region-root revoke is reachable only from the fail-safe drive
  (§7.2) behind the explicit `failsafe_engaged` latch; serving paths use slot-only deletes and
  per-client revokes.
- **[S2] Return-slot DoS.** A client filling the doorbell stalls other clients' frees.
  *Mitigation:* 4 bounded client slots plus a **reserved death-path slot excluded from the client
  pool** (§6.1/§7.4), per-client free pacing, typed `BUSY` / `SLOT_FULL`, dry hook — so a hostile
  client can never delay a dying client's reclaim.
- **[S2] Fragmentation under mixed-size churn.** *Mitigation:* typed `MEM_ERR_FRAGMENTED`,
  coalesce-with-watermark, the §6.1 reservation, and a churn leg in Stage B.
- **[S2] Identity trust.** The PD using the payload `owner_id` instead of the kernel stamp.
  *Mitigation:* the stamp comparison is the first statement of every op, mismatch is a deny plus a
  dmesg row — a one-line invariant an auditor can check by inspection.
- **[S3]** MemPool descriptor consumption is the accepted **bounded** residual (§5.5): ≤ 64 live
  headers, tied to the live cap-object delta and asserted in gate 4 — reconciled, no longer
  unaccounted.
- **[S3]** Colour hints are advisory; no cache-partition guarantee is claimed.
- **[S3]** `CONFIG_MEM_MGR_MAX_CLIENTS` = 16 covers the current 15-row system with one spare; a
  further client row must be refused at compose time (`SDF_ERR_BOUNDS`), not at runtime.

---

## 12. Owner decisions (Q-1/Q-2/Q-3 all closed in this revision — no blocker before the plan pass)

1. **Q-1 — Q7 amendment: CLOSED, none required.** The Untyped demand sums to 45 of the 64 shared
   bound and the CNode-count row stands on a handle-resolution argument (§6), so
   `CONFIG_CAP_MAX_UNTYPED` stays 64 and Q7 needs no amendment. The owner action left at the plan
   pass is to record the §6.1 slot table as the authoritative CSpace budget and the new
   composed-demand pre-check.
2. **Q-2 — M14 dependency: DECIDED (defer).** 44-46, app-task ALLOC/FRAME_MAP and BUDGET_SET all land
   at M14; the three residuals and the `CONFIG_MEM_MGR_APPS=0` knob are stated in §5.3. The owner
   action is only the knob's default at the plan pass.
3. **Q-3 — dry-report ownership: DECIDED (direct pulse).** The PD pulses the supervisor's endpoint
   (cap composed in §2.1, slot in §6.1); no new syscall. Timeliness is best-effort and bounded by PD
   schedulability (§7.3), and WARN-1 keeps covering only the kernel-originated channel.

---

## 13. File inventory (design level; no arch-specific files)

**New:** `kernel/memory/mem_mgr_errors.hpp`, `kernel/memory/mem_mgr_boot.{hpp,cpp}` (map page,
role resolution), `kernel/memory/mem_mgr_srv.{hpp,cpp}` (proxy + epoch, `timer_srv` shape),
`kernel/syscall/syscall_handlers_untyped.cpp` (107), `src/userspace/mem-mgr-pd.c`,
`docs/specs/mem-mgr.md`.

**Touched:** `nexios_config.h` (knobs, bounds, `static_assert` pairs — `CONFIG_MEM_MGR_MAX_HOLES`,
`CONFIG_MEM_MGR_RETURN_SLOTS`, `CONFIG_MEM_MGR_MAX_QUARANTINE`,
`CONFIG_MEM_MGR_DONATION_RING`, `CONFIG_MEM_MGR_UNCLAIMED`, `CONFIG_MEM_MGR_APPS`),
`task/boot_sdf.{hpp,cpp}` (row, `CapKind::CNODE`, supervisor pressure endpoint, bounds),
`elf/elf_loader.cpp` + `memory/vmm.cpp` (§5.5.1 call shape: request a grant, never allocate),
`task/taskdefs.cpp` (handover target, death-funnel donation arm, holding ring),
`memory/untyped_handover.*` (publish), `cap/untyped.*` + `syscall/syscall_handlers_cap.cpp`
(child-handle arg3), `syscall/syscall_handlers_shm.cpp` (63 retirement), `syscall/syscall.hpp`
(numbers, `MAX_SYSCALL`), `memory/pmm.cpp` + `cap/frame.cpp` + `cap/carved_object.cpp`
(donation hook), and `docs/specs/microkernel-transition.md` (§8.2 status column only — the plan
pass, not this design).

---

## 14. Traceability (requirement → enforcement → test)

| Requirement | Enforcement point | Test |
|---|---|---|
| INV-MK-1, no kernel allocation for a task | PMM deny set plus the retype-only matrix (§5.5) | `mm_usermgr_alloc_no_pmm_delta`, `mem_mgr_static_pools_leg` |
| INV-MK-3, bounded RPC | 48 B `MemRpc`, proxy bound, deferral rule | `mm_usermgr_rpc_bound` |
| INV-MK-2, static bounds | §2.4 sizing, §6 table, `sdf_compose` demand check | `mk_inv_static_bounds` (existing) |
| INV-MK-7 and §4.2 revoke semantics | provenance walk, slot-only deletes, region-root guard | `mm_usermgr_partition_isolation`, `mk_cap_delete_vs_revoke` |
| INV-MK-9, absent mechanism denies | PINNED deny at the single fold point (§3.3 step 2, §3.4) covering FREE **and** direct 107, no-IOMMU deny, fail-closed acceptance (§2.3) | `mm_usermgr_return_recycles` (pinned leg), `block_dma_isolated` |
| Return protocol completeness (§3.3 wire states) | receipt minted at install, single fold point, typed answers for every interleaving | `mm_usermgr_return_protocol`, `mm_usermgr_death_reclaim` (full-slot leg) |
| Single accounting on kernel-originated grants (§5.5.1) | manager charges the target identity; kernel-side check verify-only | `mm_usermgr_budget_deny`, `proc_elf` |
| INV-MK-6 and §9.1 death visibility | unchanged funnel plus the critical row | `mk_death_visible_bounded`, `mm_usermgr_death_reclaim` |
| R-MEM (§9.1 WARN-1) | reason 8, the supervisor pressure endpoint (§2.1/§6.1) and the pulse hook (§7.3) — the ≤2-tick bound covers only the kernel channel; the manager channel is best-effort | #635 (out of scope here) |
| Q12 two-phase recovery | fail-safe drive §7.2 and the row declaration | `srv_supervisor` (M5 and beyond) |
