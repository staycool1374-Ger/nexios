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

#include <kernel/memory/pmm.hpp>
#include <kernel/memory/pmm_path.hpp>
#include <kernel/log/dmesg.hpp>
#include <kernel/memory/mem_pressure.hpp>
#include <kernel/test/test_isolate.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/test/resource_tracker.hpp>
#include <kernel/sync/irq_spinlock_guard.hpp>
#include <constants.hpp>
#include <utils.hpp>
#include <assert.hpp>
#include <logger.hpp>
#include <kernel/memory/pmm_errors.hpp>

namespace kernel {
#if defined(CONFIG_DEBUG)
uint64_t g_test_skip_pmm_step = 0;
#endif

static sync::SpinLock pmm_lock_{};

// Issue #575: single funnel for all budget denies (11 call sites route
// through is_over_budget). Kept TU-static next to note_frozen_deny so
// the two emit helpers stay adjacent. Budget-gated: with
// CONFIG_MEMORY_BUDGET=0 every caller is compiled out (is_over_budget
// takes the (void)-cast #else arm), so the definition is gated too.
// (Convicted by the #659 plan step-12 opt-out leg; pre-existing.)
#if CONFIG_MEMORY_BUDGET
static void note_budget_deny() noexcept {
    mem_pressure::latch(mem_pressure::MemPressureReason::BUDGET_DENY);
}
#endif

// M4 (#563): post-freeze denial diagnostic. Emits one dmesg row per
// denial (fixed ring, bounded) + the one-shot pressure latch. Called
// BEFORE the ASSERT so release builds (ASSERT compiled out) keep the
// identical fail-closed return with the same evidence. Only referenced
// from CONFIG_STATIC_POOLS_ONLY deny legs (compiled out otherwise).
#if CONFIG_STATIC_POOLS_ONLY
static void note_frozen_deny() noexcept {
    // Issue #575: the PMM+2 row is budgeted 1-per-64 sustained denials;
    // the deny itself stays unconditional and fail-closed below.
    if (mem_pressure::latch_notable(
            mem_pressure::MemPressureReason::PMM_FROZEN_DENY)) {
        log::dmesg_push_sev(log::ErrorSubsystem::PMM,
                            log::kDmesgBase_PMM + 2, log::LogSeverity::ERROR,
                            "PMM: post-freeze allocation denied", 0);
    }
}
#endif

constinit uint64_t PMM::total_pages_ = 0;
constinit uint64_t PMM::free_pages_ = 0;
constinit uint64_t PMM::bitmap_ = 0;
constinit uint64_t PMM::bitmap_size_ = 0;
constinit uint64_t PMM::owner_bitmap_ = 0;
constinit uint64_t PMM::page_table_pool_start_ = 0;
constinit uint64_t PMM::page_table_pool_end_ = 0;
constinit bool PMM::pool_tainted_ = false;
constinit bool PMM::pool_poisoned_ = false;
constinit bool PMM::pool_mapped_ = true;
constinit uint64_t PMM::pool_generation_ = 0;
constinit uint64_t PMM::pool_refcount_ = 0;
constinit PMM::OOMHandler PMM::oom_handler_ = nullptr;
constinit uint64_t PMM::free_list_ = 0;
constinit uint64_t PMM::free_head_ = UINT64_MAX;
constinit uint64_t PMM::pool_free_head_ = UINT64_MAX;
constinit uint64_t PMM::window_base_page_ = 0;
constinit uint64_t PMM::window_end_page_ = 0;
// Issue #197: post-snapshot pool overlay — one bit per pool page, set on
// pool alloc, cleared on pool free, zeroed at snapshot_create.  The PMM
// bitmap rewind restores once-per-class snapshot bits, which would untrack
// pool pages allocated mid-class while live page tables still reference
// them (present-but-untracked PDEs → get_table prunes live mappings).
// Re-applied onto the main bitmap after every pool restore.
static uint8_t s_post_snap_overlay_[(CONFIG_PAGE_TABLE_POOL_SIZE + 7) / 8] = {
    0};
constinit uint64_t PMM::color_cursor_[cache::NUM_COLORS] = {};

// M4 (#563): the freeze flag is meaningful in all builds — under
// CONFIG_STATIC_POOLS_ONLY it gates the post-freeze denies; always, it
// gates handover accounting (handover_pages/run table below).
static bool g_pmm_frozen = false;

// M4 handover run table (fixed capacity, no allocation): maximal free
// runs claimed at freeze(), ascending by address. free_page() refuses
// frames inside these runs so a handed-over frame can never be
// re-allocated as PMM memory (double-ownership guard).
static uint64_t g_handover_phys[CONFIG_MEM_HANDOVER_MAX_RUNS] = {};
static uint64_t g_handover_pages[CONFIG_MEM_HANDOVER_MAX_RUNS] = {};
static uint32_t g_handover_runs = 0;
static uint64_t g_handover_pages_total = 0;
static uint64_t g_handover_retained_total = 0;
// F10 (#563): reservoir-tail evictions — runs dropped from the top-N table
// because the table was already full. A smaller candidate that never enters
// the reservoir is kernel-retained, not dropped: only an eviction discards
// a run the table had already kept.
static uint32_t g_handover_dropped = 0;

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
/// @brief Initialise the PMM bitmap and mark kernel/reserved pages as
/// allocated.
/// @param mem_size    Total physical memory in bytes.
/// @param kernel_start Physical address of kernel image start.
/// @param kernel_end   Physical address of kernel image end.
/// @param window_base  Physical base of the allocatable RAM window (min
///                     usable-region base; 0 on x86_64).
void PMM::init(uint64_t mem_size, uint64_t kernel_start, uint64_t kernel_end,
               uint64_t window_base) {
    sync::IrqSpinLockGuard lock(pmm_lock_);
    total_pages_ = mem_size / PAGE_SIZE;
    // INV-PMM-1 (issue #639): window-scoped accounting — derived by the
    // in-window census below, never by span arithmetic.
    free_pages_ = 0;

    WindowPages win = compute_window_pages(mem_size, window_base);
    window_base_page_ = win.base_page;
    window_end_page_ = win.end_page;

    bitmap_size_ = align_up<uint64_t>(total_pages_ / 8, 8_KiB);
    uint64_t free_list_bytes = align_up<uint64_t>(total_pages_ * sizeof(uint64_t), 8_KiB);
    uint64_t bitmap_phys = align_up<uint64_t>(kernel_end, 8_KiB);
    uint64_t owner_bitmap_phys = bitmap_phys + bitmap_size_;
    uint64_t free_list_phys = owner_bitmap_phys + bitmap_size_;
    bitmap_ = arch::HHDM_OFFSET + bitmap_phys;
    owner_bitmap_ = arch::HHDM_OFFSET + owner_bitmap_phys;
    free_list_ = arch::HHDM_OFFSET + free_list_phys;

    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *bitmap = reinterpret_cast<uint8_t *>(bitmap_);
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *owner = reinterpret_cast<uint8_t *>(owner_bitmap_);
    for (uint64_t i = 0; i < bitmap_size_; ++i) {
        bitmap[i] = 0;
        owner[i] = 0;
    }

    uint64_t kernel_start_page = kernel_start / PAGE_SIZE;
    uint64_t reserved_end = free_list_phys + free_list_bytes;
    uint64_t reserved_end_page = (reserved_end + PAGE_SIZE - 1) / PAGE_SIZE;

    for (uint64_t i = 0; i < kernel_start_page; ++i) {
        bitmap_set(i);
        owner_set_kernel(i);
    }

    for (uint64_t i = kernel_start_page; i < reserved_end_page; ++i) {
        bitmap_set(i);
        owner_set_kernel(i);
    }

    // Place the page-table pool at the end of the allocatable window
    // (128 MiB of linear-mapped RAM) so general allocations (try_alloc_kernel
    // scanning from the window base) naturally find free pages before the
    // pool.  Only alloc_page_table uses the pool range.  PtPoolSnapshot
    // protects the pool bitmap from PMM restore.
    uint64_t window_pages = window_end_page_ - window_base_page_;
    uint64_t pool_size_pages = CONFIG_PAGE_TABLE_POOL_SIZE;
    if (window_pages > pool_size_pages + 16) {
        uint64_t pool_start_page = window_base_page_ + window_pages -
                                   pool_size_pages - 16;
        // pool_start_page + pool_size_pages <= window_end_page_ holds by
        // construction (16-page guard above).
        if (pool_start_page > reserved_end_page) {
            page_table_pool_start_ = pool_start_page * PAGE_SIZE;
            page_table_pool_end_ =
                (pool_start_page + pool_size_pages) * PAGE_SIZE;
        }
    }

    // Reserve the last 16 pages.
    if (total_pages_ > 16) {
        for (uint64_t i = total_pages_ - 1; i >= total_pages_ - 16; --i) {
            if (!bitmap_test(i)) {
                bitmap_set(i);
                owner_set_kernel(i);
            }
        }
    }

    // INV-PMM-1 (issue #639): single in-window census — the last statement
    // that may look at the bitmap in init(). Ordered after kernel/reserved
    // marking, pool placement, and the span-end 16-page reserve above (the
    // reserve is in-window only when the span fits inside the window end,
    // e.g. the x86 -m64M fallback; a census before it would over-count).
    free_pages_ = count_free_pages_in_window();
    ENSURE(free_pages_ <= window_end_page_ - window_base_page_);
#if defined(CONFIG_DEBUG)
    {
        uint64_t span_free = 0;
        for (uint64_t idx = 0; idx < total_pages_; ++idx) {
            if (!bitmap_test(idx)) {
                ++span_free;
            }
        }
        kernel::Logger::info(
            "[PMM] span=%lu window=[%lu,%lu) window_free=%lu out=%lu",
            total_pages_, window_base_page_, window_end_page_, free_pages_,
            span_free - free_pages_);
    }
#endif

    // Build the O(1) free list (pages within the allocatable window only).
    rebuild_free_list();

    if (free_head_ == UINT64_MAX) {
        kernel::Logger::error(
            "[PMM] allocatable window [%lu, %lu) has no free pages",
            window_base_page_, window_end_page_);
        // Issue #234: PMM exhaustion enters the ring.
        kernel::log::dmesg_push_sev(kernel::log::ErrorSubsystem::PMM,
                                    kernel::log::kDmesgBase_PMM + 1,
                                    kernel::log::LogSeverity::ERROR,
                                    "PMM window exhausted", window_base_page_);
    }

    // Register the default OOM handler based on CONFIG_OOM_POLICY.
#if CONFIG_OOM_POLICY == 1 && !CONFIG_OOM_HOOK
    if (!oom_handler_) {
        oom_handler_ = []() -> bool {
            kernel::Logger::fatal("OOM: no free pages (%lu remaining)",
                                  free_pages_);
            return false;
        };
    }
#endif
}

void PMM::rebuild_free_list() noexcept {
    free_head_ = UINT64_MAX;
    // Issue #325-B0: the pool head must reset too — the hpp contract
    // (§rebuild_free_list) promises both heads re-synced from the bitmap.
    // Without this, prepends accumulate stale entries across rebuilds and
    // the pool list can cycle, serving already-allocated pages forever
    // (proven: 100k takes from a 32k-page window in the #325-B OOM drain).
    pool_free_head_ = UINT64_MAX;
    auto *fl = reinterpret_cast<uint64_t *>(free_list_);
    uint64_t pool_start = page_table_pool_start_ / PAGE_SIZE;
    uint64_t pool_end = page_table_pool_end_ / PAGE_SIZE;
    for (uint64_t idx = window_base_page_; idx < window_end_page_; ++idx) {
        if (bitmap_test(idx))
            continue;
        if (idx >= pool_start && idx < pool_end) {
            fl[idx] = pool_free_head_;
            pool_free_head_ = idx;
        } else {
            fl[idx] = free_head_;
            free_head_ = idx;
        }
    }
}

/// @brief O(1) free-list alloc for single pages, bitmap scan for
///        multi-page contiguous requests (list rebuilt afterward).
///        Shared kernel/user core (issue #254 H8): ownership is a
///        compile-time bit, so both wrappers stay branch-identical to
///        the old duplicated bodies.
/// @param count Number of contiguous pages.
/// @return Physical address or 0.
template <bool kUserOwned>
uint64_t PMM::alloc_from_window_locked(size_t count) {
    if (count == 0) {
        pmm_owner_step(PmmOwnerSteps::Reject);
        return 0;
    }
    pmm_owner_step(PmmOwnerSteps::Validate);
    if (count == 1) {
        // O(1) fast path: pop from free list (pages within the allocatable
        // window).
        if (is_free_head_valid(free_head_)) {
            uint64_t idx = free_head_;
            free_head_ = reinterpret_cast<uint64_t *>(free_list_)[idx];
            bitmap_set(idx);
            if constexpr (kUserOwned) {
                owner_set_user(idx);
            } else {
                owner_set_kernel(idx);
            }
            --free_pages_;
            pmm_owner_step(PmmOwnerSteps::OwnerStamp);
            return idx * PAGE_SIZE;
        }
        // Fallback: bitmap scan within the allocatable window for pages not
        // on the free list (e.g., freed via paths that didn't update it).
        for (uint64_t idx = window_base_page_; idx < window_end_page_;
             ++idx) {
            if (!bitmap_test(idx)) {
                bitmap_set(idx);
                if constexpr (kUserOwned) {
                    owner_set_user(idx);
                } else {
                    owner_set_kernel(idx);
                }
                --free_pages_;
                pmm_owner_step(PmmOwnerSteps::OwnerStamp);
                return idx * PAGE_SIZE;
            }
        }
        pmm_owner_step(PmmOwnerSteps::Reject);
        return 0;
    }
    for (uint64_t idx = window_base_page_;
         idx + count <= window_end_page_; ++idx) {
        bool ok = true;
        for (size_t j = 0; j < count; ++j) {
            if (bitmap_test(idx + j)) {
                ok = false;
                break;
            }
        }
        if (ok) {
            for (size_t j = 0; j < count; ++j) {
                bitmap_set(idx + j);
                if constexpr (kUserOwned) {
                    owner_set_user(idx + j);
                } else {
                    owner_set_kernel(idx + j);
                }
                --free_pages_;
            }
            rebuild_free_list();
            pmm_owner_step(PmmOwnerSteps::OwnerStamp);
            return idx * PAGE_SIZE;
        }
    }
    pmm_owner_step(PmmOwnerSteps::Reject);
    return 0;
}

/// @brief O(1) free-list KERNEL alloc for single pages, bitmap scan for
///        multi-page contiguous requests (list rebuilt afterward).
/// @param count Number of contiguous pages.
/// @return Physical address or 0.
uint64_t PMM::try_alloc_kernel(size_t count) {
    return alloc_from_window_locked<false>(count);
}

/// @brief O(1) free-list USER alloc for single pages, bitmap scan for
///        multi-page contiguous requests (list rebuilt afterward).
/// @param count Number of contiguous pages.
/// @return Physical address or 0.
uint64_t PMM::try_alloc_user(size_t count) {
    return alloc_from_window_locked<true>(count);
}

/// @brief First window index at/after @p from with page-index color
///        @p color (issue #62).  Page index i has color (i & MASK)
///        because COLOR_SHIFT == page shift (12).
static uint64_t first_congruent_from(uint64_t from, uint64_t color) {
    constexpr uint64_t k_num = kernel::cache::NUM_COLORS;
    uint64_t start = from;
    uint64_t rem = start % k_num;
    start += (color + k_num - rem) % k_num;
    return start;
}

/// @brief Allocate one page of @p color (issue #62).  Shared
///        kernel/user core (issue #254 H8): ownership is a compile-time
///        bit.  Color-strided bitmap scan from the per-color cursor
///        (wraps once); bitmap/owner/counter accounting mirrors
///        alloc_from_window_locked, then rebuild_free_list() re-syncs the
///        free list the scan bypassed.  Caller holds pmm_lock_.
template <bool kUserOwned>
uint64_t PMM::alloc_colored_locked(uint64_t color) {
    constexpr uint64_t k_num = cache::NUM_COLORS;
    if (color >= k_num) {
        pmm_owner_step(PmmOwnerSteps::Reject);
        return 0;
    }
    pmm_owner_step(PmmOwnerSteps::Validate);
    uint64_t cur = color_cursor_[color];
    if (cur < window_base_page_ || cur >= window_end_page_)
        cur = window_base_page_;
    uint64_t start0 = first_congruent_from(cur, color);
    for (int pass = 0; pass < 2; ++pass) {
        uint64_t start =
            (pass == 0) ? start0
                        : first_congruent_from(window_base_page_, color);
        uint64_t limit = (pass == 0) ? window_end_page_ : start0;
        for (uint64_t idx = start; idx < limit; idx += k_num) {
            if (!bitmap_test(idx)) {
                bitmap_set(idx);
                if constexpr (kUserOwned) {
                    owner_set_user(idx);
                } else {
                    owner_set_kernel(idx);
                }
                --free_pages_;
                color_cursor_[color] = idx + k_num;
                rebuild_free_list();
                pmm_owner_step(PmmOwnerSteps::OwnerStamp);
                return idx * PAGE_SIZE;
            }
        }
        cur = window_base_page_;
    }
    pmm_owner_step(PmmOwnerSteps::Reject);
    return 0;
}

/// @brief Allocate one page of @p color with KERNEL ownership
///        (issue #62).  Color-strided bitmap scan from the per-color
///        cursor (wraps once); bitmap/owner/counter accounting mirrors
///        try_alloc_kernel, then rebuild_free_list() re-syncs the free
///        list the scan bypassed.  Caller holds pmm_lock_.
uint64_t PMM::try_alloc_colored_kernel(uint64_t color) {
    return alloc_colored_locked<false>(color);
}

/// @brief Allocate one page of @p color with USER ownership
///        (issue #62).  Same scan as the KERNEL variant above.
uint64_t PMM::try_alloc_colored_user(uint64_t color) {
    return alloc_colored_locked<true>(color);
}

PMM::OomOutcome PMM::run_oom_handler_locked(sync::IrqSpinLockGuard &lock) {
    if (!oom_handler_) {
        return {false, false};
    }
    lock.unlock();
    bool retry = oom_handler_();
    // Issue #575: latch OOM exhaustion while pmm_lock_ is still released
    // (INV-1: latch is lock-free, but keep it out of the locked window).
    // No handler installed (!oom_handler_ above) is not exhaustion.
    if (!retry) {
        kernel::mem_pressure::latch(
            kernel::mem_pressure::MemPressureReason::PMM_OOM);
    }
    lock.lock();
    return {true, retry};
}

void PMM::attribute_alloc_to_current(TaskControlBlock *cur,
                                       [[maybe_unused]] size_t count) {
    if (cur && cur->magic == TaskControlBlock::TCB_MAGIC) {
#if CONFIG_MEMORY_BUDGET
        // Issue #375: §11.6 all-or-nothing — the reap path reads these
        // from another CPU, so every RMW is atomic.
        __atomic_fetch_add(&cur->memory_used_pages_, count,
                           __ATOMIC_RELAXED);
#endif
        uint64_t ops =
            __atomic_load_n(&cur->mem_alloc_ops_, __ATOMIC_RELAXED);
        while (ops < UINT64_MAX) {
            if (__atomic_compare_exchange_n(&cur->mem_alloc_ops_, &ops,
                                            ops + 1, false,
                                            __ATOMIC_RELAXED,
                                            __ATOMIC_RELAXED))
                break;
        }
    }
}

bool PMM::is_over_budget(TaskControlBlock *cur, size_t count) {
#if CONFIG_MEMORY_BUDGET
    // Issue #20: per-task budget 0 == unlimited (no task sets a budget by
    // default).  Without the > 0 guard every task (used=0, budget=0) would
    // fail every alloc once the global default flipped ON.
    if (!cur || cur->magic != TaskControlBlock::TCB_MAGIC ||
        cur->memory_budget_pages_ == 0) {
        return false;
    }
    // Issue #375: atomic snapshot of the charged counter (advisory
    // pre-check; the charge itself re-validates — see charge_task_memory).
    uint64_t used =
        __atomic_load_n(&cur->memory_used_pages_, __ATOMIC_ACQUIRE);
    if (count <= 1) {
        bool over = used >= cur->memory_budget_pages_;
        if (over) {
            note_budget_deny();
        }
        return over;
    }
    bool over = used + count > cur->memory_budget_pages_;
    if (over) {
        note_budget_deny();
    }
    return over;
#else
    (void)cur;
    (void)count;
    return false;
#endif
}

bool PMM::is_free_head_valid(uint64_t head) {
    return head >= window_base_page_ && head < window_end_page_;
}

bool PMM::is_table_pool_configured() {
    return is_table_pool_range_configured(page_table_pool_start_,
                                          page_table_pool_end_);
}

bool PMM::is_table_pool_range_configured(uint64_t start, uint64_t end) {
    return start != 0 && end != 0;
}

void PMM::reset_color_cursor() noexcept {
    sync::IrqSpinLockGuard lock(pmm_lock_);
    for (uint64_t c = 0; c < cache::NUM_COLORS; ++c)
        color_cursor_[c] = window_base_page_;
}

/// @brief Allocate a single KERNEL page.  Invokes OOM handler on failure.
/// @return Physical address, or 0 (asserts on persistent OOM).
uint64_t PMM::alloc_page() {
#if CONFIG_STATIC_POOLS_ONLY
    if (g_pmm_frozen) {
        note_frozen_deny();
        ASSERT(errors::PmmError::PMM_ERR_FROZEN_DENY);
        return 0;
    }
#endif
    sync::IrqSpinLockGuard lock(pmm_lock_);
    // Issue #284: current-task attribution read is always on (one pointer
    // read; the budget check below stays gated). PMM frees are globally
    // unattributed by design — see spec §2.3.
    auto *cur = Scheduler::current_task();
#if CONFIG_MEMORY_BUDGET
    if (is_over_budget(cur, 1)) {
        return 0;
    }
#endif
    uint64_t result = try_alloc_kernel(1);
    if (result) {
        attribute_alloc_to_current(cur, 1);
        kernel::test::ResourceTracker::instance().track_pmm_alloc(1);
        return result;
    }
    // OOM handler: release lock, call handler, re-acquire for retry.
    OomOutcome oom = run_oom_handler_locked(lock);
    if (oom.handler_ran) {
        cur = Scheduler::current_task();
    }
    bool oom_retry = oom.retry;
    if (oom_retry) {
        result = try_alloc_kernel(1);
    }
    if (!result) {
        ASSERT(errors::PmmError::PMM_ERR_OOM);
    }
    if (result) {
        attribute_alloc_to_current(cur, 1);
        kernel::test::ResourceTracker::instance().track_pmm_alloc(1);
    }
    return result;
}

void PMM::mark_init_done() {
    freeze_pools();
}

/// @brief Freeze kernel pools at end of composition (M4, #563).
/// Single pass over the window: collects maximal free runs, keeps the
/// largest CONFIG_MEM_HANDOVER_MAX_RUNS (top-N by size, insertion into
/// the fixed table), sorts ascending, withholds the kernel reserve from
/// the low end, marks every handed run allocated in the bitmap (no
/// longer PMM-free) and records it. Surplus/small runs stay kernel-
/// retained (bitmap-free). Idempotent: a second call changes nothing.
void PMM::freeze_pools() noexcept {
    sync::IrqSpinLockGuard lock(pmm_lock_);
    if (g_pmm_frozen) {
        return;
    }
    g_pmm_frozen = true;
#if CONFIG_MEM_MGR_BOOTSTRAP
    // Handover discovery + marking (switch-gated): only a BOOTSTRAP build
    // transfers frames out of the PMM pool. With the switch off the walk
    // below is compiled out — the bitmap is untouched and every free page
    // stays PMM-handable (unconditional marking here would leak the pool
    // in default builds: marked-but-never-minted frames).
    // Collect maximal free runs (address order; bounded by window size,
    // O(pages) once at boot — never on a real-time path).
    struct Run {
        uint64_t phys;
        uint64_t pages;
    };
    // Top-N reservoir, descending by size (largest first); insertion
    // keeps it sorted so the smallest (tail) is the eviction candidate.
    Run top[CONFIG_MEM_HANDOVER_MAX_RUNS] = {};
    uint32_t top_count = 0;
    uint64_t run_start = 0;
    uint64_t run_pages = 0;
    const auto commit_run = [&](uint64_t start_page, uint64_t pages) {
        if (pages == 0) {
            return;
        }
        Run cand{start_page * PAGE_SIZE, pages};
        if (top_count < CONFIG_MEM_HANDOVER_MAX_RUNS) {
            top[top_count] = cand;
            ++top_count;
        } else if (pages <= top[top_count - 1].pages) {
            return; // smaller than everything kept — retained by kernel
        } else {
            // Evict the reservoir tail: the table had kept it, the
            // candidate displaces it. The evicted run is the dropped one
            // (diagnostic: handover_dropped_runs()).
            top[top_count - 1] = cand;
            __atomic_fetch_add(&g_handover_dropped, 1U, __ATOMIC_RELAXED);
        }
        // Insertion sort step (descending by pages; N <= 64, boot-only).
        for (uint32_t i = top_count; i > 1; --i) {
            if (top[i - 1].pages > top[i - 2].pages) {
                const Run tmp = top[i - 1];
                top[i - 1] = top[i - 2];
                top[i - 2] = tmp;
            } else {
                break;
            }
        }
    };
    // Seed the scan below the window so a run starting at the window
    // base is opened by the same transition logic (no special case).
    bool prev_free = false;
    for (uint64_t idx = window_base_page_; idx < window_end_page_; ++idx) {
        const bool free = !bitmap_test(idx);
        if (free && !prev_free) {
            run_start = idx;
            run_pages = 0;
        }
        if (free) {
            ++run_pages;
        }
        if (!free && prev_free) {
            commit_run(run_start, run_pages);
            run_pages = 0;
        }
        prev_free = free;
    }
    if (prev_free) {
        commit_run(run_start, run_pages);
    }
    // Sort ascending by address for the reserve carve + table order.
    for (uint32_t i = 0; i < top_count; ++i) {
        for (uint32_t j = i + 1; j < top_count; ++j) {
            if (top[j].phys < top[i].phys) {
                const Run tmp = top[i];
                top[i] = top[j];
                top[j] = tmp;
            }
        }
    }
    uint64_t reserve =
        static_cast<uint64_t>(CONFIG_MEM_HANDOVER_KERNEL_RESERVE_PAGES);
    for (uint32_t i = 0; i < top_count && g_handover_runs < CONFIG_MEM_HANDOVER_MAX_RUNS; ++i) {
        uint64_t phys = top[i].phys;
        uint64_t pages = top[i].pages;
        // Withhold the kernel reserve from the low end first.
        if (reserve > 0) {
            if (pages <= reserve) {
                reserve -= pages;
                continue; // whole run retained by the kernel
            }
            phys += reserve * PAGE_SIZE;
            pages -= reserve;
            reserve = 0;
        }
        // Mark handed-over: allocated in the bitmap (no longer PMM-free),
        // USER-owned (VMM user mappings ENSURE is_user_page; these frames
        // are destined for userspace grants via the Untyped derivation).
        for (uint64_t p = 0; p < pages; ++p) {
            bitmap_set((phys / PAGE_SIZE) + p);
            owner_set_user((phys / PAGE_SIZE) + p);
            --free_pages_;
        }
        g_handover_phys[g_handover_runs] = phys;
        g_handover_pages[g_handover_runs] = pages;
        ++g_handover_runs;
        g_handover_pages_total += pages;
    }
#endif // CONFIG_MEM_MGR_BOOTSTRAP
    // Retained = free-but-kernel-owned remainder (reserve carve + surplus
    // runs): still PMM-handable, never handed over.
    g_handover_retained_total = free_pages_;
}

bool PMM::is_frozen() noexcept {
    return __atomic_load_n(&g_pmm_frozen, __ATOMIC_RELAXED);
}

uint64_t PMM::handover_pages() noexcept {
    return __atomic_load_n(&g_handover_pages_total, __ATOMIC_RELAXED);
}

uint64_t PMM::handover_bytes() noexcept {
    return handover_pages() * PAGE_SIZE;
}

uint64_t PMM::handover_retained_pages() noexcept {
    return __atomic_load_n(&g_handover_retained_total, __ATOMIC_RELAXED);
}

uint32_t PMM::handover_run_count() noexcept {
    return __atomic_load_n(&g_handover_runs, __ATOMIC_RELAXED);
}

uint64_t PMM::handover_run_phys(uint32_t idx) noexcept {
    if (idx >= __atomic_load_n(&g_handover_runs, __ATOMIC_RELAXED)) {
        return 0;
    }
    return __atomic_load_n(&g_handover_phys[idx], __ATOMIC_RELAXED);
}

uint64_t PMM::handover_run_pages(uint32_t idx) noexcept {
    if (idx >= __atomic_load_n(&g_handover_runs, __ATOMIC_RELAXED)) {
        return 0;
    }
    return __atomic_load_n(&g_handover_pages[idx], __ATOMIC_RELAXED);
}

uint32_t PMM::handover_dropped_runs() noexcept {
    return __atomic_load_n(&g_handover_dropped, __ATOMIC_RELAXED);
}

/// @brief True when @p index lies in a handed-over run (M4 double-
/// ownership guard). Runs are ascending; early-out on overshoot.
/// Lock-free read; the table is written once at freeze (boot, single
/// thread) and never mutated after.
static bool handover_owns(uint64_t index) noexcept {
    const uint32_t runs =
        __atomic_load_n(&g_handover_runs, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < runs; ++i) {
        const uint64_t start =
            __atomic_load_n(&g_handover_phys[i], __ATOMIC_RELAXED) /
            arch::PAGE_SIZE;
        const uint64_t pages =
            __atomic_load_n(&g_handover_pages[i], __ATOMIC_RELAXED);
        if (index < start) {
            return false;
        }
        if (index < start + pages) {
            return true;
        }
    }
    return false;
}

/// @brief Allocate contiguous KERNEL pages.  Invokes OOM handler on failure.
/// @param count Number of pages.
/// @return Physical address, or 0 (asserts on persistent OOM).
uint64_t PMM::alloc_contiguous(size_t count) {
    // Issue #573 (INV-F21-6): validate before the freeze deny, matching
    // the _err twin — invalid input must never latch PMM_FROZEN_DENY.
    if (count == 0 || count > total_pages_)
        return 0;
#if CONFIG_STATIC_POOLS_ONLY
    if (g_pmm_frozen) {
        note_frozen_deny();
        ASSERT(errors::PmmError::PMM_ERR_FROZEN_DENY);
        return 0;
    }
#endif
    sync::IrqSpinLockGuard lock(pmm_lock_);
    auto *cur = Scheduler::current_task(); // issue #284: always-on read
#if CONFIG_MEMORY_BUDGET
    if (is_over_budget(cur, count)) {
        return 0;
    }
#endif
    uint64_t result = try_alloc_kernel(count);
    if (result) {
        attribute_alloc_to_current(cur, count);
        kernel::test::ResourceTracker::instance().track_pmm_alloc(count);
        return result;
    }
    // OOM handler: release lock, call handler, re-acquire for retry.
    OomOutcome oom = run_oom_handler_locked(lock);
    if (oom.handler_ran) {
        cur = Scheduler::current_task();
    }
    bool oom_retry = oom.retry;
    if (oom_retry) {
        result = try_alloc_kernel(count);
    }
    if (!result) {
        ASSERT(errors::PmmError::PMM_ERR_OOM);
    }
    if (result) {
        attribute_alloc_to_current(cur, count);
        kernel::test::ResourceTracker::instance().track_pmm_alloc(count);
    }
    return result;
}

/// @brief Allocate a single USER page.  Invokes OOM handler on failure.
/// @return Physical address, or 0 (asserts on persistent OOM).
uint64_t PMM::alloc_user_page() {
#if CONFIG_STATIC_POOLS_ONLY
    if (g_pmm_frozen) {
        note_frozen_deny();
        ASSERT(errors::PmmError::PMM_ERR_FROZEN_DENY);
        return 0;
    }
#endif
    sync::IrqSpinLockGuard lock(pmm_lock_);
    auto *cur = Scheduler::current_task(); // issue #284: always-on read
#if CONFIG_MEMORY_BUDGET
    if (is_over_budget(cur, 1)) {
        return 0;
    }
#endif
    uint64_t result = try_alloc_user(1);
    if (result) {
        attribute_alloc_to_current(cur, 1);
        kernel::test::ResourceTracker::instance().track_pmm_alloc(1);
        return result;
    }
    bool oom_retry = run_oom_handler_locked(lock).retry;
    if (oom_retry) {
        cur = Scheduler::current_task();
        result = try_alloc_user(1);
    }
    if (!result) {
        ASSERT(errors::PmmError::PMM_ERR_USER_OOM);
    }
    if (result) {
        attribute_alloc_to_current(cur, 1);
        kernel::test::ResourceTracker::instance().track_pmm_alloc(1);
    }
    return result;
}

/// @brief Allocate a single page of the requested color (KERNEL
///        ownership, issue #62).  Out-of-range colors fail closed (0).
///        OOM-handler release/retry mirrors alloc_page.
/// @return Physical address, or 0 (asserts on persistent OOM).
uint64_t PMM::alloc_page_colored(uint64_t color) {
#if CONFIG_STATIC_POOLS_ONLY
    if (g_pmm_frozen) {
        note_frozen_deny();
        ASSERT(errors::PmmError::PMM_ERR_FROZEN_DENY);
        return 0;
    }
#endif
    sync::IrqSpinLockGuard lock(pmm_lock_);
    auto *cur = Scheduler::current_task(); // issue #284: always-on read
#if CONFIG_MEMORY_BUDGET
    if (is_over_budget(cur, 1)) {
        return 0;
    }
#endif
    uint64_t result = try_alloc_colored_kernel(color);
    if (result) {
        attribute_alloc_to_current(cur, 1);
        kernel::test::ResourceTracker::instance().track_pmm_alloc(1);
        return result;
    }
    // OOM handler: release lock, call handler, re-acquire for retry.
    OomOutcome oom = run_oom_handler_locked(lock);
    if (oom.handler_ran) {
        cur = Scheduler::current_task();
    }
    bool oom_retry = oom.retry;
    if (oom_retry) {
        result = try_alloc_colored_kernel(color);
    }
    if (!result) {
        ASSERT(errors::PmmError::PMM_ERR_OOM);
    }
    if (result) {
        attribute_alloc_to_current(cur, 1);
        kernel::test::ResourceTracker::instance().track_pmm_alloc(1);
    }
    return result;
}

/// @brief Colored KERNEL alloc with error code (issue #62).
errors::PmmError PMM::alloc_page_colored_err(uint64_t color,
                                             uint64_t &out_phys_addr) {
#if CONFIG_STATIC_POOLS_ONLY
    if (g_pmm_frozen) {
        note_frozen_deny();
        return errors::PMM_ERR_OOM;
    }
#endif
    sync::IrqSpinLockGuard lock(pmm_lock_);
    uint64_t result = try_alloc_colored_kernel(color);
    if (result) {
        kernel::test::ResourceTracker::instance().track_pmm_alloc(1);
        out_phys_addr = result;
        return errors::PMM_ERR_OK;
    }
    bool oom_retry = run_oom_handler_locked(lock).retry;
    if (oom_retry) {
        result = try_alloc_colored_kernel(color);
    }
    if (!result) {
        return errors::PMM_ERR_OOM;
    }
    kernel::test::ResourceTracker::instance().track_pmm_alloc(1);
    out_phys_addr = result;
    return errors::PMM_ERR_OK;
}

/// @brief Allocate a single page of the requested color (USER
///        ownership, issue #62).  Mirrors alloc_user_page.
/// @return Physical address, or 0 (asserts on persistent OOM).
uint64_t PMM::alloc_user_page_colored(uint64_t color) {
#if CONFIG_STATIC_POOLS_ONLY
    if (g_pmm_frozen) {
        note_frozen_deny();
        ASSERT(errors::PmmError::PMM_ERR_FROZEN_DENY);
        return 0;
    }
#endif
    sync::IrqSpinLockGuard lock(pmm_lock_);
    auto *cur = Scheduler::current_task(); // issue #284: always-on read
#if CONFIG_MEMORY_BUDGET
    if (is_over_budget(cur, 1)) {
        return 0;
    }
#endif
    uint64_t result = try_alloc_colored_user(color);
    if (result) {
        attribute_alloc_to_current(cur, 1);
        kernel::test::ResourceTracker::instance().track_pmm_alloc(1);
        return result;
    }
    bool oom_retry = run_oom_handler_locked(lock).retry;
    if (oom_retry) {
        cur = Scheduler::current_task();
        result = try_alloc_colored_user(color);
    }
    if (!result) {
        ASSERT(errors::PmmError::PMM_ERR_USER_OOM);
    }
    if (result) {
        attribute_alloc_to_current(cur, 1);
        kernel::test::ResourceTracker::instance().track_pmm_alloc(1);
    }
    return result;
}

/// @brief Colored USER alloc with error code (issue #62).
errors::PmmError PMM::alloc_user_page_colored_err(uint64_t color,
                                                  uint64_t &out_phys_addr) {
#if CONFIG_STATIC_POOLS_ONLY
    if (g_pmm_frozen) {
        note_frozen_deny();
        return errors::PMM_ERR_USER_OOM;
    }
#endif
    sync::IrqSpinLockGuard lock(pmm_lock_);
    auto *cur = Scheduler::current_task(); // issue #284: always-on read
#if CONFIG_MEMORY_BUDGET
    if (is_over_budget(cur, 1)) {
        return errors::PMM_ERR_USER_OOM;
    }
#endif
    uint64_t result = try_alloc_colored_user(color);
    if (result) {
        attribute_alloc_to_current(cur, 1);
        kernel::test::ResourceTracker::instance().track_pmm_alloc(1);
        out_phys_addr = result;
        return errors::PMM_ERR_OK;
    }
    bool oom_retry = run_oom_handler_locked(lock).retry;
    if (oom_retry) {
        result = try_alloc_colored_user(color);
    }
    if (!result) {
        return errors::PMM_ERR_USER_OOM;
    }
    kernel::test::ResourceTracker::instance().track_pmm_alloc(1);
    out_phys_addr = result;
    return errors::PMM_ERR_OK;
}

/// @brief Allocate contiguous USER pages.  Invokes OOM handler on failure.
/// @param count Number of pages.
/// @return Physical address, or 0 (asserts on persistent OOM).
uint64_t PMM::alloc_user_contiguous(size_t count) {
    // Issue #573 (INV-F21-6): validate before the freeze deny, matching
    // the _err twin — invalid input must never latch PMM_FROZEN_DENY.
    if (count == 0 || count > total_pages_)
        return 0;
#if CONFIG_STATIC_POOLS_ONLY
    if (g_pmm_frozen) {
        note_frozen_deny();
        ASSERT(errors::PmmError::PMM_ERR_FROZEN_DENY);
        return 0;
    }
#endif
    sync::IrqSpinLockGuard lock(pmm_lock_);
    auto *cur = Scheduler::current_task(); // issue #284: always-on read
#if CONFIG_MEMORY_BUDGET
    if (is_over_budget(cur, count)) {
        return 0;
    }
#endif
    uint64_t result = try_alloc_user(count);
    if (result) {
        attribute_alloc_to_current(cur, count);
        kernel::test::ResourceTracker::instance().track_pmm_alloc(count);
        return result;
    }
    bool oom_retry = run_oom_handler_locked(lock).retry;
    if (oom_retry) {
        cur = Scheduler::current_task();
        result = try_alloc_user(count);
    }
    if (!result) {
        ASSERT(errors::PmmError::PMM_ERR_USER_OOM);
    }
    if (result) {
        attribute_alloc_to_current(cur, count);
        kernel::test::ResourceTracker::instance().track_pmm_alloc(count);
    }
    return result;
}

/// @brief Allocate a page from the reserved page-table pool (O(1) free list).
///        Falls back to alloc_page() when the pool is exhausted.
/// @return Physical address, or 0 (asserts on OOM).
uint64_t PMM::alloc_page_table() {
#if CONFIG_STATIC_POOLS_ONLY
    // Issue #573: post-freeze deny — covers the pool fast path and the
    // alloc_page() fallback alike with one latch emission (see also the
    // _err twin below; the generic-OOM twins are unchanged, accepted S3).
    if (g_pmm_frozen) {
        note_frozen_deny();
        ASSERT(errors::PmmError::PMM_ERR_FROZEN_DENY);
        return 0;
    }
#endif
    if (!is_table_pool_configured()) {
        return alloc_page();
    }
    {
        sync::IrqSpinLockGuard lock(pmm_lock_);
        if (pool_free_head_ >= window_base_page_ &&
            pool_free_head_ < window_end_page_) {
            uint64_t idx = pool_free_head_;
            pool_free_head_ = reinterpret_cast<uint64_t *>(free_list_)[idx];
            bitmap_set(idx);
            owner_set_kernel(idx);
            --free_pages_;
            // Issue #197: record post-snapshot pool allocations so the
            // bitmap rewind cannot untrack a live page-table page.
            if (page_table_pool_end_ > page_table_pool_start_) {
                uint64_t bit =
                    idx - page_table_pool_start_ / PAGE_SIZE;
                s_post_snap_overlay_[bit / 8] |=
                    static_cast<uint8_t>(1U << (bit % 8));
            }
            kernel::test::ResourceTracker::instance().track_pmm_alloc(1);
            return idx * PAGE_SIZE;
        }
    }
    uint64_t result = alloc_page();
    if (!result) {
        ASSERT(errors::PmmError::PMM_ERR_TABLE_OOM);
    }
    return result;
}

/// @brief Free a physical page regardless of ownership.
/// Ownership is managed at allocation time.
/// Free pushes the page onto the O(1) free list.
/// @param phys_addr Physical address to free.
void PMM::free_page(uint64_t phys_addr) {
    sync::IrqSpinLockGuard lock(pmm_lock_);
    uint64_t index = phys_addr / PAGE_SIZE;
    // INV-PMM-1 (issue #639): window-contained — out-of-window bitmap bits
    // carry no meaning; clearing one would inflate a counter the drain can
    // never repay.
    if (index < window_base_page_ || index >= window_end_page_)
        return;
    // M4 (#563): a handed-over frame is owned by the mem-mgr Untyped set,
    // not by the PMM free pool. Freeing it would resurrect it as PMM memory
    // while a cap still names it (double ownership). Refuse with no state
    // change (the caller holds a stale reference — fail-closed, counted
    // by the M4 handover test via the unchanged bitmap).
    pmm_owner_step(PmmOwnerSteps::Validate);
    if (handover_owns(index)) {
        pmm_owner_step(PmmOwnerSteps::Reject);
        return;
    }
    if (bitmap_test(index)) {
        bitmap_clear(index);
        ++free_pages_;
        kernel::test::ResourceTracker::instance().track_pmm_free(1);
        pmm_owner_step(PmmOwnerSteps::OwnerClear);
        auto *fl = reinterpret_cast<uint64_t *>(free_list_);
        // Pool pages must go back to the pool freelist, not the general
        // list.  But guard against uninitialized pool range (boot-time
        // free_page calls before pool is set up).
        uint64_t pool_start = page_table_pool_start_;
        uint64_t pool_end = page_table_pool_end_;
        if (is_table_pool_range_configured(pool_start, pool_end)) {
            uint64_t ps = pool_start / PAGE_SIZE;
            uint64_t pe = pool_end / PAGE_SIZE;
            if (index >= ps && index < pe) {
                fl[index] = pool_free_head_;
                pool_free_head_ = index;
                // Issue #197: a freed page must rewind-clear — drop it
                // from the post-snapshot overlay (else the overlay would
                // resurrect a stale bit for a reusable page).
                uint64_t bit = index - ps;
                s_post_snap_overlay_[bit / 8] &=
                    static_cast<uint8_t>(~(1U << (bit % 8)));
                pmm_owner_step(PmmOwnerSteps::Free);
                return;
            }
        }
        fl[index] = free_head_;
        free_head_ = index;
        pmm_owner_step(PmmOwnerSteps::Free);
    } else {
        pmm_owner_step(PmmOwnerSteps::Reject);
    }
}

/// @brief Check if a physical page is currently allocated.
/// @param phys_addr Physical address.
/// @return true if allocated.
bool PMM::is_allocated(uint64_t phys_addr) {
    uint64_t index = phys_addr / arch::PAGE_SIZE;
    if (index >= total_pages_)
        return false;
    return bitmap_test(index);
}

/// @brief Check if a physical page was allocated as USER-owned.
/// @param phys_addr Physical address.
/// @return true if USER-owned.
bool PMM::is_user_page(uint64_t phys_addr) {
    uint64_t index = phys_addr / arch::PAGE_SIZE;
    if (index >= total_pages_)
        return false;
    return owner_test(index);
}

bool PMM::is_managed_page(uint64_t phys_addr) {
    uint64_t index = phys_addr / arch::PAGE_SIZE;
    return index >= window_base_page_ && index < window_end_page_;
}

/// @brief Marks a physical page range as allocated KERNEL-owned.  Used for
/// boot-time data (GRUB's Multiboot2 info) that must never be handed to an
/// allocator — a larger kernel can shift GRUB's info placement into the PMM
/// free range, and the first allocation would overwrite it (issue #10).
void PMM::reserve_range(uint64_t start_phys, uint64_t end_phys) {
    if (start_phys >= end_phys)
        return;
    sync::IrqSpinLockGuard lock(pmm_lock_);
    uint64_t start_idx = start_phys / PAGE_SIZE;
    uint64_t end_idx = (end_phys + PAGE_SIZE - 1) / PAGE_SIZE;
    if (start_idx < window_base_page_)
        start_idx = window_base_page_;
    if (end_idx > window_end_page_)
        end_idx = window_end_page_;
    for (uint64_t idx = start_idx; idx < end_idx; ++idx) {
        if (bitmap_test(idx))
            continue;
        bitmap_set(idx);
        owner_set_kernel(idx);
        --free_pages_;
    }
    // Issue #29: the O(1) free list is derived state built once by
    // rebuild_free_list() in PMM::init().  Without a rebuild the reserved
    // indices stay linked and the single-page fast path in
    // try_alloc_kernel()/try_alloc_user() (no bitmap_test on pop) would
    // hand out the reserved range — here the live BSP boot stack.
    // Rebuild so the reservation holds on every allocation path.
    rebuild_free_list();
}

/// @brief Set the allocation bit for a page index.
/// @param index Page index.
void PMM::bitmap_set(size_t index) {
    ENSURE(index < total_pages_);
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *bitmap = reinterpret_cast<uint8_t *>(bitmap_);
    bitmap[index / 8] |= static_cast<uint8_t>(1 << (index % 8));
}

/// @brief Clear the allocation bit for a page index (mark free).
/// @param index Page index.
void PMM::bitmap_clear(size_t index) {
    ENSURE(index < total_pages_);
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *bitmap = reinterpret_cast<uint8_t *>(bitmap_);
    bitmap[index / 8] &= static_cast<uint8_t>(~(1 << (index % 8)));
}

/// @brief Test the allocation bit for a page index.
/// @param index Page index.
/// @return true if allocated.
bool PMM::bitmap_test(size_t index) {
    ENSURE(index < total_pages_);
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *bitmap = reinterpret_cast<uint8_t *>(bitmap_);
    return (bitmap[index / 8] >> (index % 8)) & 1;
}

/// @brief Mark a page as USER-owned in the owner bitmap.
/// @param index Page index.
void PMM::owner_set_user(size_t index) {
    ENSURE(index < total_pages_);
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *owner = reinterpret_cast<uint8_t *>(owner_bitmap_);
    owner[index / 8] |= static_cast<uint8_t>(1 << (index % 8));
}

/// @brief Mark a page as KERNEL-owned in the owner bitmap.
/// @param index Page index.
void PMM::owner_set_kernel(size_t index) {
    ENSURE(index < total_pages_);
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *owner = reinterpret_cast<uint8_t *>(owner_bitmap_);
    owner[index / 8] &= static_cast<uint8_t>(~(1 << (index % 8)));
}

/// @brief Test whether a page is USER-owned.
/// @param index Page index.
/// @return true if USER-owned, false if KERNEL-owned.
bool PMM::owner_test(size_t index) {
    ENSURE(index < total_pages_);
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *owner = reinterpret_cast<uint8_t *>(owner_bitmap_);
    return (owner[index / 8] >> (index % 8)) & 1;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
/// @brief Initialise PMM with error-code return.
/// @param mem_size    Total physical memory in bytes.
/// @param kernel_start Physical address of kernel image start.
/// @param kernel_end   Physical address of kernel image end.
/// @param window_base  Physical base of the allocatable RAM window.
/// @return PmmError code.
/// @note Unlike init(), this variant does not build the O(1) free list
///       (pre-existing behavior; no current callers).
errors::PmmError PMM::init_err(uint64_t mem_size, uint64_t kernel_start,
                               uint64_t kernel_end, uint64_t window_base) {
    sync::IrqSpinLockGuard lock(pmm_lock_);
    total_pages_ = mem_size / PAGE_SIZE;
    // INV-PMM-1 (issue #639): window-scoped accounting — derived by the
    // in-window census below, never by span arithmetic.
    free_pages_ = 0;

    WindowPages win = compute_window_pages(mem_size, window_base);
    window_base_page_ = win.base_page;
    window_end_page_ = win.end_page;

    bitmap_size_ = align_up<uint64_t>(total_pages_ / 8, 8_KiB);
    uint64_t bitmap_phys = align_up<uint64_t>(kernel_end, 8_KiB);
    uint64_t owner_bitmap_phys = bitmap_phys + bitmap_size_;
    bitmap_ = arch::HHDM_OFFSET + bitmap_phys;
    owner_bitmap_ = arch::HHDM_OFFSET + owner_bitmap_phys;

    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *bitmap = reinterpret_cast<uint8_t *>(bitmap_);
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *owner = reinterpret_cast<uint8_t *>(owner_bitmap_);
    for (uint64_t i = 0; i < bitmap_size_; ++i) {
        bitmap[i] = 0;
        owner[i] = 0;
    }

    uint64_t kernel_start_page = kernel_start / PAGE_SIZE;
    uint64_t reserved_end = bitmap_phys + bitmap_size_ + bitmap_size_;
    uint64_t reserved_end_page = (reserved_end + PAGE_SIZE - 1) / PAGE_SIZE;

    for (uint64_t i = 0; i < kernel_start_page; ++i) {
        bitmap_set(i);
        owner_set_kernel(i);
    }

    for (uint64_t i = kernel_start_page; i < reserved_end_page; ++i) {
        bitmap_set(i);
        owner_set_kernel(i);
    }

    uint64_t window_pages = window_end_page_ - window_base_page_;
    uint64_t pool_size_pages = CONFIG_PAGE_TABLE_POOL_SIZE;
    if (window_pages > pool_size_pages + 16) {
        uint64_t pool_start_page = window_base_page_ + window_pages -
                                   pool_size_pages - 16;
        if (pool_start_page > reserved_end_page) {
            page_table_pool_start_ = pool_start_page * PAGE_SIZE;
            page_table_pool_end_ =
                (pool_start_page + pool_size_pages) * PAGE_SIZE;
        }
    }

    if (total_pages_ > 16) {
        for (uint64_t i = total_pages_ - 1; i >= total_pages_ - 16; --i) {
            if (!bitmap_test(i)) {
                bitmap_set(i);
                owner_set_kernel(i);
            }
        }
    }

    // INV-PMM-1 (issue #639): mirror of the init() census — bitmap-derived,
    // ordered after the span-end 16-page reserve above.
    free_pages_ = count_free_pages_in_window();
    ENSURE(free_pages_ <= window_end_page_ - window_base_page_);

    return errors::PMM_ERR_OK;
}

/// @brief Allocate a single KERNEL page with error-code return.
/// @param[out] out_phys_addr Physical address on success.
/// @return PmmError code.
errors::PmmError PMM::alloc_page_err(uint64_t &out_phys_addr) {
#if CONFIG_STATIC_POOLS_ONLY
    if (g_pmm_frozen) {
        note_frozen_deny();
        return errors::PMM_ERR_OOM;
    }
#endif
    sync::IrqSpinLockGuard lock(pmm_lock_);
    auto *cur = Scheduler::current_task(); // issue #284: always-on read
#if CONFIG_MEMORY_BUDGET
    if (is_over_budget(cur, 1)) {
        return errors::PMM_ERR_OOM;
    }
#endif
    uint64_t result = try_alloc_kernel(1);
    if (result) {
        attribute_alloc_to_current(cur, 1);
        kernel::test::ResourceTracker::instance().track_pmm_alloc(1);
        out_phys_addr = result;
        return errors::PMM_ERR_OK;
    }
    bool oom_retry = run_oom_handler_locked(lock).retry;
    if (oom_retry) {
        result = try_alloc_kernel(1);
    }
    if (!result) {
        return errors::PMM_ERR_OOM;
    }
    kernel::test::ResourceTracker::instance().track_pmm_alloc(1);
    out_phys_addr = result;
    return errors::PMM_ERR_OK;
}

/// @brief Allocate contiguous KERNEL pages with error-code return.
/// @param count Number of pages.
/// @param[out] out_phys_addr Physical address on success.
/// @return PmmError code.
errors::PmmError PMM::alloc_contiguous_err(size_t count,
                                           uint64_t &out_phys_addr) {
    if (count == 0 || count > total_pages_) {
        return errors::PMM_ERR_INVALID;
    }
#if CONFIG_STATIC_POOLS_ONLY
    if (g_pmm_frozen) {
        note_frozen_deny();
        return errors::PMM_ERR_OOM;
    }
#endif
    sync::IrqSpinLockGuard lock(pmm_lock_);
    auto *cur = Scheduler::current_task(); // issue #284: always-on read
#if CONFIG_MEMORY_BUDGET
    if (is_over_budget(cur, count)) {
        return errors::PMM_ERR_OOM;
    }
#endif
    uint64_t result = try_alloc_kernel(count);
    if (result) {
        attribute_alloc_to_current(cur, count);
        kernel::test::ResourceTracker::instance().track_pmm_alloc(count);
        out_phys_addr = result;
        return errors::PMM_ERR_OK;
    }
    bool oom_retry = run_oom_handler_locked(lock).retry;
    if (oom_retry) {
        result = try_alloc_kernel(count);
    }
    if (!result) {
        return errors::PMM_ERR_OOM;
    }
    kernel::test::ResourceTracker::instance().track_pmm_alloc(count);
    out_phys_addr = result;
    return errors::PMM_ERR_OK;
}

/// @brief Allocate a single USER page with error-code return.
/// @param[out] out_phys_addr Physical address on success.
/// @return PmmError code.
errors::PmmError PMM::alloc_user_page_err(uint64_t &out_phys_addr) {
#if CONFIG_STATIC_POOLS_ONLY
    if (g_pmm_frozen) {
        note_frozen_deny();
        return errors::PMM_ERR_USER_OOM;
    }
#endif
    sync::IrqSpinLockGuard lock(pmm_lock_);
    auto *cur = Scheduler::current_task(); // issue #284: always-on read
#if CONFIG_MEMORY_BUDGET
    if (is_over_budget(cur, 1)) {
        return errors::PMM_ERR_USER_OOM;
    }
#endif
    uint64_t result = try_alloc_user(1);
    if (result) {
        attribute_alloc_to_current(cur, 1);
        kernel::test::ResourceTracker::instance().track_pmm_alloc(1);
        out_phys_addr = result;
        return errors::PMM_ERR_OK;
    }
    bool oom_retry = run_oom_handler_locked(lock).retry;
    if (oom_retry) {
        result = try_alloc_user(1);
    }
    if (!result) {
        return errors::PMM_ERR_USER_OOM;
    }
    kernel::test::ResourceTracker::instance().track_pmm_alloc(1);
    out_phys_addr = result;
    return errors::PMM_ERR_OK;
}

/// @brief Allocate contiguous USER pages with error-code return.
/// @param count Number of pages.
/// @param[out] out_phys_addr Physical address on success.
/// @return PmmError code.
errors::PmmError PMM::alloc_user_contiguous_err(size_t count,
                                                uint64_t &out_phys_addr) {
    if (count == 0 || count > total_pages_) {
        return errors::PMM_ERR_INVALID;
    }
#if CONFIG_STATIC_POOLS_ONLY
    if (g_pmm_frozen) {
        note_frozen_deny();
        return errors::PMM_ERR_USER_OOM;
    }
#endif
    sync::IrqSpinLockGuard lock(pmm_lock_);
    auto *cur = Scheduler::current_task(); // issue #284: always-on read
#if CONFIG_MEMORY_BUDGET
    if (is_over_budget(cur, count)) {
        return errors::PMM_ERR_USER_OOM;
    }
#endif
    uint64_t result = try_alloc_user(count);
    if (result) {
        attribute_alloc_to_current(cur, count);
        kernel::test::ResourceTracker::instance().track_pmm_alloc(count);
        out_phys_addr = result;
        return errors::PMM_ERR_OK;
    }
    bool oom_retry = run_oom_handler_locked(lock).retry;
    if (oom_retry) {
        result = try_alloc_user(count);
    }
    if (!result) {
        return errors::PMM_ERR_USER_OOM;
    }
    kernel::test::ResourceTracker::instance().track_pmm_alloc(count);
    out_phys_addr = result;
    return errors::PMM_ERR_OK;
}

/// @brief Allocate a page-table page (reserved pool, then fallback) with
/// error-code return.
/// @param[out] out_phys_addr Physical address on success.
/// @return PmmError code.
errors::PmmError PMM::alloc_page_table_err(uint64_t &out_phys_addr) {
#if CONFIG_STATIC_POOLS_ONLY
    // Issue #573: typed freeze refusal (not TABLE_OOM — the pool is not
    // exhausted). Deliberate asymmetry with the generic-OOM _err twins.
    if (g_pmm_frozen) {
        note_frozen_deny();
        return errors::PMM_ERR_FROZEN_DENY;
    }
#endif
    if (!is_table_pool_configured()) {
        return alloc_page_err(out_phys_addr);
    }
    uint64_t pool_start_page = page_table_pool_start_ / PAGE_SIZE;
    uint64_t pool_end_page = page_table_pool_end_ / PAGE_SIZE;
    {
        sync::IrqSpinLockGuard lock(pmm_lock_);
        for (uint64_t i = pool_start_page; i < pool_end_page; ++i) {
            if (!bitmap_test(i)) {
                bitmap_set(i);
                owner_set_kernel(i);
                --free_pages_;
                kernel::test::ResourceTracker::instance().track_pmm_alloc(1);
                out_phys_addr = i * PAGE_SIZE;
                return errors::PMM_ERR_OK;
            }
        }
    }
    auto err = alloc_page_err(out_phys_addr);
    if (err != errors::PMM_ERR_OK) {
        return errors::PMM_ERR_TABLE_OOM;
    }
    return errors::PMM_ERR_OK;
}

/// @brief Free a physical page with error-code return.
/// @param phys_addr Physical address to free.
/// @return PmmError code.
errors::PmmError PMM::free_page_err(uint64_t phys_addr) {
    sync::IrqSpinLockGuard lock(pmm_lock_);
    uint64_t index = phys_addr / PAGE_SIZE;
    // INV-PMM-1 (issue #639): window-contained — reject before any counter
    // or tracker mutation (fail-closed, tracker-neutral).
    if (index < window_base_page_ || index >= window_end_page_) {
        return errors::PMM_ERR_INVALID;
    }
    // M4 (#563): handover-owned frames are not PMM memory (see free_page).
    if (handover_owns(index)) {
        return errors::PMM_ERR_INVALID;
    }
    if (bitmap_test(index)) {
        bitmap_clear(index);
        ++free_pages_;
        kernel::test::ResourceTracker::instance().track_pmm_free(1);
    }
    return errors::PMM_ERR_OK;
}

/// @brief Check USER ownership with error-code return.
/// @param phys_addr Physical address.
/// @param[out] out_is_user Set to true if USER-owned.
/// @return PmmError code.
errors::PmmError PMM::is_user_page_err(uint64_t phys_addr, bool &out_is_user) {
    uint64_t index = phys_addr / arch::PAGE_SIZE;
    if (index >= total_pages_) {
        return errors::PMM_ERR_INVALID;
    }
    out_is_user = owner_test(index);
    return errors::PMM_ERR_OK;
}

// ---- Page-table pool snapshot (test isolation) ----

void PMM::capture_pool_snapshot(
    kernel::test::PtPoolSnapshot &out) {
    sync::IrqSpinLockGuard lock(pmm_lock_);
    out.base       = page_table_pool_start_;
    out.size_pages = (page_table_pool_end_ - page_table_pool_start_) / PAGE_SIZE;
    out.clean      = true;
    out.mapped     = true;
    out.tainted    = pool_tainted_;
    out.poisoned   = pool_poisoned_;
    pool_bump_generation();
    out.generation = pool_generation_;
    out.refcount   = pool_refcount_;
    out.crc32      = 0;

    if (out.size_pages == 0 ||
        out.size_pages > sizeof(out.bitmap) * 8) {
        out.size_pages = 0;
        return;
    }
    uint64_t start_bit = page_table_pool_start_ / PAGE_SIZE;
    uint64_t bytes = (out.size_pages + 7) / 8;
    __builtin_memset(out.bitmap, 0, sizeof(out.bitmap));
    __builtin_memset(out.owner, 0, sizeof(out.owner));
    __builtin_memcpy(out.bitmap,
                     reinterpret_cast<uint8_t *>(bitmap_) + start_bit / 8,
                     bytes);
    __builtin_memcpy(out.owner,
                     reinterpret_cast<uint8_t *>(owner_bitmap_) + start_bit / 8,
                     bytes);
}

void PMM::restore_pool_snapshot(
    const kernel::test::PtPoolSnapshot &src) {
    if (src.size_pages == 0 || src.poisoned) {
        return; // refuse to restore a corrupted pool
    }
    sync::IrqSpinLockGuard lock(pmm_lock_);
    uint64_t start_bit = page_table_pool_start_ / PAGE_SIZE;
    size_t max_bytes = sizeof(src.bitmap);
    size_t bytes = (src.size_pages + 7) / 8;
    if (bytes > max_bytes)
        bytes = max_bytes;
    __builtin_memcpy(reinterpret_cast<uint8_t *>(bitmap_) + start_bit / 8,
                     src.bitmap, bytes);
    __builtin_memcpy(reinterpret_cast<uint8_t *>(owner_bitmap_) + start_bit / 8,
                     src.owner, bytes);
}

/// @brief Issue #704 (P3): shared core of the frame quarantine.
///        Lock-free by contract (see pmm.hpp): arguments + constinit bounds
///        only.  @p apply mutates the bitmaps - the caller must hold
///        pmm_lock_ and must not re-enter the public validator.
errors::PmmError PMM::quarantine_core(uint64_t first_phys, size_t pages,
                                      bool apply) noexcept {
    if (first_phys % arch::PAGE_SIZE != 0 || pages == 0 || pages > 64)
        return errors::PMM_ERR_INVALID;
    const uint64_t first = first_phys / arch::PAGE_SIZE;
    const uint64_t last = first + pages;
    if (first < window_base_page_ || last > window_end_page_)
        return errors::PMM_ERR_INVALID;
    if (last > total_pages_)
        return errors::PMM_ERR_INVALID;
    const uint64_t pool_first = page_table_pool_start_ / arch::PAGE_SIZE;
    const uint64_t pool_last = page_table_pool_end_ / arch::PAGE_SIZE;
    for (uint64_t i = first; i < last; ++i) {
        if (handover_owns(i))
            return errors::PMM_ERR_FROZEN_DENY;
        // The pool bitmap is recaptured every cycle: exempting a pool page
        // would make the exemption permanent.
        if (page_table_pool_start_ != 0 && i >= pool_first && i < pool_last)
            return errors::PMM_ERR_FROZEN_DENY;
    }
    if (!apply)
        return errors::PMM_ERR_OK;
    for (uint64_t i = first; i < last; ++i) {
        if (!bitmap_test(i)) {
            bitmap_set(i);
            --free_pages_;
        }
        owner_set_kernel(i);
    }
#if defined(CONFIG_DEBUG)
    // Post-condition: every frame is allocated (a no-op if it already was).
    for (uint64_t i = first; i < last; ++i)
        ENSURE(bitmap_test(i));
#endif
    return errors::PMM_ERR_OK;
}

errors::PmmError
PMM::quarantine_frames_validate(uint64_t first_phys, size_t pages) noexcept {
    return quarantine_core(first_phys, pages, /*apply=*/false);
}

errors::PmmError PMM::quarantine_frames(uint64_t first_phys,
                                        size_t pages) noexcept {
    sync::IrqSpinLockGuard lock(pmm_lock_); // the ONLY acquisition here
    return quarantine_core(first_phys, pages, /*apply=*/true);
}

void PMM::post_snapshot_overlay_clear() noexcept {
    sync::IrqSpinLockGuard lock(pmm_lock_);
    __builtin_memset(s_post_snap_overlay_, 0,
                     sizeof(s_post_snap_overlay_));
}

void PMM::post_snapshot_overlay_apply() noexcept {
    sync::IrqSpinLockGuard lock(pmm_lock_);
    if (!is_table_pool_configured())
        return;
    auto *bits = reinterpret_cast<uint8_t *>(bitmap_);
    uint64_t start_bit = page_table_pool_start_ / PAGE_SIZE;
    uint64_t pages =
        (page_table_pool_end_ - page_table_pool_start_) / PAGE_SIZE;
    uint64_t tracked = sizeof(s_post_snap_overlay_) * 8;
    if (pages > tracked)
        pages = tracked;
    // Page-wise (not byte-block OR): the pool start is not guaranteed
    // byte-aligned in the main bitmap, so overlay bit p maps to absolute
    // bit start_bit + p.
    for (uint64_t p = 0; p < pages; ++p) {
        if (s_post_snap_overlay_[p / 8] &
            static_cast<uint8_t>(1U << (p % 8))) {
            uint64_t b = start_bit + p;
            bits[b / 8] |= static_cast<uint8_t>(1U << (b % 8));
        }
    }
}

uint64_t PMM::pool_used_pages() noexcept {
    if (!is_table_pool_configured())
        return 0;
    uint64_t start = page_table_pool_start_ / PAGE_SIZE;
    uint64_t end   = page_table_pool_end_   / PAGE_SIZE;
    uint64_t count = 0;
    for (uint64_t i = start; i < end; ++i) {
        if (bitmap_test(i))
            ++count;
    }
    return count;
}

uint64_t PMM::count_free_pages_in_window() {
    uint64_t count = 0;
    for (uint64_t idx = window_base_page_; idx < window_end_page_; ++idx) {
        if (!bitmap_test(idx)) {
            ++count;
        }
    }
    return count;
}

uint64_t PMM::recount_free_pages_in_window() noexcept {
    return count_free_pages_in_window();
}

uint64_t PMM::pool_total_pages() noexcept {
    if (!is_table_pool_configured())
        return 0;
    return (page_table_pool_end_ - page_table_pool_start_) / PAGE_SIZE;
}

} // namespace kernel
