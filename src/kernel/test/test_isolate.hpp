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

/// @file test_isolate.hpp
/// @brief Test isolation snapshot/restore helpers.

#pragma once

#include <types.hpp>
#include <kernel/test/resource_tracker.hpp>

namespace kernel {
struct TaskControlBlock; // fwd for the issue #704 test hooks
}

namespace kernel::test {

bool snapshot_create();
/// @brief Restores the snapshot and returns the ResourceTracker zero-delta
///        verdict (#775): true when no snapshot existed or the check passed.
bool snapshot_restore(const char *test_name = nullptr);
void snapshot_destroy();

/// @brief DEBUG watchdog: true when the snapshot buffer's canary region has
///        been overwritten by a stray write since the last snapshot_create.
///        Polled by on_tick() / context-switch epilogue (CONFIG_DEBUG) so a
///        corrupting write is detected within one tick instead of at the next
///        snapshot_restore boundary.  Read-only; never mutates snapshot state.
bool snapshot_canary_corrupted();

/// @brief True while a test-isolation snapshot exists (snapshot_create()
///        succeeded and snapshot_destroy() has not yet run).  Lets a test
///        distinguish "running under the isolation harness" from a bare
///        invocation where snapshot/restore is disabled.
bool snapshot_is_active();

/// @brief Issue #321: number of tasks whose message inbox was NON-EMPTY at the
///        last snapshot_create().  The suite boot path settles every inbox
///        before the snapshot (IPC-quiescence), so this is expected to be 0;
///        a non-zero value means an in-flight message was captured and will be
///        replayed on every snapshot_restore (duplicate IPC delivery).
uint64_t snapshot_baseline_nonempty_inbox_count();

/// @brief Issue #704 test hook: true when @p t was quarantined by the last
///        snapshot_restore() - a foreign live task the boundary kept whole
///        (TCB block, kstack slot, stack frames, private page tables) and
///        re-admitted to the restored registry instead of rewinding it.
///        Evaluated against the current cycle's admission set, so a test can
///        assert quarantine at one boundary and roll-back at the next.
/// @param t Task pointer (may be stale after the restore; only compared).
/// @note Membership query only - it does NOT evaluate the admission gate.
///       For "would the gate admit this shape, and why not" use the
///       reference overloads below (issue #720).
bool snapshot_foreign_admissible(const TaskControlBlock *t);

/// @brief Issue #720 test hook: would the Pass-F foreign-task admission gate
///        (freeze_foreign_tasks, gates G1..G12 + Row P) admit @p t, and if
///        not, which row/gate rejects it first.  Uses the SAME classifier as
///        the gate; read-only - never mutates g_skip, g_exempt, TCB bytes or
///        pool/PMM state (the G11 skip-list check validates a stack-local
///        copy).  Row order is Z -> P -> S -> Q before G1..G12, so a
///        non-RUNNING TCB classifies as a row, not a gate.
/// @param t Valid task (magic == TCB_MAGIC) to classify.
/// @param reason Out-param (may be null): set to nullptr on admission, else a
///        static-lifetime label ("row Z reaped", "row S not executing",
///        kRowPReason, "G2 user task", ...).  Hook-only row labels are not
///        gate panic strings.
/// @return true when the gate would admit the shape.
/// @note Test-task context only; must not be called from ISR context or with
///       mempool_lock_ held (the G11 validation takes it briefly).
bool snapshot_foreign_admissible(const TaskControlBlock &t,
                                 const char **reason);

/// @brief Issue #720 test hook: the G12 capacity row with explicit counts,
///        so a test can reach it without filling the live task set.  Same
///        classifier and purity rules as the reference overload; the guarded
///        form is overflow-safe for arbitrary input.
bool snapshot_foreign_admissible_for_capacity_test(
    const TaskControlBlock &t, const char **reason, uint64_t captured_count,
    uint64_t exempt_count);

/// @brief Issue #704 test hook: number of foreign live tasks quarantined by
///        the last snapshot_restore().
uint64_t snapshot_foreign_quarantined_count();

/// @brief Issue #705 test hook: mark a physical frame as "taken over after
///        the snapshot" for the next sweep (skip bitmap + bounded list).
///        Resets the set first - the sweep state is per-boundary, so a mark
///        never inherits entries from an earlier snapshot_restore().
///        No-op beyond the bitmap capacity.
void snapshot_mark_taken_over_for_test(uint64_t page_index);

/// @brief Issue #705 test hook: run the taken-over-frame user-entry sweep on
///        @p pml4_phys exactly as snapshot_restore() does (x86_64; returns 0
///        elsewhere).  Returns the number of entries cleared.
uint64_t snapshot_sweep_user_entries_for_test(uint64_t pml4_phys);

/// @brief Terminate old daemon tasks and reload them from initrd.
///        Call AFTER snapshot_restore + snapshot_destroy to replace
///        corrupted page tables with fresh ones from initrd.
void reload_daemon_tasks();

/// @brief Run all tests from the generated registry, calling
/// setup/test/teardown
///        in sequence with snapshot isolation between each test.
void run_all_isolated_tests();

/// @brief Snapshot of the page-table pool state — survives PMM bitmap restore
///        so that kernel page-table pages (kstack window, VMM map_page)
///        remain valid across snapshot_restore cycles.
/// Max pool pages we can snapshot — must match CONFIG_PAGE_TABLE_POOL_SIZE
/// (default 4096).  bitmap/owner each need CONFIG_PAGE_TABLE_POOL_SIZE/8 bytes.
static constexpr size_t PT_POOL_SNAP_MAX_PAGES = 4096;

struct PtPoolSnapshot {
    uint64_t base;         ///< physical base (page_table_pool_start_)
    uint64_t size_pages;   ///< pool extent in pages

    bool     clean;         ///< known-good state after init
    bool     mapped;        ///< pages are live in kernel PML4/PD/PT
    bool     tainted;       ///< HW error (ECC, PCIe parity, etc.)
    bool     poisoned;      ///< buffer overflow / UAF detected in pool

    uint8_t  bitmap[PT_POOL_SNAP_MAX_PAGES / 8];  ///< covers pool bitmap
    uint8_t  owner[PT_POOL_SNAP_MAX_PAGES / 8];   ///< owner bitmap

    uint32_t generation;    ///< incremented per snapshot capture
    uint32_t refcount;      ///< tasks referencing this pool
    uint32_t crc32;         ///< integrity check over bitmap
    uint32_t _reserved[4];  ///< padding for forward compat
};

/// @brief Tracks whether any VFS syscall was invoked during the current test.
/// snapshot_restore() checks this flag to decide whether daemon tasks need
/// a full reload (VFS touched) or can be left running (VFS not touched).
/// Read/write via kernel::gs::get_vfs_touched() / mark_vfs_touched().

/// @brief Called by VFS syscall handlers to mark that VFS state was touched.
void mark_vfs_touched();

} // namespace kernel::test
