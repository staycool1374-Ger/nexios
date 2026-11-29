# PLAN-639: PMM free_pages_ window-scoped (INV-PMM-1)

Source: planner subagent 2026-11-29 (ses_ddb618a4affejEoS9RK6dIeg6t).

## AFFECTED FILES
- `src/kernel/memory/pmm.cpp` — init/init_err accounting derivation (census instead of span-wide decrements), window containment in free_page/free_page_err, new private census helper + public diagnostic recount, CONFIG_DEBUG boot census row.
- `src/kernel/memory/pmm.hpp` — declare count_free_pages_in_window() (private) + recount_free_pages_in_window() (public diagnostic); doc contracts for free_pages_, free_memory(), total_memory(), free_page(), free_page_err(), is_allocated(), is_managed_page().
- `docs/specs/memory.md` — new §5.1 INV-PMM-1, amendment to §4 PMM bullet, consumer note (waterline / MemTotal vs MemFree / total-free != used).
- `src/kernel/vfs/procfs.cpp` — comment-only at proc_get_root() (843-845): MemTotal is bitmap span, MemFree is window. No format/behaviour change.
- Not touched: src/kernel/test/**, arch test files, other specs, kernel.cpp (Scheduler::init_memory_budget stays span-based — follow-up issue).

## INVARIANTS
- INV-PMM-1 (new): free_pages_ == |{p in [window_base_page_, window_end_page_) : bitmap clear}| at every instant. Derived once in init()/init_err() by in-window census (never span arithmetic), maintained by paired bitmap_set => --free_pages_ / bitmap_clear => ++free_pages_ on same index.
- INV-PMM-2 (pairing): every counter mutation inside window. Sites: alloc_from_window_locked (267/280/303), alloc_colored_locked (367), alloc_page_table (1010), alloc_page_table_err (1441), freeze_pools handover (641), reserve_range (1121, clamped), free_page (1049), free_page_err (1470). Init sites (122/153/159/187 + twins) replaced by census.
- INV-PMM-3 (ordering): census is last bitmap-looking statement in init() — after kernel/reserved marking, pool placement, span-end 16-page reserve. On total_pages_ <= window_end_page_ (x86 -m64M fallback) the 16-page reserve is inside window, so census-before would over-count by <=16.
- Window geometry frozen: compute_window_pages() unchanged; window_end_page_ <= total_pages_ by clamp.
- Concurrency: all work inside existing IrqSpinLockGuard pmm_lock_ windows; no new locks, no widened section, no switch, no alloc, no ISR work. free_pages_ stays lock-protected plain uint64_t. recount helper lock-free/read-only O(window) diagnostic only (IRQ-masked/test context).
- ResourceTracker: no new type; free_page reject before track_pmm_free => rejects tracker-neutral.
- Snapshot INV-4: test_isolate captures/restores free_pages_ref() + bitmaps — unchanged.
- Waterline INV-6: service_pending() keeps reading free_memory(); input becomes truthful.

## STEPS
1. pmm.hpp private: declare static uint64_t count_free_pages_in_window(); (O(window) census; caller holds pmm_lock_ or IRQ-masked; no alloc, no internal lock).
2. pmm.hpp public: declare static uint64_t recount_free_pages_in_window() noexcept; (INV-PMM-1 oracle, diagnostic/test hook, lock-free, O(window), not WCET-budgeted).
3. pmm.cpp new functions near pool_used_pages() (~1568): count loop idx in [window_base_page_, window_end_page_) bitmap_test clear => ++count; recount forwards (same body, no lock).
4. pmm.cpp init() (118-216): (a) free_pages_ = total_pages_ (122) -> free_pages_ = 0 + INV-PMM-1 comment; (b) delete three --free_pages_ at 153/159/187 (keep bitmap_set/owner_set_kernel); (c) after span-end 16-page reserve (ends 190), before rebuild_free_list() (193): free_pages_ = count_free_pages_in_window(); + ASSERT(<= window size) + #if CONFIG_DEBUG Logger::info("[PMM] span=%lu window=[%lu,%lu) window_free=%lu out=%lu", ...) with local debug-only span-clear census; (d) free_head_==UINT64_MAX error path unchanged.
5. pmm.cpp free_page() (1034-1075): guard 1037 from index>=total_pages_||index<window_base_ to index<window_base_||index>=window_end_; keep return; extend comment (out-of-window bits meaningless, clearing inflates undrainable counter).
6. pmm.cpp free_page_err() (1458-1474): same guard change at 1461, return PMM_ERR_INVALID before counter/tracker.
7. pmm.cpp init_err() (1197-1261): mirror step 4 (free_pages_=0 at 1201, delete 1229/1235/1255, census+ASSERT after 16-page reserve before OK return); no free-list, no debug row.
8. pmm.hpp contracts: free_pages_ (window-clear only), free_memory() (drainable window bytes; not ratio partner of total_memory()), total_memory() (bitmap span incl non-HHDM/off-x86 holes; never free denominator), is_allocated()/is_managed_page() (bitmap defined on window only), free_page/err (window-contained only).
9. docs/specs/memory.md: insert §5.1 INV-PMM-1 (equation; one census at init; ordering incl 16-page reserve; pairing; free_page containment; outside-window bits undefined; consumer note waterline/MemTotal/MemFree/total-free!=used off-x86 by gap K); amend §4 PMM bullet -> §5.1.
10. procfs.cpp 843-845 comment-only: span/window split + pointer to §5.1. No output change.
11. Post-edit greps (report in log): free_pages_ sites only declaration/init census/pairs/OOM read/ref; PMM::free_page callers all window-allocated (kernel.cpp:1389, riscv 1370, VMM/task teardown).

## TEST STRATEGY
- Measurement leg first: build x86_64 debug with steps 1-2+4c only, run mem_handover, read [PMM] row from debugcon; expect out == reported-drained (28212 local / 28674 station). Match => proceed; mismatch => HALT.
- New tests QE-owned (dev writes none): pmm_free_counter_window_census, pmm_free_page_out_of_window_rejected, mem_handover oracle extend (drained == recount before drain; kDrainCap=40000 covers 32768 window), off-x86 census legs (aa64/rv64 window base 0x40000/0x80000).
- Existing: x86_64 debug mem_handover, memory_pmm, memory_page_tables, vmm_path, memory_mempool, core_memory; x86_64 release core_memory (+mem_handover if registered); aa64 debug mem_handover/memory_pmm/arch_aarch64; rv64 debug mem_handover/memory_pmm/arch_riscv64; 3-arch build+link; optional x86_64 debug all with 1 stall retry.
- test-history.txt one row per run; graphify update after change.

## SAFETY
- S1 census-before-mutation (<=16 over-count) — fixed position + ASSERT + debug row; docs ordering.
- S1 missed decrement removal — enumerated lines + grep audit + oracle.
- S1 tightened free_page bound stranding — caller audit (all window allocs; 16 guard never freed); census row detector; HALT not re-count on drift.
- S2 waterline arms (baseline shrinks; latch may fire in draining tests; reason assertions may flip) — gate classes cover; QE expectation updates, never kernel suppression.
- S2 free_memory drops off-x86 (aa64 ~1.3GiB->~75MiB) — gate arch classes; contract forbids absolute interpretation.
- S2 init_memory_budget stays span-based (over-permissive off-x86, fail-closed by PMM+rollback) — out of scope; file follow-up.
- S3 window_base flooring — DEBUG-only ASSERT(page-aligned); no geometry change.
- S3 debug census O(span) boot-only debug (rv64 557k pages) — keep #if CONFIG_DEBUG.
- S3 g_waterline_baseline==0 conflation — unchanged, documented.

## OPEN
- Non-blocking owner decision: follow-up for Scheduler::init_memory_budget to window pages, or accept span-based as fail-closed-by-PMM.
- Retrieval: graphify PMM cluster USED; shortest_path init->service_pending USED (no direct edge; free_memory only); e820/mem_regions USED; vault 639/638 0-hit gaps; attribution-575 USED; LEARNINGS/CODING_STYLE USED.
