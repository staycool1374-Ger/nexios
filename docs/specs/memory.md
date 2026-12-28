# Memory Subsystem Specification (PMM / MemPool / VMM / Stacks / Snapshot)

**Semantics:** binding contracts for physical-memory management, the fixed
MemPool allocator, the VMM page-table layer, kernel/user stack provisioning,
guard pages, and the test snapshot-restore isolation mechanism.
Synthesis of the historical memory papers (subsystem audit fix-spec,
memory-protection requirements, kstack-window pool, stack-guard design,
fork deep-copy, HHDM snapshot-restore, cumulative-corruption investigation)
whose originals were removed 2026-11 after extraction — see git history
for the source papers.  `[IMPLEMENTED]` = code-verified.

## 1. Memory Layout

```
 phys 0                                  HHDM = 0xFFFF800000000000 (direct map)
  0x1000   PML4 (kernel)                 PML4[0]   = PDPT_IDENTITY (low 512 GB)
  0x2000   PDPT (identity)               PML4[256] = PDPT_HIGHER (kernel half)
  0x3000   PD (identity, huge 2 MiB)     PML4[1..255,257..511] zeroed
  ...                                    0xFFFF900000000000 = kslot window (16 MiB)
  ~4 MB    kernel image / data
  ...                                    0xFFFF8000xxxxxxxx = HHDM alias of RAM
```

- **PMM** manages the allocation bitmap (1 bit/page), the user/kernel owner
  bitmap (1 = USER), the O(1) free list, and the reserved page-table pool.
- **MemPool** manages fixed-size blocks; pool-2 = 64-byte blocks, 320 blocks.

### 1.1 Address constants
```
HHDM_OFFSET     = 0xFFFF800000000000   (kernel direct map of all RAM)
KERNEL_STACK_BASE = 0xFFFF900000000000 (private kstack VA window, 16 MiB)
USER_SPACE_LIMIT = 0x00007FFFFFFFFFFF (x86_64)
```

## 2. VMM / Page-Table Contract

- `map_page_in_pml4(va, phys, user, ...)` **must not** map a KERNEL-owned page
  user-accessible: `ENSURE(PMM::is_user_page(phys))` (VULN-004, IMPLEMENTED).
- All newly allocated page-table pages MUST use `PMM::alloc_user_page()` for
  user-space hierarchies so `VMM::free_user_pages()` can free them
  (fork spec, IMPLEMENTED).
- **Empty-table reclaim (issue #789, INV-RECLAIM-1).** `unmap_page_in_pml4`
  clears the leaf, flushes the VA, then walks back up the user-half table
  chain and releases every now-empty intermediate table (PDPT/PD/PT on
  x86_64/aarch64; L1/L2 on Sv39) only while ALL guards hold: (a) target
  PML4 is not the kernel PML4; (b) root index < `arch::PML4_USER_COUNT`;
  (c) all `PAGE_TABLE_ENTRIES` entries are zero; (d) `PMM::is_managed_page`
  && `PMM::is_user_page`; (e) `!cap::VSpaceMap::is_linked(table_phys)`
  (carved-VSpace table caps are user-owned but cap-owned); (f) the VA is
  outside every registered `preallocate_user_window` (same-pml4/same-base
  ranges merge; table overflow latches a fail-closed no-reclaim flag);
  (g) every descended child table is managed + allocated before scanning
  (INV-PMM-1); (h) the parent entry is zeroed before `PMM::free_page`;
  (i) the root PML4 page is never freed; (j) the walk stops at the first
  refusal (leak-safe); (k) the root is not an activated carved VSpace:
  carved table caps are cap-owned, so carved teardown drains the foreign
  frames while their VSpaceMap links are still registered and only then
  drops the links.  `VMM::unmap_page` (kernel PML4) never frees page
  tables — kernel-half tables are boot-shared by value across clones and
  pool-managed (#418/#526; `wcet_vmm_map_unmap`).  **Cross-CPU
  acknowledged shootdown (issue #791, INV-TLB-ACK-0..5).** Today user
  address spaces are CPU0-pinned (`scheduler_queue.cpp` clamp: user tasks
  CPU0-only, APs run only kernel tasks on the kernel root), so no remote
  CPU walks a user root or holds a user TLB entry; existing async paths
  remain sufficient. `VMM::cross_cpu_user_roots_live()` is an atomic gate
  (false in production today; QE test hook
  `set_cross_cpu_user_roots_live_for_test` only). Gate false keeps the
  four release families byte-identical: reclaim suffix loop,
  `free_user_pages` tail `tlb_shootdown(0,0,true)`, `VSpaceMap::{
  invalidate_table,invalidate_vspace,invalidate_vspace_links_only}`, and
  `CarveBinding::deactivate`. Gate true swaps each to the acknowledged
  full shootdown (`VMM::tlb_shootdown_acknowledged`/
  `release_table_shootdown`): local full flush then per-arch ack (x86
  hook-free per-slot lock + monotonic `issued`/`applied` tickets + bounded
  wait; aarch64 `dsb ish` barriers + `full_seq` ACQ_REL token, SGI-10
  handler snapshot before `tlb_flush_all` and monotonic commit after;
  riscv `fence iorw,iorw` + synchronous SBI RFENCE or mailbox
  `full_fence_token` max-CAS payload with full-branch-only commit and
  receiver fence). Only a `release_context_safe()` context (CPU0, IF==1,
  not syscall trap, `isr_nesting==0`, no spinlock held) may run the
  blocking wait; unsafe or unacknowledged calls increment
  `shootdown_ack_failures()` and panic fail-closed before any free.
  Gate-true reclaim uses the stop-not-abort suffix algorithm (guards
  (a)-(k) above; zero parents before ack before free). Flipping the gate
  in production is the future cross-CPU-user-root milestone's
  responsibility and requires converting every currently release-unsafe
  caller (thread-group teardown under IrqGuard+SpinLock,
  waitpid/thread-join/tick-ISR zombie cleanup, carve dispose/revoke and
  unmap/ELF syscall paths, `cleanup_step_try`, `irq_thread` destroy) to
  release-safe context or a deferred-release design, plus dead-task root
  quiescence and per-root software-walker quiescence (acknowledged
  shootdown is not a walker lock). This contract replaces the #789 #791
  residual note.
- Huge-page splitting: 2 MiB → new PT + 512×4 KiB copies; 1 GiB → 512 PD
  entries (fork spec).
- **Remap hazard [OPEN]:** `map_page_in_pml4` unconditionally overwrites a
  present leaf PTE (vmm.cpp:558) and does not free the old USER page.  Mapping
  over an existing mapping orphans the old page (e.g. the yield-stub collision
  in `buffer_pool_exhaustion`; fixed in v0.3.11 by moving the buffer base VA,
  but the general remap-orphan remains a latent leak).

### 2.1 Fork deep copy [IMPLEMENTED]
`TaskControlBlock::clone()` → `VMM::deep_copy_user_pages()`: parent and child
get fully independent page-table trees (recursive walk, new PDPT/PD/PT + new
data pages).  `page_table_shared_ = false`.  COW deferred to a later version.

```
 parent PML4 ──clone──▶ child PML4
   ├─ user entries deep-copied (new PDPT/PD/PT/data pages)
   └─ kernel half shared read-only view
```

- Leaf vs block inheritance (issue #401 Q2, intended contract): 4 KiB
  leaves are never inherited — a leaf pointing at a non-RAM frame
  (device MMIO) stays unmapped in the child (fail-closed absence, x86 PT
  arm and riscv64 L2 arm; issue #8 S2). Only huge/block entries inherit
  kernel-owned blocks by value (issue #387).

## 3. Kernel-Stack Provisioning & Guard Pages

### 3.1 kslot window [IMPLEMENTED]
- Production kernel tasks use the private VA window `0xFFFF900000000000`
  (16 MiB) via `alloc_kslot()/map_kstack_page()/free_kslot()`; test-mode tasks
  use HHDM (`!Scheduler::is_test_active()` gate).
- The window needs exactly **10 pre-allocated page-table pages** (1 PDPT + 1 PD
  + 8 PT; each PT covers 2 MiB, 8×2 = 16 MiB), provisioned from the boot
  page-table pool into `s_kstack_pt_pages[]` — NOT restored by snapshot_restore.
- Map/unmap write directly into `s_kstack_pt_pages[pt_idx]` with `invlpg`
  (x86_64; `tlbi vmalle1` on aarch64, `sfence.vma` on riscv64), never
  `PMM::alloc` per stack.

### 3.2 Slot layout & guard page
```
 slot_base = KERNEL_STACK_BASE + i*SLOT_SIZE
   [slot_base]              guard  (unmapped 4 KiB)
   [slot_base + PAGE_SIZE]  stack  (grows down)
    #PF on cr2 ∈ window  →  find_task_by_kstack_slot → stack_overflow_hook → raw-dump + halt (issue #308)
```
Size tiers `CONFIG_STACK_SIZE_TABLE { 65536, 16384, 65536, 65536, 65536, 65536, 65536, 65536 }` (`nexios_config.h:1049`; the doubled table is CONFIG_COVERAGE-only).
The guard-page approach was adopted; software canaries are a secondary layer
(`CONFIG_TCB_WRITE_LOG` ring-buffer write tracker exists as prior art).

### 3.3 User-stack guard
`create_user()` maps the user stack at `STACK_VADDR + PAGE_SIZE`, leaving
`STACK_VADDR` unmapped → guard page below every user stack.

**Issue #311 — top-of-stack reservation:** the user-stack "after" canary is
written at `STACK_VADDR + PAGE_SIZE + STACK_SIZE - 8` (the top qword).  The
initial process argument layout (`argc`/`argv`/`envp`) built by
`setup_user_stack` grows DOWN from that same top, so it must reserve those 8
bytes (`sp = stack_top - 8`) or the canary clobbers the highest slot — the
`envp[0]` NULL terminator — making a 3-argument `main` walk a bogus pointer.

## 4. MemPool Contract

- **VULN-001 FIXED [IMPLEMENTED]:** `freed_bitmap`/`pinned_bitmap` widened from
  `[4]` to `[BITMAP_WORDS]` where `MAX_BLOCKS_PER_POOL = 320`,
  `BITMAP_WORDS = (320+63)/64 = 5`.  (This was the cumulative-corruption root
  cause: `set_block_pinned(idx≥256)` wrote `pinned_bitmap[4..7]`, past the
  4-entry array, corrupting adjacent PoolMeta static storage.)
- **VULN-002 IMPLEMENTED:** `pmm_lock_`/`mempool_lock_` are `sync::SpinLock`
  (POD, `constinit`, no heap); all mutating entry points wrapped in
  `IrqSpinLockGuard`.  OOM handler callbacks release the lock before invoking
  the handler and re-acquire for retry.
- O(1) intrusive free-list (VULN-003) deferred.
- **INV-R1 [IMPLEMENTED]:** chain from first_free == { freed && !pinned }, acyclic, free_count exact, first_free == SIZE_MAX iff free_count == 0; probed by pop_block_locked's ENSUREs.
- **INV-R2 [FIXED #638, 2026-11-29]:** every removal from the allocatable set (alloc / reserve) goes through pop_block_locked, every insertion through push_block_locked; bitmap-only mutation is confined to init() and restore_pool_meta()'s rebuild. reserve()'s pre-#638 index-scan left pinned-but-still-chain-linked blocks (!freed && pinned, reachable via stale next pointers) that tripped the pop ENSURE (P179) once the head reached a reserved index.
- PMM free-page accounting is window-scoped — see §5.1 INV-PMM-1.

## 5. PMM Owner-Bit & BufferPool Pool Contract (v0.3.11 lessons)

- Every physical page has an **owner bit** (1 = USER, 0 = KERNEL) in the owner
  bitmap.  `free_user_pages()` only frees USER-owned table pages and leaves.
- **BufferPool pool** (`POOL_PAGES = 128`, `pool_pages_[]`): a bounded USER
  cache for buffer data.  Contracts:
  1. `alloc_page()` pop and `free_page()` push MUST be slot-consistent:
     pop reads `pool_pages_[__atomic_sub_fetch(count,1)]` (= old-1), push MUST
     write `pool_pages_[__atomic_fetch_add(count,1)]` (= old).  The historical
     `__atomic_add_fetch` push stored at old+1 — an off-by-one that lost pushed
     pages to an unread slot and drifted the ResourceTracker +1
     (FIXED 2026-08-06).
  2. `pool_pages_[]` MUST be captured/restored by the snapshot
     (`capture_state/restore_state/state_bytes`), else snapshot_restore leaves
     the pool holding pages the rewound PMM bitmap has freed (+1..+128 drift).
  3. Buffer VAs MUST be ≥ `0x100000000` (documented convention) — VA
     `0x40000000` collides with the `kUserYieldStubVa` (task.cpp) and orphans
     the stub page on remap.

### 5.1 INV-PMM-1 — free-page accounting is window-scoped (FIXED #639)

- **Invariant:** `free_pages_ == |{p in [window_base_page_,
  window_end_page_) : bitmap clear}|` at every production instant (#648).
- **Scope (production only, #648):** the derivation and maintenance rules
  below are production statements. In-suite the #197 post-snapshot overlay
  (via `PMM::post_snapshot_overlay_apply()`, re-applied in snapshot
  restore for the #197 pool overlay) sets pool bits without decrementing
  the counter, a constant suite-owned offset (two pages observed)
  recorded in the watermark delta-2 note at
  `mem_pressure_watermark_baseline` (`test_mem_handover.cpp`) — not
  restated here.
- **Derivation:** by one in-window census at the end of `init()` /
  `init_err()` — never by span arithmetic. The census is the last
  statement that may look at the bitmap, ordered after kernel/reserved
  marking, pool placement, and the span-end 16-page reserve (the reserve
  is in-window only when the span fits inside the window end, e.g. the
  x86 `-m64M` fallback — a census before it would over-count by ≤16).
- **Maintenance:** solely by paired `bitmap_set → --free_pages_` /
  `bitmap_clear → ++free_pages_` on the same index. Every mutator site is
  inside the window; `free_page()` / `free_page_err()` reject
  out-of-window input before any counter, bitmap, or tracker mutation
  (fail-closed, tracker-neutral).
- **Bitmap bits outside the window are undefined:** a clear bit there does
  not mean free. `is_allocated()` callers must combine it with
  `is_managed_page()` before interpreting (all current callers query
  allocated, hence window, pages).
- **Consumer note:** `free_memory()` is the R-MEM waterline input
  (INV-6) — drainable window bytes. `total_memory()` is the bitmap span,
  which may include non-HHDM RAM and off-x86 holes below the RAM base.
  `total − free` is therefore NOT used RAM: off-x86 it overstates "used"
  by the gap K (procfs `MemTotal` vs `MemFree` show the same split).
  The counter is published read-only through `free_pages_snapshot()`
  (relaxed atomic load, #654); `free_memory()` is its only byte
  projection. `free_pages_ref()` is the quiesced snapshot/restore seam
  and must never be used as a live reader (INV-654-1).
- **Admission-budget consumer (#649):** `Scheduler::memory_budget_pages_`
  is sized once at boot from `PMM::window_capacity_pages()` (=
  `window_end_page_ − window_base_page_`), never from
  `total_memory()`/the span. It is a capacity bound on drainable pages,
  not a free count; `PMM::alloc_*` remains the hard gate. Pairing
  invariant INV-BUD-1 (#659): every kernel-stack birth site
  (`create`/`create_user`/`clone`/`spawn_thread`/ELF finalize/fresh
  rebuild/proc-carve) holds exactly one outstanding
  `reserve_memory_pages(kstack_pages)` while `stack_phys_ != 0`; release
  sites are exactly `cleanup()` (all `cleanup()`-routed teardowns) and
  the ELF never-scheduled free path, plus per-birth alloc-fail
  releases. Only kernel-stack pages are budgeted.

### 5.2 INV-BUD-9/10/11 — credit identity, scope contract, observability (#659 fix2)

- **INV-BUD-9 (credit == reserve, by construction):** the teardown credit
  amount is a **function of the TCB**, not of a nominal constant:
  `TaskControlBlock::kstack_pages()` = `ceil((kernel_stack_top −
  kernel_stack) / PAGE_SIZE)` when the geometry is live, else
  `ceil(STACK_SIZE / PAGE_SIZE)`. `cleanup()` uses it for the unmap loop,
  the PMM free loop **and** the budget credit — one number, no second
  expression; the ELF never-scheduled free path uses the same function.
  (Prior defect: `cleanup()` credited nominal `STACK_SIZE` (16 pages)
  against a tier-sized reserve (4 pages, priority-1) under the harness
  HHDM fallback ⇒ +12 unrepaid pages per churn cycle, plus a silent
  12-page PMM over-free per teardown.)
- **INV-BUD-10 (scope contract: budget = kernel stacks only):** user-stack
  and page-table pages are outside the charge scope *and* outside the
  credit scope (net-zero by construction, not by omission — extension
  would need reserves at 5 user-alloc sites and credits at ~6 teardown
  sites with no 1:1 owner: group-shared roots, carried `FrameCap`s,
  retained golden pages, SDF reuse). Proof obligations: (1) inflation
  requires a credit — with all 8 credit sites paired, user/table frames
  *cannot* raise `remaining`; (2) unaccounted on both sides ⇒ identically
  zero effect on the counter (an accuracy gap — the budget
  under-counts live consumers — never an inflation source; pre-existing
  #328/INV-BUD-8 contract); (3) out of scope for a v0.6.1 S2 fix given
  the regression surface; (4) enforceable via INV-BUD-11, not asserted.
- **INV-BUD-11 (observability):** in CONFIG_DEBUG,
  `remaining_memory_budget() > PMM::window_capacity_pages()` is a
  reportable invariant breach (one-shot WARN in `release_memory_pages`),
  never silently accepted and never clamped (a clamp would mask the very
  pairing defect the tripwire exists to measure).

## 6. Snapshot / Restore Isolation Contract

**Semantics:** every kernel test runs from a clean rewindable baseline;
`snapshot_create()`/`snapshot_restore()` capture/restore a flat buffer covering
PMM bitmaps, MemPool data+meta, scheduler state, the ready-queue POD, task
fields, kstack contents, and BufferPool state.

Restore order (correct, from the HHDM UAF fix):
```
1. HHDM PD restore   (only when pdpt[0]==0x5000 boot PD; free split PT pages
                       into the live bitmap FIRST)
2. PMM bitmap + owner bitmap + free counter rewind
3. PtPoolSnapshot restore
4. scheduler state: tasks/id_table/misc + restore_task_fields (deep-copy TCBs)
5. rebuild_all_tasks + rebuild_ready_queue (heals all RQ desyncs)
6. re-identify current task by RSP ownership
7. BufferPool::restore_state (entries + pool_count + pool_pages_)
8. ResourceTracker::restore(baseline)
9. kernel-stack restore (skip the current task's stack)
```

Constraints:
- `map_page` kernel-space guard: test-mode modifications of kernel VAs
  (`pml4_idx >= PML4_USER_COUNT`) set `hhdm_modified_` so the PD restore runs.
- `restore_task_fields` matches TCBs by proven identity
  (`magic + id + generation`), never by position; a no-write validation pass
  precedes every copy and `context` is copied only after proof (fail-closed
  `[SNAP-MATCH]` dump otherwise) — see `specs/scheduler.md`
  INV-RESTORE-MATCH-1. `TaskFields` does carry `kernel_stack`/
  `kernel_stack_top` and the full `context`, so restores are identity-mapped,
  not positional (#718).

### 6.1 Freeze & handover (M4, #563)

- After end-of-composition `PMM::freeze_pools()`, the PMM free pool is
  closed: all 14 alloc entry points deny under `CONFIG_STATIC_POOLS_ONLY`
  (typed errors on the `_err` paths, ASSERT + 0 on the uint64 paths),
  page-table pool fast path included — so post-freeze VM growth and task
  creation fail closed with a typed error, never a panic.
- Handed-over runs stay marked allocated in the bitmap with the handover
  bit set (see `PMM::handover_owns`); `PMM::free_page` refuses them so a
  stale free can never resurrect a mem-mgr frame (double-ownership guard).
- Freeze state + handover table live OUTSIDE the snapshot buffer: the
  suite baseline is captured post-boot (handover bits already set), so
  every restore returns to the handed-over state — never to a free pool.
  `freeze_pools()` is idempotent; tests never trigger a freeze.
- `boot_handover()` is all-or-nothing (INV-F10-1): a capacity pre-check
  (one Untyped + one CSlot per run, against the
  `CONFIG_CAP_MAX_UNTYPED` headroom and the root-CSpace free slots)
  refuses with `MEM_HANDOVER_ERR_BOUNDS` before anything mints, and any
  mid-loop failure unwinds every install in reverse — the registry is
  either fully installed or empty, so a retry can never double-mint a
  region. `transfer_all_to()` carries the same destination-capacity
  pre-check before its phase-2 moves (M5 seam).
- Compose-time demand check (`sdf_check_bounds`, INV-MK-2): every SDF
  row's declared demand (caps, CSlots, kernel objects, Untyped quota,
  death watches) is checked against its `RowBounds` before the first
  mint; violations refuse with a typed `SdfError` and install nothing.
- Per-row TCB object budget: `object_budget_` (0 = row default
  `CONFIG_MAX_PER_TASK_OBJECTS`; ceiling
  `CONFIG_MAX_PER_TASK_OBJECTS_INFRA` = 256 for the future
  mem-mgr/supervisor rows, 32 elsewhere) bounds both the attach refusal
  and the detach walk through `effective_object_budget()`, so a task
  owning N objects always has a walk of >= N.
- `HandoverStatus::runs_capped` reports the PMM reservoir-tail evictions
  at freeze (`PMM::handover_dropped_runs()`).

## 7. Memory-Protection Requirements (0.4.x, OPEN)

| Req | Semantics | Status |
|---|---|---|
| REQ-MP-01 | kernel↔user complete isolation (text/data/stack) | present |
| REQ-MP-02 | kernel-task↔kernel-task private kernel-half page tables | present (MP-1, `memory_kernel_isolation`) |
| REQ-MP-03 | user-task↔user-task isolation | present (deep-copy fork) |
| REQ-MP-04 | kernel→user access via direct map | present |
| REQ-MP-05 | user→data only via syscalls; SMAP/SMEP recommended-not-mandatory | present + HW-enforced (MP-4, x86_64: CR4.SMEP + CR4.SMAP; aarch64 PAN/PXN deferred) |
| REQ-MP-06 | per-task canary-protected segments (MMU + software sentinels) | partial (guard pages only) |

Acceptance (REQ-MP-06): "Overwriting a segment-boundary software canary is
detected at the next syscall/context-switch and causes a controlled panic."

## 7.1 Private kernel-half page tables (v0.4.0 MP-1 addendum)

Since MP-1 every task — kernel AND user — owns a private PML4 (`page_table_`)
whose kernel half (entries `>= PML4_KERNEL_START`, i.e. 256..511 on x86_64) is
copied **by value** from the boot kernel PML4 via `VMM::clone_kernel_pml4()`:

- **Kernel text/data/bss** map (higher-half kernel region): inherited by value.
- **HHDM direct map** (phys↔virt, all of RAM): inherited by value; kernel code
  that touches arbitrary user frames keeps working in every task context.
- **HHDM continuation (issue #651):** driver MMIO (PCI BARs) is mapped as
  `HHDM_OFFSET + phys` in 4 KiB pages (`virtio_map_mmio`/`ahci`); a
  MEMORY_64 BAR at/above 512 GiB therefore lands in the next HHDM PML4
  slot (257 on x86_64), created post-`VMM::init` (which zeroes it,
  `vmm.cpp:111-118`); presence is firmware-dependent and is not a boot
  invariant; when present, the slot's tables are PMM-tracked pool pages.
- **Shared kslot window** (`CONFIG_KSTACK_WINDOW_BASE`, PML4 index 498 >=
  `PML4_KERNEL_START`): the window's PDPT/PD/PT pages are wired once into the
  boot kernel PML4 at `init_kstack_window()`; every private clone inherits the
  PD/PT entries **by value**, so the window tables are shared by reference.
  Per-task private kstack page tables are NOT allocated.  Stack isolation is
  enforced by the guard page below each slot and by the MP-6 hook.
- **User half** (entries 0..255): zeroed in every kernel task's PML4; user
  tasks populate it via ELF load / `create_user()` / fork deep copy.  A
  kernel task's user half is empty at clone but may hold transiently
  allocated USER-owned tables (e.g. test/scratch mappings); unmap of the
  last leaf in such a table releases it (issue #789 empty-table reclaim),
  except inside a preallocated `preallocate_user_window` spine.

Consequences (authoritative discriminator change):
- `page_table_ != 0` no longer identifies a user task — use `is_user_`.
- `syscall_is_user_task()`, OOM-victim selection, exception/signal delivery and
  VFS IPC authorization all key on `is_user_`.
- `switch_to_task` publishes `scheduler_load_cr3_from = next.page_table_` for
  every task, so every context switch reloads CR3 in the same ISR-epilogue
  path; the CR3-clear paths (`clear_switch_globals`, deferred-switch CLR,
  `scheduler_validate_pending_switch_gen`) zero it unconditionally.
- Teardown: `cleanup()` frees the PML4 page unconditionally (MP-7.3); the
  kslot-window tables are boot-shared and NOT freed individually; kernel-task
  user halves are empty so only the PML4 page is reclaimed.

### 7.1.1 Kernel-half region classification (MP-1.1 layout spec)

Which kernel-VA regions are per-task-private vs. shared-readonly vs. shared,
and how teardown treats each.  All values x86_64; other arches analogous.

| Region | PML4 idx | Entries | Class | Copied/created per task? | Freed at teardown? |
|---|---|---|---|---|---|
| Kernel text/data/bss (kernel map base, ~`0xFFFF8000...`) | 256..497 | PD/PT pages | **shared-readonly (text), shared (data/bss)** | copied **by value** (pointer-shared PD/PT) | **No** — boot-owned, refcounted by `PMM::is_user_page` false → skipped |
| HHDM direct map (`HHDM_OFFSET` + phys) | within kernel half | leaf/PD entries | **shared** (all tasks see all of RAM) | copied **by value** | **No** — boot-owned |
| HHDM continuation (phys >= 512 GiB, PML4 idx 257 on x86_64) | 257 | PDPT/PD/PT | **shared** (exists only when firmware placed a 64-bit BAR there — not a boot invariant, #651) | inherited by value from the live kernel PML4 | **No** — boot-owned when present |
| kslot window (`CONFIG_KSTACK_WINDOW_BASE`, PML4 idx 498) | 498 | PDPT/PD/PT | **shared by reference** (window tables wired once at `init_kstack_window()`) | PD/PT entries inherited **by value**; no per-task tables | **No** — window tables boot-shared; per-slot guard pages remain |
| Deadline-monitor / misc kernel mappings | kernel half | — | shared | by value | No |
| User half (0xFFFF800000000000 below, PML4 idx 0..255) | 0..255 | — | **per-task-private** | zeroed for kernel tasks; ELF/deep-copy populated for user tasks | **Yes** — via `free_user_pages()` at teardown (user pages only) and empty-table reclaim on unmap (#789); preallocated windows exempt; acknowledged cross-CPU shootdown gate when cross-CPU user roots live (#791, INV-TLB-ACK) |
| Per-task kernel stack VA | inside kslot window | PT | private slot (guard page below) | slot allocated in shared window | slot/guard reclaimed by kslot allocator |

Classification rules (authoritative):
1. **Per-task-private:** only the user half (0..255) and the per-slot stack
   guard region.  Kernel tasks own an *empty* user half at clone; any
   transient USER-owned tables allocated there (scratch/debug mappings) are
   private and released on unmap when emptied (#789) or at teardown —
   exactly one PML4 page plus any live user-half tables are private.
2. **Shared-readonly / shared:** every kernel-half entry (256..511) is copied
   **by value** from the boot kernel PML4 by `clone_kernel_pml4()`.  The
   underlying PD/PT pages are boot-owned; `free_user_pages()` never touches
   them because `PMM::is_user_page()` is false for all kernel PD/PT/leaf
   pages, and #789 reclaim never touches them either (kernel root and
   kernel-owned tables are gated off).  No task ever allocates a private
   kernel-half table.  riscv64 exception: `clone_kernel_pml4()` deep-copies
   the L0[0] identity/MMIO subtree into USER-owned private tables
   (`vmm_clone.cpp:76,105`); those copies pass the USER-owned guard and an
   emptied L0[0] table may be reclaimed, while their U=0 copied kernel
   leaves keep the tables non-empty while present.
3. **CR3 contract (MP-1.3):** because every task's `page_table_` is non-zero
   (a private PML4), `switch_to_task` always publishes
   `scheduler_load_cr3_from = next.page_table_`, and the ISR epilogue loads it
   for kernel AND user tasks alike.  The static `scheduler_kernel_cr3`
   fallback in `isr_stubs.asm` is hit only when no CR3 was published (a
   cleared/consumed switch), never for a normal kernel-task dispatch.
   Preserving HHDM + kernel text in every private table (rule 2) is what keeps
   kernel code running after the switch.
4. **Teardown (MP-1.4):** `cleanup()` → `VMM::free_user_pages(page_table_)`
   walks only user entries and frees only `PMM::is_user_page` pages (empty for
   a kernel task), then `PMM::free_page(page_table_)` reclaims the single
   private PML4 page.  The kslot window, HHDM and kernel text/data/bss pages
   are boot-shared and intentionally NOT freed individually.  Earlier, on a
   live address space, unmap of the last leaf in a user-half table releases
   the emptied table (issue #789, INV-RECLAIM-1) unless it is cap-owned
   (VSpaceMap-linked) or inside a preallocated window.

### 7.1.2 aarch64 TTBR0/TTBR1 split (issue #524)

x86_64 switches the whole root with one CR3, so rule 3 above exposes a
task's private kernel-half windows (e.g. `CONFIG_KERNEL_PRIV_DATA_BASE`,
L0[320]) automatically.  aarch64 splits the space: TTBR0 carries the user
half, TTBR1 the kernel half, and `TCR_EL1.A1 == 0` selects TTBR0's ASID
(0 for kernel/harness tasks).  Kernel-half VAs therefore translate via
TTBR1 **regardless of task**, so a private kernel-half window is
unreachable unless TTBR1 follows the task root too.

Authoritative rules:
1. Every applied context switch programs **both** TTBRs from the published
   root (`scheduler_load_cr3_from`): TTBR0 verbatim, TTBR1 ASID-stripped
   (`& 0x0000FFFFFFFFFFFF`), inside one `dsb sy; tlbi vmalle1; dsb sy`
   window with the shared `isb` as the pairing point (`vectors.S`
   `irq_context_switch_common`). No TTBR1 write may ever occur outside a
   TLBI window; the full `vmalle1` is the isolation barrier (global
   `nG=0` leaves must never alias across tasks).
2. `arch::switch_address_space(root)` is the only API that changes both
   halves (exec path, before freeing the old root — a stale TTBR1 over a
   freed root is a use-after-free). Temporary peer user-half switches
   keep the current kernel half and must NOT use it (grep-enforced).
3. riscv64 needs no twin: a single `satp` already selects both halves.
   Note: `CONFIG_KERNEL_PRIV_DATA_BASE` (`0xFFFFA00000000000`) is not a
   canonical Sv39 VA, so the private window is unreachable on riscv64 for
   an address-encoding reason — permanent arch limitation, no code owed.
4. No targeted-TLBI or ASID-tagged optimization without making
   private-window leaves `nG=1` first (tracked separately; the full flush
   stays until then).
