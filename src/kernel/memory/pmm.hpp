#pragma once

/*
 * NexIOS RTOS — Development Roadmap / Kernel Core
 * Copyright (C) 2026 Arnold Hasshold
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

/// @file pmm.hpp
/// @brief Physical Memory Manager — bitmap-based page allocator with owner
/// tracking.

#include <types.hpp>
#include <constants.hpp>
#include <kernel/memory/pmm_errors.hpp>
#include <kernel/memory/cache_color.hpp>
#include <kernel/task/task_fwd.hpp>
#include <kernel/sync/irq_spinlock_guard.hpp>

namespace kernel::test {
struct PtPoolSnapshot;
}



namespace kernel {

/// @brief Physical memory manager using a bitmap to track free 4 KiB pages.
/// @note All physical page allocation and deallocation goes through PMM.
///       Tracks USER vs KERNEL page ownership for safety in free_user_pages.
class PMM {
  public:
    /// @brief Initialize the physical memory manager with a bitmap.
    /// @param mem_size Total physical memory size in bytes.
    /// @param kernel_start Start of kernel image in physical memory.
    /// @param kernel_end End of kernel image in physical memory.
    /// @param window_base Physical base of the allocatable RAM window
    /// (min usable-region base; 0 on x86_64).  Must be covered by the
    /// architecture's MMU higher-half mapping.
    static void init(uint64_t mem_size, uint64_t kernel_start,
                     uint64_t kernel_end, uint64_t window_base = 0);
    /// @brief Initialize with error code.
    /// @param mem_size Total physical memory size in bytes.
    /// @param kernel_start Start of kernel image in physical memory.
    /// @param kernel_end End of kernel image in physical memory.
    /// @param window_base Physical base of the allocatable RAM window.
    /// @return PmmError code.
    [[nodiscard]] static errors::PmmError init_err(uint64_t mem_size, uint64_t kernel_start,
                                     uint64_t kernel_end,
                                     uint64_t window_base = 0);

    /// @brief Mark the PMM as fully initialized (post-boot).
    /// After this call, alloc_page() checks CONFIG_STATIC_POOLS_ONLY
    /// and panics/returns 0 if a dynamic allocation is attempted.
    /// Deprecated alias of freeze_pools() (M4 moved the freeze point to
    /// the end of composition; kept one milestone for out-of-tree users).
    static void mark_init_done();

    /// @brief Freeze kernel pools at end of composition (M4, #563).
    /// Idempotent; refuses a second invocation's state change. Takes
    /// pmm_lock_ internally; never nests with mempool/CNode locks.
    /// Under CONFIG_STATIC_POOLS_ONLY every post-freeze PMM entry point
    /// denies with typed PMM_ERR_FROZEN_DENY on the `_err` paths (ASSERT +
    /// 0 on the uint64_t paths); the reserved page-table pool is drawable
    /// only pre-freeze (F21, #573); handover accounting is live in all
    /// builds. Every leg refuses BEFORE pmm_lock_ and before any
    /// counter/tracker/bitmap write (INV-F21-1/2); within a twin pair the
    /// argument validation precedes the freeze deny, so invalid input
    /// never latches (INV-F21-6). alloc_page_table's single deny covers
    /// both the pool fast path and the alloc_page() fallback (INV-F21-3).
    static void freeze_pools() noexcept;
    /// @brief True once freeze_pools() has run.
    static bool is_frozen() noexcept;
    /// @brief Pages handed over to the mem-mgr Untyped set (0 pre-freeze).
    static uint64_t handover_pages() noexcept;
    /// @brief Handover bytes (pages × PAGE_SIZE), for meminfo/shell rows.
    static uint64_t handover_bytes() noexcept;
    /// @brief Free-but-kernel-retained pages at freeze (reserve + surplus).
    static uint64_t handover_retained_pages() noexcept;
    /// @brief Handover run count (capped at CONFIG_MEM_HANDOVER_MAX_RUNS).
    static uint32_t handover_run_count() noexcept;
    /// @brief Physical address of handover run @p idx (0 if out of range).
    static uint64_t handover_run_phys(uint32_t idx) noexcept;
    /// @brief Page count of handover run @p idx (0 if out of range).
    static uint64_t handover_run_pages(uint32_t idx) noexcept;
    /// @brief Reservoir-tail evictions at freeze (F10, #563): runs the
    ///        top-N table kept and then displaced. Wires into
    ///        HandoverStatus::runs_capped.
    static uint32_t handover_dropped_runs() noexcept;

    /// @brief Allocates a single 4 KiB page (KERNEL ownership).
    static uint64_t alloc_page();
    /// @brief Allocates a single 4 KiB page (KERNEL ownership) with error code.
    /// @param[out] out_phys_addr Physical address of allocated page.
    /// @return PmmError code.
    [[nodiscard]] static errors::PmmError alloc_page_err(uint64_t &out_phys_addr);

    /// @brief Allocates a contiguous block of pages (KERNEL ownership).
    static uint64_t alloc_contiguous(size_t count);
    /// @brief Allocates a contiguous block of pages (KERNEL ownership) with
    /// error code.
    /// @param count Number of contiguous pages to allocate.
    /// @param[out] out_phys_addr Physical address of first page.
    /// @return PmmError code.
    [[nodiscard]] static errors::PmmError alloc_contiguous_err(size_t count,
                                                 uint64_t &out_phys_addr);

    /// @brief Allocates a single 4 KiB page (USER ownership).
    static uint64_t alloc_user_page();
    /// @brief Allocates a single 4 KiB page (USER ownership) with error code.
    /// @param[out] out_phys_addr Physical address of allocated page.
    /// @return PmmError code.
    [[nodiscard]] static errors::PmmError alloc_user_page_err(uint64_t &out_phys_addr);

    /// @brief Allocates contiguous pages (USER ownership).
    static uint64_t alloc_user_contiguous(size_t count);
    /// @brief Allocates contiguous pages (USER ownership) with error code.
    /// @param count Number of contiguous pages to allocate.
    /// @param[out] out_phys_addr Physical address of first page.
    /// @return PmmError code.
    [[nodiscard]] static errors::PmmError alloc_user_contiguous_err(size_t count,
                                                      uint64_t &out_phys_addr);

    /// @brief Allocates a single 4 KiB page for page tables (KERNEL
    /// ownership, from reserved low-memory pool). Post-freeze: denies
    /// under CONFIG_STATIC_POOLS_ONLY (PMM_ERR_FROZEN_DENY); pool fast
    /// path and fallback alike. The typed FROZEN_DENY (vs the generic OOM
    /// on the other _err twins) is deliberate, pending M5 typed denial.
    static uint64_t alloc_page_table();
    /// @brief Allocates a single 4 KiB page for page tables with error code.
    /// @param[out] out_phys_addr Physical address of allocated page table page.
    /// @return PmmError code (post-freeze: PMM_ERR_FROZEN_DENY under
    /// CONFIG_STATIC_POOLS_ONLY).
    [[nodiscard]] static errors::PmmError alloc_page_table_err(uint64_t &out_phys_addr);

    /// @brief Page color of a physical address (issue #62; delegates
    ///        to the cache_color contract — pure, lock-free, any ctx).
    /// @param phys_addr Byte physical address.
    /// @return Color in [0, cache::NUM_COLORS).
    static uint64_t color_of(uint64_t phys_addr) noexcept {
        return cache::color_of(phys_addr);
    }
    /// @brief Allocates a single 4 KiB page of the requested color
    ///        (KERNEL ownership; issue #62).  Single-page only:
    ///        colored-contiguous is over-constrained (same color AND
    ///        contiguous is rarely satisfiable) — multi-page callers
    ///        keep using alloc_contiguous.  Creation/test-time path
    ///        (color-strided scan + free-list rebuild, not RT-budgeted).
    /// @param color Color in [0, cache::NUM_COLORS); out-of-range
    ///        returns 0.
    /// @return Physical address, or 0 on failure/OOM.
    static uint64_t alloc_page_colored(uint64_t color);
    /// @brief Colored KERNEL alloc with error code.
    /// @param color Requested color.
    /// @param[out] out_phys_addr Physical address of allocated page.
    /// @return PmmError code.
    [[nodiscard]] static errors::PmmError alloc_page_colored_err(uint64_t color,
                                                   uint64_t &out_phys_addr);
    /// @brief Allocates a single 4 KiB page of the requested color
    ///        (USER ownership; issue #62).  Same contract as the
    ///        KERNEL variant above.
    /// @param color Color in [0, cache::NUM_COLORS).
    /// @return Physical address, or 0 on failure/OOM.
    static uint64_t alloc_user_page_colored(uint64_t color);
    /// @brief Colored USER alloc with error code.
    /// @param color Requested color.
    /// @param[out] out_phys_addr Physical address of allocated page.
    /// @return PmmError code.
    [[nodiscard]] static errors::PmmError alloc_user_page_colored_err(
        uint64_t color, uint64_t &out_phys_addr);
    /// @brief Reset per-color allocation cursors (test hook, issue
    ///        #62).  Cursors affect placement only, never correctness;
    ///        tests call this at entry for deterministic colors.
    static void reset_color_cursor() noexcept;

    /// @brief Frees a page regardless of ownership.
    /// Window-contained (INV-PMM-1, issue #639): pages outside
    /// [window_base_page_, window_end_page_) are a no-op (fail-closed, no
    /// counter or bitmap change) — outside-window bitmap bits carry no
    /// meaning and clearing one would inflate an undrainable counter.
    static void free_page(uint64_t phys_addr);
    /// @brief Frees a page with error code.
    /// Window-contained (INV-PMM-1, issue #639): out-of-window input
    /// returns PMM_ERR_INVALID with no counter, bitmap, or tracker change.
    /// @param phys_addr Physical address to free.
    /// @return PmmError code.
    [[nodiscard]] static errors::PmmError free_page_err(uint64_t phys_addr);

    /// @brief Marks a physical page range [start_phys, end_phys) as allocated
    ///        KERNEL-owned (boot-time data: GRUB's Multiboot2 info must never
    ///        be handed to an allocator).  Call right after init() before any
    ///        allocation.  No-op on pages outside the allocatable window or
    ///        already marked.
    /// @param start_phys Inclusive first physical address.
    /// @param end_phys   Exclusive end physical address.
    static void reserve_range(uint64_t start_phys, uint64_t end_phys);

    /// @brief Returns true if a physical page is currently allocated.
    /// Bitmap state is defined on the window only (INV-PMM-1, issue #639):
    /// interpret together with is_managed_page() — a clear bit outside
    /// the window does not mean free.
    /// @param phys_addr Physical address to check.
    /// @return true if the allocation bit is set.
    static bool is_allocated(uint64_t phys_addr);

    /// @brief Returns true if the page was allocated as USER ownership.
    static bool is_user_page(uint64_t phys_addr);
    /// @brief Returns true if the page lies in the managed allocatable
    /// window (issue #47 step-b1): device MMIO below the RAM base is
    /// NOT managed even when numerically below total_memory (virt
    /// places RAM at 0x40000000, devices near 0x0a000000).
    /// @param phys_addr Physical address to check.
    /// @return true when allocatable-window owned (RAM, user or kernel).
    static bool is_managed_page(uint64_t phys_addr);
    /// @brief Returns true if the page was allocated as USER ownership with
    /// error code.
    /// @param phys_addr Physical address to check.
    /// @param[out] out_is_user Output: true if user page.
    /// @return PmmError code.
    [[nodiscard]] static errors::PmmError is_user_page_err(uint64_t phys_addr,
                                             bool &out_is_user);

    /// @brief Relaxed snapshot of the free-page counter (issue #654).
    /// The only sanctioned lock-free read of the counter; safe from any
    /// context incl. ISR/panic. No lock, no allocation, no arch code.
    /// The value is one the counter actually held (8-byte aligned load),
    /// so worst case is one tick of waterline latency or earliness —
    /// never a torn value.
    static uint64_t free_pages_snapshot() noexcept {
        return __atomic_load_n(&free_pages_, __ATOMIC_RELAXED);
    }

    /// @brief Return the amount of free physical memory in bytes.
    /// Drainable window bytes only (INV-PMM-1, issue #639): the R-MEM
    /// waterline input. Not a ratio partner of total_memory() — see §5.1.
    /// Reads the counter through `free_pages_snapshot()` (issue #654) —
    /// this function is the single byte projection of the page counter;
    /// do not multiply the snapshot at a second site.
    static uint64_t free_memory() noexcept {
        return free_pages_snapshot() * arch::PAGE_SIZE;
    }
    /// @brief Return the total physical memory size in bytes.
    /// Bitmap span bytes — may include non-HHDM RAM and off-x86 holes
    /// below the RAM base. Never the free denominator (see §5.1).
    static uint64_t total_memory() noexcept {
        return total_pages_ * arch::PAGE_SIZE;
    }

    /// @brief Allocatable-window geometry in absolute page indices.
    struct WindowPages {
        uint64_t base_page; ///< First allocatable page index.
        uint64_t end_page;  ///< One past the last allocatable page index.
    };

    /// @brief Compute the allocatable window for a memory layout (pure).
    ///
    /// The window is the first HHDM_WINDOW_SIZE bytes of RAM starting at
    /// window_base, clamped to the bitmap span (mem_size).  base_page ==
    /// end_page encodes an empty window (window_base beyond the span).
    /// @param mem_size    Total span covered by the bitmap in bytes.
    /// @param window_base Physical base of usable RAM.
    /// @return Window page range [base_page, end_page).
    static constexpr WindowPages
    compute_window_pages(uint64_t mem_size, uint64_t window_base) {
        uint64_t total = mem_size / PAGE_SIZE;
        uint64_t base = window_base / PAGE_SIZE;
        uint64_t end = base + arch::HHDM_WINDOW_SIZE / PAGE_SIZE;
        if (end > total) {
            end = total;
        }
        if (base > end) {
            base = end;
        }
        return WindowPages{base, end};
    }

    /// @brief First allocatable physical page index (diagnostic/test only).
    static uint64_t window_base_page() noexcept {
        return window_base_page_;
    }
    /// @brief One past the last allocatable physical page index
    /// (diagnostic/test only).
    static uint64_t window_end_page() noexcept {
        return window_end_page_;
    }

    /// @brief Allocatable-window capacity in pages (INV-PMM-1).
    /// Boot-init + diagnostic consumer; O(1), read-only; valid only
    /// after init() froze the geometry; returns 0 for an empty window
    /// (fail-closed, underflow-safe).
    static uint64_t window_capacity_pages() noexcept {
        return window_end_page_ > window_base_page_
                   ? window_end_page_ - window_base_page_
                   : 0;
    }

    /// @brief OOM handler type — called when allocation fails.
    /// Should try to free memory.
    /// @return true if memory may have been freed (caller should retry).
    using OOMHandler = bool (*)();
    /// @brief Install an OOM handler that the allocator calls when pages are
    /// exhausted.
    /// @param h Function pointer; return true if memory may have been freed.
    static void set_oom_handler(OOMHandler h) {
        oom_handler_ = h;
    }
    /// @brief Get the currently installed OOM handler.
    /// @return Function pointer, or nullptr if none.
    static OOMHandler get_oom_handler() {
        return oom_handler_;
    }

    /// @name Test-isolation helpers
    /// @brief Expose internal bitmaps for snapshot/restore.
    /// @return Pointer to the allocation bitmap.
    static uint8_t *bitmap_ptr() {
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        return reinterpret_cast<uint8_t *>(bitmap_);
    }
    /// @brief Return pointer to the owner-tracking bitmap.
    static uint8_t *owner_bitmap_ptr() {
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        return reinterpret_cast<uint8_t *>(owner_bitmap_);
    }
    /// @brief Return size of each bitmap in bytes.
    static uint64_t bitmap_bytes() {
        return bitmap_size_;
    }
    /// @brief Return mutable reference to the free-page counter (for
    /// snapshot/restore). Test-isolation seam only (`snapshot_create` /
    /// `snapshot_restore`). Callers must be quiesced at a snapshot
    /// boundary; never call it from a concurrent or ISR context — that
    /// would reopen §11.6 on this index.
    static uint64_t &free_pages_ref() {
        return free_pages_;
    }
    /// @brief Capture page-table pool state into a snapshot struct.
    static void capture_pool_snapshot(
        kernel::test::PtPoolSnapshot &out);

    /// @brief Issue #704 (P3): validate that
    ///        [first_phys, first_phys + pages*PAGE) is a kernel-window frame
    ///        range the boundary may keep alive: page-aligned, pages in
    ///        1..64, wholly inside [window_base_page_, window_end_page_),
    ///        not handover-owned, not intersecting the page-table pool.
    ///        LOCK-FREE by contract: it reads only its arguments and
    ///        boot-immutable state (constinit window/pool bounds and
    ///        handover_owns(), which is written once at boot).  Never panics
    ///        for caller input.
    /// @return PMM_ERR_OK or PMM_ERR_INVALID / PMM_ERR_FROZEN_DENY.
    static errors::PmmError
    quarantine_frames_validate(uint64_t first_phys, size_t pages) noexcept;
    /// @brief Issue #704 (P3): keep a live task's physical stack frames.
    ///        Idempotent; clears any USER owner bit.  Takes pmm_lock_ exactly
    ///        once and never calls the public validator while holding it.
    /// @return Same codes as quarantine_frames_validate().
    static errors::PmmError quarantine_frames(uint64_t first_phys,
                                              size_t pages) noexcept;

    /// @brief Restore page-table pool state from a snapshot struct.
    static void restore_pool_snapshot(
        const kernel::test::PtPoolSnapshot &src);
    /// @brief Clear the post-snapshot pool overlay (issue #197: call once
    ///        in snapshot_create; a mid-restore pool recapture must NOT
    ///        clear it — allocations it records are still live).
    static void post_snapshot_overlay_clear() noexcept;
    /// @brief Re-apply post-snapshot pool allocations onto the main bitmap
    ///        (issue #197: call after restore_pool_snapshot, before the
    ///        freelist rebuild — pages allocated mid-class would otherwise
    ///        read untracked while still referenced by live page tables).
    static void post_snapshot_overlay_apply() noexcept;
    /// @brief Page-table pool base physical address (0 if pool not active).
    static uint64_t pool_start() noexcept {
        return page_table_pool_start_;
    }
    /// @brief Page-table pool end physical address.
    static uint64_t pool_end() noexcept {
        return page_table_pool_end_;
    }
    /// @brief Number of allocated pages in the page-table pool.
    /// @note Diagnostic/introspection only — O(pool_size_pages).  Must NOT
    ///       be called from any WCET-budgeted hot path.
    static uint64_t pool_used_pages() noexcept;
    /// @brief INV-PMM-1 oracle (issue #639): recount of clear bitmap bits
    /// inside [window_base_page_, window_end_page_).
    /// @note Diagnostic/test hook only — O(window), lock-free read-only
    /// scan of the allocation bitmap. Call only with pmm_lock_ held or
    /// IRQ-masked/quiesced (never on any allocation or reclaim path);
    /// not WCET-budgeted.
    static uint64_t recount_free_pages_in_window() noexcept;
    /// @brief Total capacity of the page-table pool in pages.
    /// @note Diagnostic/introspection only — O(1).
    static uint64_t pool_total_pages() noexcept;
    /// @brief Page-table pool generation (incremented on each snapshot capture).
    static uint64_t pool_generation() noexcept { return pool_generation_; }
    /// @brief Bump the pool generation.
    static void pool_bump_generation() noexcept { ++pool_generation_; }
    /// @brief Pool reference count (tasks using pool pages).
    static uint64_t pool_refcount() noexcept { return pool_refcount_; }
    /// @brief Increment pool reference count.
    static void pool_ref_inc() noexcept { ++pool_refcount_; }
    /// @brief Decrement pool reference count.
    static void pool_ref_dec() noexcept { --pool_refcount_; }
    /// @brief True if the pool is mapped in the kernel PML4.
    static bool pool_is_mapped() noexcept { return pool_mapped_; }
    /// @brief Mark the page-table pool as tainted (HW error detected).
    static void pool_set_tainted() noexcept {
        pool_tainted_ = true;
    }
    /// @brief Mark the page-table pool as poisoned (buffer overflow / UAF).
    static void pool_set_poisoned() noexcept {
        pool_poisoned_ = true;
    }
    /// @brief True if the pool has been touched by a HW error.
    static bool pool_is_tainted() noexcept {
        return pool_tainted_;
    }
    /// @brief True if the pool has been corrupted by a buffer overflow / UAF.
    static bool pool_is_poisoned() noexcept {
        return pool_poisoned_;
    }

    /// @brief Rebuild the general + pool free lists from the current bitmap.
    ///        Called after PMM bitmap + pool snapshot restore to re-sync
    ///        freelist heads (free_head_, pool_free_head_) with the restored
    ///        bitmap state.  Without this, alloc_page()/alloc_page_table()
    ///        follow stale freelist entries and return already-allocated pages.
    static void rebuild_free_list() noexcept;

  private:
    static constexpr uint64_t PAGE_SIZE = CONFIG_PAGE_SIZE;

    static constinit uint64_t total_pages_;
    /// @brief Window-clear page count only (INV-PMM-1, issue #639):
    /// |{p in [window_base_page_, window_end_page_) : bitmap clear}|.
    /// Derived once by census in init()/init_err(); maintained solely by
    /// paired bitmap_set => -- / bitmap_clear => ++ on the same index.
    /// Access discipline (INV-654-1, issue #654): plain RMW only under
    /// `IrqSpinLockGuard(pmm_lock_)`; all off-lock reads via
    /// `free_pages_snapshot()`; §11.6 disposition is atomic readers +
    /// lock-serialized writer domain. Full atomic-object conversion is
    /// the SMP-enablement prerequisite, tracked as a follow-up.
    static constinit uint64_t free_pages_;
    static constinit uint64_t bitmap_;
    static constinit uint64_t bitmap_size_;
    static constinit uint64_t owner_bitmap_;
    static constinit uint64_t page_table_pool_start_;
    static constinit uint64_t page_table_pool_end_;
    static constinit bool pool_tainted_;
    static constinit bool pool_poisoned_;
    static constinit bool pool_mapped_;
    static constinit uint64_t pool_generation_;
    static constinit uint64_t pool_refcount_;
    static constinit OOMHandler oom_handler_;

    /// @brief Free-list array (one entry per page, next-index or sentinel).
    static constinit uint64_t free_list_;
    /// @brief Head of the general free list.
    static constinit uint64_t free_head_;
    /// @brief Head of the page-table-pool free list.
    static constinit uint64_t pool_free_head_;

    /// @brief First allocatable page index (absolute; 0 on x86_64).
    static constinit uint64_t window_base_page_;
    /// @brief One past the last allocatable page index (absolute).
    static constinit uint64_t window_end_page_;

    /// @brief Per-color allocation cursors (page indices, issue #62).
    ///        cursor[c] is the next index to probe for color c;
    ///        placement-only state, reset by reset_color_cursor().
    static constinit uint64_t
        color_cursor_[cache::NUM_COLORS];

    /// @brief Mark a page as allocated in the bitmap.
    /// @param index Page index.
    static void bitmap_set(size_t index);
    /// @brief Mark a page as free in the bitmap.
    /// @param index Page index.
    static void bitmap_clear(size_t index);
    /// @brief Test whether a page is allocated.
    /// @param index Page index.
    /// @return true if the page is allocated.
    static bool bitmap_test(size_t index);

    /// @brief Issue #704 (P3) shared core of the quarantine entry points.
    ///        Lock-free by contract: it reads only its arguments and the
    ///        constinit bounds.  The apply=true branch MUTATES the bitmaps
    ///        and therefore REQUIRES pmm_lock_ held by its caller; it never
    ///        takes the lock itself and never calls a public entry point.
    static errors::PmmError quarantine_core(uint64_t first_phys, size_t pages,
                                            bool apply) noexcept;

    /// @brief O(window) bitmap census of clear bits in the allocatable
    /// window (INV-PMM-1, issue #639).
    /// Caller holds pmm_lock_ or runs IRQ-masked; no allocation, no lock
    /// taken internally.
    /// @return Count of clear bits in [window_base_page_,
    /// window_end_page_).
    static uint64_t count_free_pages_in_window();

    /// @brief Mark a page as USER-owned in the owner bitmap.
    /// @param index Page index.
    static void owner_set_user(size_t index);
    /// @brief Mark a page as KERNEL-owned in the owner bitmap.
    /// @param index Page index.
    static void owner_set_kernel(size_t index);
    /// @brief Test whether a page is USER-owned.
    /// @param index Page index.
    /// @return true if USER-owned (false = KERNEL-owned).
    static bool owner_test(size_t index);

    /// @brief Allocate contiguous USER pages from the bitmap (linear scan).
    /// @param count Number of consecutive pages.
    /// @return Physical address of first page, or 0 on failure.
    static uint64_t try_alloc_user(size_t count);
    /// @brief Allocate contiguous KERNEL pages from the bitmap (linear scan).
    /// @param count Number of consecutive pages.
    /// @return Physical address of first page, or 0 on failure.
    static uint64_t try_alloc_kernel(size_t count);
    /// @brief Allocate one KERNEL page of @p color (color-strided
    ///        bitmap scan, issue #62).  Caller holds pmm_lock_.
    /// @param color Color in [0, cache::NUM_COLORS).
    /// @return Physical address of first page, or 0 on failure.
    static uint64_t try_alloc_colored_kernel(uint64_t color);
    /// @brief Allocate one USER page of @p color (issue #62).
    ///        Caller holds pmm_lock_.
    /// @param color Color in [0, cache::NUM_COLORS).
    /// @return Physical address of first page, or 0 on failure.
    static uint64_t try_alloc_colored_user(uint64_t color);

    /// @brief Shared single/contiguous window allocator (issue #254 H8:
    ///        try_alloc_kernel/try_alloc_user differed only in the owner
    ///        bit).  Caller holds pmm_lock_.  WCET: intentional flat scan,
    ///        branch-free ownership via template (zero-cost if constexpr).
    /// @param count Number of contiguous pages.
    /// @return Physical address of first page, or 0 on failure.
    template <bool kUserOwned>
    static uint64_t alloc_from_window_locked(size_t count);
    /// @brief Shared single-page colored allocator (issue #254 H8: the
    ///        KERNEL/USER variants differed only in the owner bit).
    ///        Caller holds pmm_lock_.  Creation/test-time path (not
    ///        RT-budgeted).
    /// @param color Color in [0, cache::NUM_COLORS).
    /// @return Physical address of first page, or 0 on failure.
    template <bool kUserOwned>
    static uint64_t alloc_colored_locked(uint64_t color);
    /// @brief OOM-handler outcome (issue #254 H8: the 12× unlock/call/
    ///        relock epilogues shared one shape).  handler_ran records
    ///        that a handler was installed — callers re-read the current
    ///        task exactly then; retry is the handler verdict.
    struct OomOutcome {
        bool handler_ran;
        bool retry;
    };
    /// @brief Run the installed OOM handler with @p lock released and
    ///        re-acquire for retry (issue #254 H8).  Preserves the exact
    ///        unlock → handler → relock order; never blocks (handler runs
    ///        unlocked, same as before).
    static OomOutcome run_oom_handler_locked(sync::IrqSpinLockGuard &lock);
    /// @brief Attribute an allocation to the current task (issue #254 H8:
    ///        the magic-check + budget/accounting stanza was duplicated 6×).
    ///        No-op for null/foreign TCBs.
    static void attribute_alloc_to_current(TaskControlBlock *cur,
                                           size_t count);
    /// @brief Per-task budget check (issue #254 H5: the over-budget
    ///        conjunction was triplicated).  Cheap-pointer-first order
    ///        preserved; count<=1 keeps the legacy >= comparison exactly.
    static bool is_over_budget(TaskControlBlock *cur, size_t count);
    /// @brief Free-list head validity (issue #254 H5: the window-range
    ///        conjunction was triplicated across both free lists).
    static bool is_free_head_valid(uint64_t head);
    /// @brief Page-table pool configured (static range; issue #254 H5).
    static bool is_table_pool_configured();
    /// @brief Page-table pool range configured (issue #254 H5: De Morgan
    ///        dual of the early-out form above, for local copies).
    static bool is_table_pool_range_configured(uint64_t start, uint64_t end);
};

} // namespace kernel
