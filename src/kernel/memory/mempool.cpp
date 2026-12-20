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

#include <kernel/memory/mempool.hpp>
#include <kernel/memory/mem_pressure.hpp> // issue #575 MEMPOOL_EMPTY latch
#include <kernel/log/dmesg.hpp>
#include <kernel/memory/pmm.hpp>
#include <kernel/test/resource_tracker.hpp>
#include <kernel/sync/irq_spinlock_guard.hpp>
#include <logger.hpp>
#include <assert.hpp>
#include <constants.hpp>

namespace kernel {

static sync::SpinLock mempool_lock_{};

// Issue #254 H5: pool-index validity predicate (cheap compare first).
static bool has_pool(size_t idx) {
    return idx < MemPool::POOL_COUNT;
}

MemPool::Pool MemPool::pools_[POOL_COUNT] = {};
constinit bool MemPool::ready_ = false;

namespace {
// Issue #573: the pool tables live at file scope so the top-class pin
// below can prove kMemPoolMaxBlockSize is the table's top entry. The three
// consumers are this table, kMemPoolMaxBlockSize (mempool.hpp) and the TCB
// size static_assert (task.hpp).
constexpr size_t kPoolSizes[MemPool::POOL_COUNT] = {
    16, 32, 64, 128, 256, 512, 1024, 2048, kMemPoolMaxBlockSize};
constexpr size_t kPoolCounts[MemPool::POOL_COUNT] = {256, 128, 320, 32, 16,
                                                    16,  16,  64, 64};
static_assert(kPoolSizes[MemPool::POOL_COUNT - 1] == kMemPoolMaxBlockSize,
              "MemPool top class must equal kMemPoolMaxBlockSize (F21 #573)");
// Issue #573 (INV-F21-7): pool index 2 holds exactly 320 blocks —
// MemPool::kPoolBitmapBits. A future count bump without a width bump would
// make set_block_freed(320) write freed_bitmap[5], past the array into
// pinned_bitmap[0] (silent cross-bitmap corruption). Pin it at compile
// time instead of trusting the table.
constexpr bool pool_counts_fit_bitmaps() {
    for (size_t i = 0; i < MemPool::POOL_COUNT; ++i)
        if (kPoolCounts[i] > MemPool::kPoolBitmapBits)
            return false;
    return true;
}
static_assert(pool_counts_fit_bitmaps(),
              "MemPool block count exceeds bitmap capacity (F21 #573)");
} // namespace

/// @brief Initialise all 9 pool classes from page-aligned PMM allocations.
///        Each pool carves its region into fixed-size blocks and builds an
///        embedded free list.
void MemPool::init() {
#if CONFIG_STATIC_POOLS_ONLY
    // Issue #573 (INV-F21-5): init() is only correct before freeze_pools()
    // (kernel.cpp:1523 runs before taskdefs.cpp:1016, single-threaded).
    // Diagnostic for that order on the certification leg; the real
    // fail-closed (alloc_contiguous → 0 → ENSURE) already exists.
    // (ASSERT takes an error enum, not a condition — the if+ASSERT shape
    // is the in-tree diagnostic idiom; debug-only, release no-op.)
    if (PMM::is_frozen()) {
        ASSERT(errors::PmmError::PMM_ERR_FROZEN_DENY);
    }
#endif
    sync::IrqSpinLockGuard lock(mempool_lock_);

    for (size_t i = 0; i < POOL_COUNT; ++i) {
        auto &pool = pools_[i];
        pool.block_size = kPoolSizes[i];
        pool.block_count = kPoolCounts[i];
        pool.free_count = kPoolCounts[i];
        pool.first_free = 0;

        size_t pool_bytes = pool.block_count * pool.block_size;
        size_t pages = (pool_bytes + arch::PAGE_SIZE - 1) / arch::PAGE_SIZE;
        uint64_t phys = PMM::alloc_contiguous(pages);
        ENSURE(phys != 0);

        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        pool.data = reinterpret_cast<uint8_t *>(phys + arch::HHDM_OFFSET);

        pool.first_free = 0;
        for (size_t j = 0; j < pool.block_count; ++j) {
            // NOLINTNEXTLINE(performance-no-int-to-ptr)
            size_t *next =
                reinterpret_cast<size_t *>(pool.data + j * pool.block_size);
            *next = j + 1;
            pool.set_block_freed(j);
        }
        {
            size_t *next = reinterpret_cast<size_t *>(
                pool.data + (pool.block_count - 1) * pool.block_size);
            *next = static_cast<size_t>(-1);
        }

        pool.initialized = true;
        pool.clear_pinned_bitmap();
    }
    ready_ = true;
}

/// @brief Allocate a block from the smallest pool class that fits @p size.
/// @param size Minimum number of bytes required.
/// @return Pointer to the block, or nullptr on failure.
void *MemPool::alloc(size_t size) {
    sync::IrqSpinLockGuard lock(mempool_lock_);
    size_t idx = find_pool(size);
    if (!has_pool(idx))
        return nullptr;

    auto &pool = pools_[idx];
    if (pool.free_count == 0) {
        // Issue #575: class exhaustion latches (mempool_lock_ held —
        // allowed: the latch is lock-free). Too-large requests above stay
        // unlatched (not exhaustion).
        mem_pressure::latch(mem_pressure::MemPressureReason::MEMPOOL_EMPTY);
        return nullptr;
    }

    size_t block = pop_block_locked(idx);

    kernel::test::ResourceTracker::instance().track_mempool_alloc(idx);
    return pool.data + block * pool.block_size;
}

/// @brief Return a previously allocated block to its pool.
/// @param block Pointer returned by a previous alloc() call (null is a no-op).
void MemPool::free(void *block) {
    if (!block)
        return;

    sync::IrqSpinLockGuard lock(mempool_lock_);

    size_t i = 0;
    size_t offset = 0;
    size_t block_idx = 0;
    if (!find_owner_pool(block, i, offset, block_idx))
        return;
    auto &pool = pools_[i];
    ENSURE(offset % pool.block_size == 0);
    ENSURE(block_idx < pool.block_count);
    // Pinned blocks are reserved (e.g. baseline TCBs referenced by the
    // test-isolation snapshot).  Never return them to the free list;
    // keep them allocated so they cannot be recycled onto test tasks.
    if (pool.is_block_pinned(block_idx)) {
        Logger::warn("MemPool::free: pinned block %zu in pool %zu",
                     block_idx, i);
        // Issue #234: pinned-free refusal enters the ring.
        kernel::log::dmesg_push_sev(
            kernel::log::ErrorSubsystem::MEMPOOL,
            kernel::log::kDmesgBase_MPOOL + 3,
            kernel::log::LogSeverity::WARN, "pinned block kept",
            block_idx);
        return;
    }
    push_block_locked(i, static_cast<uint8_t *>(block), block_idx);
}
/// @param ptr Pointer to test.
/// @return true if the pointer is owned by any initialised pool.
bool MemPool::contains(void *ptr) {
    if (!ptr)
        return false;
    size_t i = 0;
    size_t offset = 0;
    size_t block_idx = 0;
    return find_owner_pool(ptr, i, offset, block_idx);
}

/// @brief Find the smallest initialised pool class whose block_size >= size.
/// @param size Requested allocation size.
/// @return Pool index, or (size_t)-1 if no pool fits.
size_t MemPool::find_pool(size_t size) {
    for (size_t i = 0; i < POOL_COUNT; ++i) {
        if (pools_[i].block_size >= size && pools_[i].initialized) {
            return i;
        }
    }
    return kNoPool;
}

size_t MemPool::pop_block_locked(size_t idx) {
    // WCET: O(1) flat pop (single-call depth from alloc/alloc_err).
    auto &pool = pools_[idx];
    size_t block = pool.first_free;
    ENSURE(block < pool.block_count);
    ENSURE(pool.is_block_freed(block) &&
           "free-list corruption: alloc of already-allocated block");
    size_t *next =
        reinterpret_cast<size_t *>(pool.data + block * pool.block_size);
    pool.first_free = *next;
    --pool.free_count;
    pool.clear_block_freed(block);
    return block;
}

void MemPool::push_block_locked(size_t idx, uint8_t *block_ptr,
                                size_t block_idx) {
    // WCET: O(1) flat push (single-call depth from free/free_err).
    auto &pool = pools_[idx];
    ENSURE(!pool.is_block_freed(block_idx) && "double-free detected");
#ifdef CONFIG_DEBUG
    __builtin_memset(block_ptr, 0xDD, pool.block_size);
#endif
    pool.set_block_freed(block_idx);
    size_t *next = reinterpret_cast<size_t *>(block_ptr);
    *next = pool.first_free;
    pool.first_free = block_idx;
    ++pool.free_count;
    kernel::test::ResourceTracker::instance().track_mempool_free(idx);
}

bool MemPool::find_owner_pool(const void *block, size_t &pool_idx_out,
                              size_t &offset_out, size_t &block_idx_out) {
    const uint8_t *p = static_cast<const uint8_t *>(block);
    for (size_t i = 0; i < POOL_COUNT; ++i) {
        auto &pool = pools_[i];
        if (!pool.initialized)
            continue;
        uint8_t *start = pool.data;
        uint8_t *end = pool.data + pool.block_size * pool.block_count;
        if (p >= start && p < end) {
            size_t offset = static_cast<size_t>(p - start);
            offset_out = offset;
            block_idx_out = offset / pool.block_size;
            pool_idx_out = i;
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// Test-isolation helpers
// ---------------------------------------------------------------------------

/// @brief Issue #704: true when @p base is one of the blocks the caller owns
///        (linear scan, bounded by kSnapshotSkipMax).
static bool skip_has(const MemPool::SnapshotSkipList &skip,
                     const void *base) noexcept {
    for (size_t i = 0; i < skip.count; ++i) {
        if (skip.block[i] == base)
            return true;
    }
    return false;
}

/// @brief Snapshot the free-list head, free count, and freed bitmap for a pool.
/// @param idx Pool index.
/// @param[out] out Destination to fill with metadata.
/// @param skip Blocks the caller owns (issue #704): their freed/pinned bits
///        in @p out are kept from the PREVIOUS capture, never taken from the
///        live pool - the exemption must not persist across cycles
///        (INV-Q-5), and the snapshot keeps describing the block as it was
///        (INV-Q-14 aliasing contract).
void MemPool::capture_pool_meta(size_t idx, PoolMeta &out,
                                const SnapshotSkipList &skip) {
    sync::IrqSpinLockGuard lock(mempool_lock_);
    auto &p = pools_[idx];
    // .bss scratch: the live bits land here first so a skipped block's old
    // out bits can be written back before the single final copy.
    static PoolMeta scratch{};
    scratch.first_free = p.first_free;
    scratch.free_count = p.free_count;
    scratch.block_count = p.block_count;
    scratch.block_size = p.block_size;
    scratch.data = p.data;
    p.copy_freed_bitmap(scratch.freed_bitmap);
    p.copy_pinned_bitmap(scratch.pinned_bitmap);
    for (size_t i = 0; i < skip.count; ++i) {
        size_t pool_idx = 0;
        size_t offset = 0;
        size_t block_idx = 0;
        if (!find_owner_pool(skip.block[i], pool_idx, offset, block_idx) ||
            pool_idx != idx)
            continue;
        const size_t word = block_idx / 64;
        const uint64_t mask = 1ULL << (block_idx % 64);
        scratch.freed_bitmap[word] = (scratch.freed_bitmap[word] & ~mask) |
                                     (out.freed_bitmap[word] & mask);
        scratch.pinned_bitmap[word] = (scratch.pinned_bitmap[word] & ~mask) |
                                     (out.pinned_bitmap[word] & mask);
    }
    out = scratch;
}

/// @brief Restore a pool's metadata from a snapshot and rebuild the free list.
///        Any blocks added since the snapshot are marked free.
/// @param idx  Pool index.
/// @param meta Previously captured metadata.
void MemPool::restore_pool_meta(size_t idx, const PoolMeta &meta,
                                const SnapshotSkipList &skip) {
    sync::IrqSpinLockGuard lock(mempool_lock_);
    auto &p = pools_[idx];

    // Restore block count FIRST so all subsequent operations use the
    // correct (saved) count.  If a test corrupted p.block_count, the
    // freed bitmap and free-list rebuild would be based on garbage.
    p.block_count = meta.block_count;
    p.block_size = meta.block_size;
    p.data = meta.data;

    p.write_freed_bitmap(meta.freed_bitmap);
    // Restore pinned state too: baseline TCB pins (captured at snapshot time,
    // AFTER snapshot_create's pin_block loop) are preserved, while pins added
    // by a test (e.g. reserve-all in static_pools) are rolled back so the pool
    // is not permanently starved across test cycles.
    p.write_pinned_bitmap(meta.pinned_bitmap);

    // If the pool was resized after the snapshot, mark new blocks free.
    if (p.block_count > meta.block_count) {
        for (size_t j = meta.block_count; j < p.block_count; ++j) {
            p.set_block_freed(j);
        }
    }

    // Issue #704 (INV-Q-3/4): the caller owns the skipped blocks.  Keep them
    // off the free list WITHOUT pin_block()'s VULN-008 ENSURE - a block that
    // was free at capture time is exactly the case that ENSURE rejects, and it
    // is owned here by contract (the harness validated the task identity).
    // Applied before the rebuild loop so the pinned bit keeps them out of it.
    for (size_t i = 0; i < skip.count; ++i) {
        size_t pool_idx = 0;
        size_t offset = 0;
        size_t block_idx = 0;
        if (!find_owner_pool(skip.block[i], pool_idx, offset, block_idx) ||
            pool_idx != idx)
            continue;
        pin_block_exempt_locked(pool_idx, block_idx);
    }

    // Rebuild the free-list next pointers from the bitmap so the pool is
    // internally consistent even if test code modified freed blocks.
    p.first_free = static_cast<size_t>(-1);
    p.free_count = 0;
    for (size_t j = 0; j < p.block_count; ++j) {
        if (p.is_block_pinned(j))
            continue;
        if (!p.is_block_freed(j))
            continue;
        auto *next = reinterpret_cast<uint64_t *>(p.data + j * p.block_size);
        *next = p.first_free;
        p.first_free = j;
        ++p.free_count;
    }
    // If the pool was completely full, first_free stays -1 — correct.
}

/// @brief Copy all pool block data into a contiguous buffer.
/// @param[out] dst Destination buffer (must be >= pool_data_bytes()).
void MemPool::capture_pool_data(uint8_t *dst, const SnapshotSkipList &skip) {
    sync::IrqSpinLockGuard lock(mempool_lock_);
    for (size_t i = 0; i < POOL_COUNT; ++i) {
        auto &p = pools_[i];
        if (!p.initialized || !p.data)
            continue;
        size_t bytes = p.block_count * p.block_size;
        if (skip.count == 0) {
            __builtin_memcpy(dst, p.data, bytes);
        } else {
            for (size_t b = 0; b < p.block_count; ++b) {
                uint8_t *block = p.data + b * p.block_size;
                if (!skip_has(skip, block))
                    __builtin_memcpy(dst + b * p.block_size, block,
                                     p.block_size);
            }
        }
        dst += bytes;
    }
}

/// @brief Restore all pool block data from a contiguous buffer.
/// @param src Source buffer previously filled by capture_pool_data().
void MemPool::restore_pool_data(const uint8_t *src,
                                const SnapshotSkipList &skip) {
    sync::IrqSpinLockGuard lock(mempool_lock_);
    for (size_t i = 0; i < POOL_COUNT; ++i) {
        auto &p = pools_[i];
        if (!p.initialized || !p.data)
            continue;
        size_t bytes = p.block_count * p.block_size;
        if (skip.count == 0) {
            __builtin_memcpy(p.data, src, bytes);
        } else {
            for (size_t b = 0; b < p.block_count; ++b) {
                uint8_t *block = p.data + b * p.block_size;
                if (!skip_has(skip, block))
                    __builtin_memcpy(block, src + b * p.block_size,
                                     p.block_size);
            }
        }
        src += bytes;
    }
}

/// @brief Compute total bytes across all initialised pools.
/// @return Sum of (block_count * block_size) for each pool.
size_t MemPool::pool_data_bytes() {
    size_t total = 0;
    for (size_t i = 0; i < POOL_COUNT; ++i) {
        if (!pools_[i].initialized)
            continue;
        total += pools_[i].block_count * pools_[i].block_size;
    }
    return total;
}

/// @brief Validate a caller-supplied skip list (issue #704, INV-Q-3).
///        Side-effect free: never mutates pool state and never panics.
errors::MemPoolError
MemPool::snapshot_skip_validate(const SnapshotSkipList &skip,
                                size_t &bad_index) noexcept {
    sync::IrqSpinLockGuard lock(mempool_lock_);
    bad_index = 0;
    if (skip.count > kSnapshotSkipMax) {
        bad_index = kSnapshotSkipMax;
        return errors::MEMPOOL_ERR_EXEMPT_OVERFLOW;
    }
    for (size_t i = 0; i < skip.count; ++i) {
        size_t pool_idx = 0;
        size_t offset = 0;
        size_t block_idx = 0;
        if (!skip.block[i] ||
            !find_owner_pool(skip.block[i], pool_idx, offset, block_idx)) {
            bad_index = i;
            return errors::MEMPOOL_ERR_INVALID_PTR;
        }
        auto &p = pools_[pool_idx];
        if (offset % p.block_size != 0 || block_idx >= p.block_count) {
            bad_index = i;
            return errors::MEMPOOL_ERR_EXEMPT_UNALIGNED;
        }
        // VULN-008 ownership check: a block on the free list is not owned.
        if (p.is_block_freed(block_idx)) {
            bad_index = i;
            return errors::MEMPOOL_ERR_EXEMPT_FREED;
        }
        for (size_t j = 0; j < i; ++j) {
            size_t pj = 0;
            size_t oj = 0;
            size_t bj = 0;
            if (find_owner_pool(skip.block[j], pj, oj, bj) && pj == pool_idx &&
                bj == block_idx) {
                bad_index = i;
                return errors::MEMPOOL_ERR_EXEMPT_DUPLICATE;
            }
        }
    }
    return errors::MEMPOOL_ERR_OK;
}

// ---------------------------------------------------------------------------
// Block pinning (test-isolation)
// ---------------------------------------------------------------------------

void MemPool::pin_block(void *block) {
    sync::IrqSpinLockGuard lock(mempool_lock_);
    size_t i = 0;
    size_t offset = 0;
    size_t block_idx = 0;
    if (!find_owner_pool(block, i, offset, block_idx))
        return;
    auto &pool = pools_[i];
    if (offset % pool.block_size == 0 && block_idx < pool.block_count) {
        ENSURE(!pool.is_block_freed(block_idx) &&
               "pin_block: cannot pin a free-list block");
        pool.set_block_pinned(block_idx);
    }
}

/// @brief Mark a block as owned without the free-list gate (issue #704,
///        INV-Q-3/4).  Caller holds mempool_lock_ and has validated that the
///        block belongs to the caller.
void MemPool::pin_block_exempt_locked(size_t pool_idx,
                                      size_t block_idx) noexcept {
    ENSURE(pool_idx < POOL_COUNT);
    auto &pool = pools_[pool_idx];
    ENSURE(block_idx < pool.block_count);
    pool.clear_block_freed(block_idx);
    pool.set_block_pinned(block_idx);
}

void MemPool::unpin_block(void *block) {
    sync::IrqSpinLockGuard lock(mempool_lock_);
    size_t i = 0;
    size_t offset = 0;
    size_t block_idx = 0;
    if (!find_owner_pool(block, i, offset, block_idx))
        return;
    auto &pool = pools_[i];
    if (offset % pool.block_size == 0 && block_idx < pool.block_count)
        pool.clear_block_pinned(block_idx);
}

bool MemPool::is_block_pinned(const void *block) {
    size_t i = 0;
    size_t offset = 0;
    size_t block_idx = 0;
    if (!find_owner_pool(block, i, offset, block_idx))
        return false;
    auto &pool = pools_[i];
    if (offset % pool.block_size == 0 && block_idx < pool.block_count)
        return pool.is_block_pinned(block_idx);
    return false;
}

bool MemPool::is_block_reclaimed(const void *block) noexcept {
    if (!block)
        return false;
    size_t i = 0;
    size_t offset = 0;
    size_t block_idx = 0;
    if (!find_owner_pool(block, i, offset, block_idx))
        return false;
    const auto &pool = pools_[i];
    if (offset % pool.block_size != 0 || block_idx >= pool.block_count)
        return false;
    return pool.is_block_freed(block_idx);  // block-base aligned only
}

} // namespace kernel

// --- Error-returning overloads ---
namespace kernel {

using namespace errors;

/// @brief Initialise all pools and return OK.
/// @return MEMPOOL_ERR_OK after successful init.
MemPoolError MemPool::init_err() {
    init();
    return MEMPOOL_ERR_OK;
}

/// @brief Allocate a block with error-code return instead of nullptr.
/// @param size Minimum bytes required.
/// @param[out] out_ptr Set to the allocated block on success.
/// @return MemPoolError code.
MemPoolError MemPool::alloc_err(size_t size, void *&out_ptr) {
    sync::IrqSpinLockGuard lock(mempool_lock_);

    size_t idx = find_pool(size);
    if (!has_pool(idx)) {
        return MEMPOOL_ERR_TOO_LARGE;
    }

    auto &pool = pools_[idx];
    if (pool.free_count == 0) {
        // Issue #575: see alloc() above (same latch, _err twin).
        mem_pressure::latch(mem_pressure::MemPressureReason::MEMPOOL_EMPTY);
        return MEMPOOL_ERR_OOM;
    }

    size_t block = pop_block_locked(idx);

    kernel::test::ResourceTracker::instance().track_mempool_alloc(idx);
    out_ptr = pool.data + block * pool.block_size;
    return MEMPOOL_ERR_OK;
}

/// @brief Free a block with error-code return.
/// @param block Pointer to free (null returns MEMPOOL_ERR_INVALID_PTR).
/// @return MemPoolError code.
MemPoolError MemPool::free_err(void *block) {
    if (!block) {
        return MEMPOOL_ERR_INVALID_PTR;
    }

    sync::IrqSpinLockGuard lock(mempool_lock_);

    size_t i = 0;
    size_t offset = 0;
    size_t block_idx = 0;
    if (!find_owner_pool(block, i, offset, block_idx)) {
        return MEMPOOL_ERR_INVALID_PTR;
    }
    auto &pool = pools_[i];
    ENSURE(offset % pool.block_size == 0);
    ENSURE(block_idx < pool.block_count);
    // Pinned blocks stay allocated (see MemPool::free).
    if (pool.is_block_pinned(block_idx))
        return MEMPOOL_ERR_OK;
    push_block_locked(i, static_cast<uint8_t *>(block), block_idx);
    return MEMPOOL_ERR_OK;
}

MemPoolError MemPool::reserve(size_t pool_idx, size_t count) {
    // Issue #638 INV-R2: reserve is a *removal*, not a flag edit.
    // pop_block_locked unlinks the head, clears freed, decrements
    // free_count and validates INV-R1 via its ENSUREs; the block is then
    // pinned, so the pinned set and the chain stay disjoint. first_free and
    // embedded next words are written only by pop/push/restore (+ init at
    // setup). Reservation is not an allocation: intentionally not
    // track_mempool_alloc-counted, so snapshot_restore stays zero-delta.
    // Reservation order follows free-list order, not index order, and is
    // unspecified. Pre-fix index scan left pinned-but-still-chain-linked
    // blocks (!freed && pinned, reachable via stale next pointers) that
    // tripped the pop ENSURE at mempool.cpp:179 (P179).
    sync::IrqSpinLockGuard lock(mempool_lock_);
    if (pool_idx >= POOL_COUNT)
        return MEMPOOL_ERR_OOM;
    auto &pool = pools_[pool_idx];
    if (count > pool.free_count)
        return MEMPOOL_ERR_OOM;
    for (size_t k = 0; k < count; ++k) {
        pool.set_block_pinned(pop_block_locked(pool_idx));
    }
    return MEMPOOL_ERR_OK;
}

} // namespace kernel
