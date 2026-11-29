# PLAN-638: MemPool::reserve unlink fix (INV-R2)

Source: planner subagent 2026-11-29 (ses_ddb6178a3ffesu4a4npplN3NG7).

## AFFECTED FILES
- `src/kernel/memory/mempool.cpp` — replace index-scan body of `MemPool::reserve` (:439-456) with pop-from-chain loop via `pop_block_locked` + `set_block_pinned`; retarget inline comment to INV-R2/#638. No other function changes (`pop_block_locked` :174-187, `push_block_locked` :189-203, `free` :121-150, `free_err` :416-437, `init` :57-93, `capture_pool_meta`/`restore_pool_meta` :232-288 stay byte-identical).
- `src/kernel/memory/mempool.hpp` — `reserve()` Doxygen (:168-169): INV-R2 contract (each reserved block removed from free list, not merely un-flagged), ordering guarantee (free-list order, not index order — unspecified), pinned set and free-list set disjoint by construction.
- `docs/specs/memory.md` — §4 MemPool Contract (:102-113): add INV-R1/INV-R2 as named testable invariants with #638 anchors.
- No test file, no test_isolate.cpp, no PoolMeta layout, no build/tooling touched.

## INVARIANTS & CONCURRENCY
- Retrieval: graphify query "PMM free_pages window span waterline" USED (324 nodes, PMM hits); graphify MemPool free-list path USED per planner (TU-private members, no aliasing manipulators outside init/pop/push/restore); vault "638 MemPool reserve" 0-hit gap (no prior coverage; repo spec is authoritative).
- INV-R1 (unchanged): chain from first_free == { freed && !pinned }, acyclic, free_count exact, first_free==SIZE_MAX iff free_count==0. Probed by pop_block_locked ENSUREs (:178-179).
- INV-R2 (fix contract): every removal from allocatable set (alloc/reserve) via pop_block_locked, every insertion via push_block_locked. Bitmap-only mutation confined to init() and restore_pool_meta() rebuild. pinned && freed never observable outside mempool_lock_; pinned => not chain-member.
- Concurrency: mempool_lock_ (file-static SpinLock, mempool.cpp:31) via IrqSpinLockGuard — IRQ-off leaf, never under scheduler_lock_/pmm_lock_, no switch, no nested lock. Post-fix window = exactly count O(1) pops.
- No Logger/dmesg/latch/ResourceTracker inside reserve(); OOM path silent + tracker-neutral.
- Atomicity: pre-check count > free_count -> OOM before mutation; success cannot short-fall (each pop decrements free_count). Only non-atomic exit is ENSURE panic (fail-stop acceptable).
- Snapshot/restore unchanged: restore_pool_data (byte rewind) before restore_pool_meta (pinned restore + chain rebuild skipping pinned, recount). Fix removes only producer of freed&&pinned, rebuild stays exact. No PoolMeta/state_bytes change.

## STEPS
1. mempool.cpp reserve(): keep IrqSpinLockGuard, pool_idx guard, count>free_count OOM pre-check verbatim. Delete reserved accumulator + index scan. Replace with bounded loop of count iterations: pop_block_locked(pool_idx) -> set_block_pinned(block_idx). Return OK unconditionally. Counter `taken`, var `block_idx`.
2. reserve() comment: INV-R2/#638 paragraph (removal not flag edit; pop unlinks head, clears freed, decrements free_count, validates INV-R1; pinned+chain disjoint; first_free/next written only by pop/push/restore). Note: NOT track_mempool_alloc-counted (reservation != allocation; zero snapshot delta). Note: index order = free-list order, unspecified.
3. reserve() Doxygen/@return: OK = exactly count pinned+removed; OOM = no mutation; pre-existing INV-R1 violation surfaces as ENSURE panic in pop (fail-stop).
4. mempool.hpp reserve() doc: INV-R2 contract (removed from free list, not returned by alloc/alloc_err nor reachable by later pop; pinned/free-list disjoint; only sanctioned path pinning an initially-free block; pin_block requires !freed).
5. docs/specs/memory.md §4: add INV-R1 [IMPLEMENTED] + INV-R2 [FIXED #638] bullets. No other spec changes.
6. No changes to pop/push/free/free_err/init/capture/restore/PoolMeta; no new reserved_count field; no new initialized guard (uninitialised pool: free_count==0 => OOM for count>0, OK for count==0 — keep identical).
7. Out-of-scope S3 follow-up (no code): restore_pool_meta :255 assigns block_count then :267 tests p.block_count > meta.block_count (dead branch). File separately.

## TEST STRATEGY (QE owns testbed; dev runs existing classes)
1. memory_static_pools on pools1 builddir (repro leg) — must go green.
2. memory_static_pools default debug (state-gated leg).
3. mem_handover (reserve class 0 fully -> OOM + MEMPOOL_EMPTY latch).
4. memory_mempool, memory_isolation, memory_kernel_isolation, memory_resource_exhaustion, core_memory neighbours.
5. all x86_64 debug aggregate baseline.
6. release legs only if in TF_RELEASE subset, else record "not in subset".
- Cross-arch: mempool arch-neutral single TU; build+link x86_64/aarch64/riscv64; run arch_aarch64/arch_riscv64 for registry sanity. No arch-conditional code.
- Gates: make check-style Errors 0; debug ISO sanity; graphify update after edit.
- Repro/doc gate: paste pools1 configure+run commands with pre-fix panic vs post-fix green.

## SIL3/SAFETY
- S1 pre-fix double-alloc vector closed by chain-single-source + ENSURE fail-stop.
- S2 index-order change (lowest-freed -> free-list order): declared unspecified, zero production callers (grep), asserts depend only on deltas. State on issue for QE.
- S2 silent-drift-to-panic conversion: intended fail-stop, documented.
- S2 snapshot drift avoided: no PoolMeta change.
- S2 IRQ-off window: head-pop O(count), cheaper than pre-fix scan.
- S3 tracker: no track call in reserve; verify zero delta.
- S3 logging: none inside lock.
