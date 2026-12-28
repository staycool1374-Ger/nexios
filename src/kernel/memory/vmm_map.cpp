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

#include <kernel/memory/vmm.hpp>
#include <kernel/memory/vmm_path.hpp> // issue #347 Slice D
#include <kernel/memory/vmm_internal.hpp> // issue #363 shared TU internals
#include <kernel/memory/pmm.hpp>
#include <kernel/cap/frame.hpp>
#include <kernel/cap/mmio.hpp>
#include <kernel/cap/vspace_map.hpp>
#include <kernel/cap/carve_binding.hpp>
#include <kernel/arch/pci.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/arch/io.hpp>
#include <constants.hpp>
#include <kernel/arch/page_table.hpp>
#include <assert.hpp>
#include <kernel/memory/vmm_errors.hpp>
#include <kernel/arch/qemu_debugcon.hpp>

namespace kernel {

namespace {

/// @brief Issue #789 (INV-RECLAIM-1(f)): preallocated user windows whose
///        page-table spines must never be reclaimed by unmap, so later
///        user-frame maps never grow tables inside a test isolation
///        window.  Bounded static table; the entry is registered at
///        preallocate_user_window() time.
struct PreallocWindow {
    uint64_t pml4_phys;
    uint64_t base_va;
    uint64_t end_va;
};
constexpr size_t kPreallocWindowMax = 32;
PreallocWindow s_prealloc_windows[kPreallocWindowMax] = {};
size_t s_prealloc_window_count = 0;
/// Fail-closed overflow latch: if the exemption table ever fills, reclaim
/// stops entirely instead of risking a preallocated spine free.
bool s_prealloc_window_overflow = false;

bool is_prealloc_window(uint64_t pml4_phys, uint64_t virt_addr) {
    for (size_t i = 0; i < s_prealloc_window_count; ++i) {
        if (s_prealloc_windows[i].pml4_phys != pml4_phys) {
            continue;
        }
        if (virt_addr >= s_prealloc_windows[i].base_va &&
            virt_addr < s_prealloc_windows[i].end_va) {
            return true;
        }
    }
    return false;
}

void register_prealloc_window(uint64_t pml4_phys, uint64_t base_va,
                              uint64_t end_va) {
    // Exact match / same pml4 + same base merge: keep the widest range so
    // test_isolate's subset re-registration folds into the boot window.
    for (size_t i = 0; i < s_prealloc_window_count; ++i) {
        if (s_prealloc_windows[i].pml4_phys == pml4_phys &&
            s_prealloc_windows[i].base_va == base_va) {
            if (end_va > s_prealloc_windows[i].end_va) {
                s_prealloc_windows[i].end_va = end_va;
            }
            return;
        }
    }
    if (s_prealloc_window_count >= kPreallocWindowMax) {
        s_prealloc_window_overflow = true; // fail closed: no reclaim at all
        return;
    }
    s_prealloc_windows[s_prealloc_window_count].pml4_phys = pml4_phys;
    s_prealloc_windows[s_prealloc_window_count].base_va = base_va;
    s_prealloc_windows[s_prealloc_window_count].end_va = end_va;
    ++s_prealloc_window_count;
}

} // namespace

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
/// @brief Map a 4 KiB page in the kernel page table.
/// @param virt_addr Page-aligned virtual address.
/// @param phys_addr Page-aligned physical address.
/// @param user      If true, mark the page as user-accessible.
errors::VmmError VMM::map_page_try(uint64_t virt_addr, uint64_t phys_addr,
                                       bool user) {
    // Issue #378: shared index computation (levels + per-level indices
    // from the arch shims); the descend bodies below stay per-arch —
    // snapshot flags, split placement and ENSUREs are VMM policy (#363 P4).
    size_t idx[4] = {0, 0, 0, 0};
    vmm_arch_walk_indices(virt_addr, idx);
#if defined(CONFIG_ARCH_RISCV64)
    // Sv39 3-level page table walk
    auto *l0 = reinterpret_cast<uint64_t *>(arch::HHDM_OFFSET +
                                            (kernel_pml4_ & PAGE_TABLE_ADDR_MASK));

    // Issue #152: snapshot pairing for Sv39 (see arm_test_touch_flags).
    // No identity flag on riscv64: the boot identity map is dead at
    // runtime, so low-half maps arm nothing.
    // Allow kernel-space VAs when tests are active: the Sv39 L1
    // save/restore in the snapshot mechanism undoes any 2MB-block splits.
    warn_test_kernel_touch(idx[0] == kHhdmL0Idx, TestTouchWarn::kMapL1,
                           virt_addr, idx[0]);
    arm_test_touch_flags(idx[0] == kHhdmL0Idx, false);

    auto *l1 = get_table(l0, idx[0], true);
    if (!l1) [[unlikely]] {
        note_silent_drop_once("[MAP-DROP] l1 ", virt_addr);
        return errors::VMM_ERR_PAGE_ALLOC;
    }

    // If L1 entry is a 2MB block, split it into 512 4KB entries.
    if ((l1[idx[1]] & PAGE_PRESENT) &&
        vmm_arch_split_needed(l1[idx[1]])) {
        uint64_t new_l2_phys = PMM::alloc_page_table();
        if (!new_l2_phys) [[unlikely]] {
            note_silent_drop_once("[MAP-DROP] split ", virt_addr);
            return errors::VMM_ERR_PAGE_ALLOC;
        }
        auto *new_l2 =
            reinterpret_cast<uint64_t *>(arch::HHDM_OFFSET + new_l2_phys);
        // Arch split fill + link (issue #363 P2).
        vmm_arch_split_fill(new_l2, l1[idx[1]]);
        l1[idx[1]] = vmm_arch_table_link(new_l2_phys);
    }

    auto *l2 = get_table(l1, idx[1], true);
    if (!l2) [[unlikely]] {
        note_silent_drop_once("[MAP-DROP] l2 ", virt_addr);
        return errors::VMM_ERR_PAGE_ALLOC;
    }

    // Privilege-escalation backstop (issue #47 step-b1): never map
    // managed KERNEL RAM user-accessible. Managed = inside the PMM
    // allocatable window; device MMIO outside it (e.g. virtio near
    // 0x0a000000 while RAM starts at 0x40000000) is cap-gated, not
    // RAM, and must stay mappable. The old `phys < total_memory`
    // shape assumed RAM starts at 0 (x86-only truth).
    if (user && PMM::is_managed_page(phys_addr))
        ENSURE(PMM::is_user_page(phys_addr) &&
               "map_page: KERNEL page mapped as user-accessible");

    l2[idx[2]] = vmm_arch_encode_kernel_leaf(phys_addr, user);
    tlb_shootdown(virt_addr, 0, false);
    return errors::VMM_ERR_OK;
#else
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *pml4 = reinterpret_cast<uint64_t *>(arch::HHDM_OFFSET +
                                              (kernel_pml4_ & PAGE_TABLE_ADDR_MASK));

    // Allow kernel-space VAs when tests are active: PD save/restore in the
    // snapshot mechanism undoes any huge-page splits.  Boot-time calls (APIC
    // MMIO mapping, etc.) are still permitted as they run before snapshot.
    warn_test_kernel_touch(idx[0] >= arch::PML4_USER_COUNT,
                           TestTouchWarn::kMapPd, virt_addr, idx[0]);
    arm_test_touch_flags(idx[0] >= arch::PML4_USER_COUNT, false);
    // Low identity-map VAs (idx[0] 0, PD_IDENTITY phys 0x3000): a map_page
    // here splits a boot 2 MiB identity huge entry into a PT page.  Flag it so
    // snapshot_restore restores PD_IDENTITY (see arm_test_touch_flags).
    arm_test_touch_flags(false, idx[0] < arch::PML4_USER_COUNT);

    auto *pdpt = get_table(pml4, idx[0], true);
    if (!pdpt) [[unlikely]] {
        note_silent_drop_once("[MAP-DROP] pdpt ", virt_addr);
        return errors::VMM_ERR_PAGE_ALLOC;
    }
    auto *pd = get_table(pdpt, idx[1], true);
    if (!pd) [[unlikely]] {
        note_silent_drop_once("[MAP-DROP] pd ", virt_addr);
        return errors::VMM_ERR_PAGE_ALLOC;
    }

    // If the PD entry is a 2MB huge page, split it into 512 4KB entries
    // so we can map an individual 4KB page within it.
    if (vmm_arch_split_needed(pd[idx[2]])) {
        uint64_t new_pt_phys = PMM::alloc_page_table();
        if (!new_pt_phys) [[unlikely]] {
            note_silent_drop_once("[MAP-DROP] split ", virt_addr);
            return errors::VMM_ERR_PAGE_ALLOC;
        }
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        auto *new_pt =
            reinterpret_cast<uint64_t *>(arch::HHDM_OFFSET + new_pt_phys);
        // Arch split fill + link (issue #363 P2): huge-base decode, flag
        // preservation, and the 512-entry fill live in the per-arch TU.
        vmm_arch_split_fill(new_pt, pd[idx[2]]);
        pd[idx[2]] = vmm_arch_table_link(new_pt_phys);
    }

    auto *pt = get_table(pd, idx[2], true);
    if (!pt) [[unlikely]] {
        note_silent_drop_once("[MAP-DROP] pt ", virt_addr);
        return errors::VMM_ERR_PAGE_ALLOC;
    }

    // Privilege-escalation backstop (issue #47 step-b1): never map
    // managed KERNEL RAM user-accessible. Managed = inside the PMM
    // allocatable window; device MMIO outside it (e.g. virtio near
    // 0x0a000000 while RAM starts at 0x40000000) is cap-gated, not
    // RAM, and must stay mappable. The old `phys < total_memory`
    // shape assumed RAM starts at 0 (x86-only truth).
    if (user && PMM::is_managed_page(phys_addr))
        ENSURE(PMM::is_user_page(phys_addr) &&
               "map_page: KERNEL page mapped as user-accessible");

    pt[idx[3]] = vmm_arch_encode_kernel_leaf(phys_addr, user);
    tlb_shootdown(virt_addr, 0, false);
#endif
    return errors::VMM_ERR_OK;
}

errors::VmmError VMM::map_page_in_pml4_try(uint64_t virt_addr,
                                               uint64_t phys_addr, bool user,
                                               bool executable,
                                               uint64_t pml4_phys) {
    // Issue #378: shared index computation; descend bodies stay per-arch
    // (snapshot flags, split placement, #361 injector are VMM policy).
    size_t idx[4] = {0, 0, 0, 0};
    vmm_arch_walk_indices(virt_addr, idx);
#if defined(CONFIG_ARCH_RISCV64)
    // Sv39 3-level page table walk
    auto *l0 = reinterpret_cast<uint64_t *>(arch::HHDM_OFFSET +
                                            (pml4_phys & PAGE_TABLE_ADDR_MASK));

    // Issue #152 (mirrors #197 on x86_64): flag unconditionally — no warn
    // here (designated private-table API), but the target may be the
    // shared kernel table or share the HHDM L1 with it (riscv64 clones
    // copy L0[256..511] by value), so a split must arm the snapshot L1
    // rewind.  Without this, splits never trigger it and persist across
    // boundaries.  HHDM only (no live identity map on riscv64 — see
    // map_page note above).
    arm_test_touch_flags(idx[0] == kHhdmL0Idx, false);

    auto *l1 = get_table(l0, idx[0], true, true);
    if (!l1) [[unlikely]] {
        note_silent_drop_once("[MAP-DROP] l1 ", virt_addr);
        return errors::VMM_ERR_PAGE_ALLOC;
    }
    auto *l2 = get_table(l1, idx[1], true, true);
    if (!l2) [[unlikely]] {
        note_silent_drop_once("[MAP-DROP] l2 ", virt_addr);
        return errors::VMM_ERR_PAGE_ALLOC;
    }

    // Privilege-escalation backstop (issue #47 step-b1): never map
    // managed KERNEL RAM user-accessible. Managed = inside the PMM
    // allocatable window; device MMIO outside it (e.g. virtio near
    // 0x0a000000 while RAM starts at 0x40000000) is cap-gated, not
    // RAM, and must stay mappable. The old `phys < total_memory`
    // shape assumed RAM starts at 0 (x86-only truth).
    if (user && PMM::is_managed_page(phys_addr))
        ENSURE(PMM::is_user_page(phys_addr) &&
               "map_page_in_pml4: KERNEL page mapped as user-accessible");

    l2[idx[2]] = vmm_arch_encode_map_leaf(phys_addr, user, executable);
#else
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *pml4 = reinterpret_cast<uint64_t *>(arch::HHDM_OFFSET +
                                              (pml4_phys & PAGE_TABLE_ADDR_MASK));

    // Issue #197: mirror map_page's modified-flags (no warn here — this is
    // the designated private-table API, but the target may be the shared
    // kernel table or share PD pages with it, so flag unconditionally).
    // Without this, splits (e.g. test mb2 identity re-mapping) never
    // trigger the snapshot PD rewind and persist across boundaries.
    arm_test_touch_flags(idx[0] >= arch::PML4_USER_COUNT,
                         idx[0] < arch::PML4_USER_COUNT);

    auto *pdpt = get_table(pml4, idx[0], true, true);
    if (!pdpt) [[unlikely]] {
        note_silent_drop_once("[MAP-DROP] pdpt ", virt_addr);
        return errors::VMM_ERR_PAGE_ALLOC;
    }
    auto *pd = get_table(pdpt, idx[1], true, true);
    if (!pd) [[unlikely]] {
        note_silent_drop_once("[MAP-DROP] pd ", virt_addr);
        return errors::VMM_ERR_PAGE_ALLOC;
    }

    if (vmm_arch_split_needed(pd[idx[2]])) {
#if defined(CONFIG_DEBUG)
        if (VMM::test_maybe_fail_table_alloc()) // issue #361: injected fault
            return errors::VMM_ERR_PAGE_ALLOC;
#endif
        uint64_t new_pt_phys = PMM::alloc_user_page();
        if (!new_pt_phys) [[unlikely]] {
            note_silent_drop_once("[MAP-DROP] split ", virt_addr);
            return errors::VMM_ERR_PAGE_ALLOC;
        }
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        auto *new_pt =
            reinterpret_cast<uint64_t *>(arch::HHDM_OFFSET + new_pt_phys);
        // Arch split fill + link (issue #363 P2).
        vmm_arch_split_fill(new_pt, pd[idx[2]]);
        pd[idx[2]] = vmm_arch_table_link(new_pt_phys);
    }

    auto *pt = get_table(pd, idx[2], true, true);
    if (!pt) [[unlikely]] {
        note_silent_drop_once("[MAP-DROP] pt ", virt_addr);
        return errors::VMM_ERR_PAGE_ALLOC;
    }

    // Privilege-escalation backstop (issue #47 step-b1): never map
    // managed KERNEL RAM user-accessible. Managed = inside the PMM
    // allocatable window; device MMIO outside it (e.g. virtio near
    // 0x0a000000 while RAM starts at 0x40000000) is cap-gated, not
    // RAM, and must stay mappable. The old `phys < total_memory`
    // shape assumed RAM starts at 0 (x86-only truth).
    if (user && PMM::is_managed_page(phys_addr))
        ENSURE(PMM::is_user_page(phys_addr) &&
               "map_page_in_pml4: KERNEL page mapped as user-accessible");

    pt[idx[3]] = vmm_arch_encode_map_leaf(phys_addr, user, executable);
#endif
    // Issue #225: invalidate like every other map/unmap site in this
    // file. Harmless when these tables are not current (local INVLPG);
    // required when they are (present→present remaps would otherwise
    // serve stale TLB/PCID entries, globals included).
    tlb_shootdown(virt_addr, 0, false);
    return errors::VMM_ERR_OK;
}

uint64_t *VMM::pte_leaf_in_pml4(uint64_t virt_addr, uint64_t pml4_phys) {
    // Walk-only leaf lookup (private helper for the RO primitive +
    // inspector; mirrors the unmap walks with create=false).
    // Issue #378: one level-parameterized descend loop for both shapes
    // (3-level Sv39, 4-level x86_64/aarch64).  Per-level equivalence to
    // the pre-convergence branches: riscv guards L0/L1 with
    // is_table_entry (huge/block leaves are not ours); x86_64/aarch64
    // get_table returns nullptr on huge/block when create=false, and
    // level>=3 is_table_entry is defined false (vmm_clone.cpp), so the
    // uniform guards are no-ops there — bit-identical outcomes.
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *table = reinterpret_cast<uint64_t *>(arch::HHDM_OFFSET +
                                               (pml4_phys & PAGE_TABLE_ADDR_MASK));
    size_t idx[4] = {0, 0, 0, 0};
    vmm_arch_walk_indices(virt_addr, idx);
    const unsigned levels = vmm_arch_walk_levels();
    for (unsigned level = 0; level + 1 < levels; ++level) {
        // Table-or-leaf discrimination (issue #363 P2/P4): a present
        // leaf/block at a table level is not ours to descend.
        if (!VMM::is_table_entry(table[idx[level]], level))
            return nullptr;
        table = VMM::get_table(table, idx[level], false);
        if (!table)
            return nullptr;
    }
    if ((table[idx[levels - 1]] & VMM::PAGE_PRESENT) == 0)
        return nullptr;
    if (VMM::is_table_entry(table[idx[levels - 1]], levels - 1))
        return nullptr; // table pointer, not a leaf
    return &table[idx[levels - 1]];
}

// Issue #271 P0: shared read-only user-map primitive. Map RW first
// (identical table allocation to every other user map), then clear the
// write permission with the arch RO encoding. Tables under construction
// are never live, so no TLB window exists; the trailing flush mirrors
// every other map site (harmless when not current, required on remap).
void VMM::map_page_ro_in_pml4(uint64_t virt_addr, uint64_t phys_addr,
                              bool executable, uint64_t pml4_phys) {
    if ((virt_addr & (arch::PAGE_SIZE - 1)) != 0 ||
        (phys_addr & (arch::PAGE_SIZE - 1)) != 0) {
        return;
    }
    map_page_in_pml4(virt_addr, phys_addr, true, executable, pml4_phys);
    uint64_t *leaf = pte_leaf_in_pml4(virt_addr, pml4_phys);
    if (!leaf)
        return;
    // Arch RO encoding (issue #363 P2): aarch64 AP_RO, riscv W-clear,
    // x86_64 RW-clear (+NX when non-executable, idempotent here).
    *leaf = vmm_arch_encode_ro(*leaf, executable);
    tlb_shootdown(virt_addr, 0, false);
}

bool VMM::pte_is_ro_in_pml4(uint64_t virt_addr, uint64_t pml4_phys,
                            bool *executable_out) {
    uint64_t *leaf = pte_leaf_in_pml4(virt_addr, pml4_phys);
    if (!leaf)
        return false;
    return vmm_arch_leaf_is_ro(*leaf, executable_out);
}

// Issue #588: production writability pre-cert for the waitpid status slot.
// Walk-only (never allocates, no lock): every page covered by the window
// must resolve to a present, writable 4 KiB leaf.  pte_leaf_in_pml4 returns
// non-null only for present leaves and excludes huge/block entries
// (treated as not ours — fail closed); the per-arch RO decoder answers the
// writability question on all three arches.
bool VMM::user_write_window_writable(uint64_t virt_addr, uint64_t bytes,
                                     uint64_t pml4_phys) {
    if (bytes == 0)
        return false;
    if (bytes > USER_SPACE_LIMIT)
        return false;
    if (virt_addr + bytes < virt_addr)
        return false; // wrap: fail closed
    const uint64_t page_mask = arch::PAGE_SIZE - 1;
    const uint64_t first_page = virt_addr & ~page_mask;
    const uint64_t last_page = (virt_addr + bytes - 1) & ~page_mask;
    for (uint64_t page = first_page;; page += arch::PAGE_SIZE) {
        uint64_t *slot = pte_leaf_in_pml4(page, pml4_phys);
        if (slot == nullptr)
            return false;
        bool exec_dummy = false;
        if (vmm_arch_leaf_is_ro(*slot, &exec_dummy))
            return false;
        if (page == last_page)
            break;
    }
    return true;
}

/// @brief Test inspector: reports whether the mapped leaf is executable
///        per the arch NX encoding (walk-only, never allocates).
/// @param virt_addr Virtual address to inspect.
/// @param pml4_phys Physical address of the target PML4.
/// @return false when unmapped (or a huge/block entry, not ours).
bool VMM::pte_is_executable_in_pml4(uint64_t virt_addr, uint64_t pml4_phys) {
    uint64_t *leaf = pte_leaf_in_pml4(virt_addr, pml4_phys);
    if (!leaf) {
        return false;
    }
    return vmm_arch_leaf_is_executable(*leaf);
}

void VMM::remap_range_ro_in_pml4(uint64_t pml4_phys, uint64_t vaddr,
                                 uint64_t size, bool executable) {
    if (size == 0)
        return;
    const uint64_t mask = arch::PAGE_SIZE - 1;
    uint64_t base = vaddr & ~mask;
    if (vaddr + size < vaddr)
        return; // overflow: no-op
    uint64_t end = (vaddr + size + mask) & ~mask;
    if (end <= base)
        return;
    for (uint64_t va = base; va < end; va += arch::PAGE_SIZE) {
        uint64_t phys = virt_to_phys_in_pml4(va, pml4_phys);
        if (!phys)
            continue; // unmapped hole: skip
        map_page_ro_in_pml4(va, phys, executable, pml4_phys);
    }
}

void VMM::unmap_page_in_pml4(uint64_t virt_addr, uint64_t pml4_phys) {
    if ((virt_addr & (arch::PAGE_SIZE - 1)) != 0) {
        return;
    }
    // Issue #378: the descend is pte_leaf_in_pml4 (walk-only, same
    // guards, create=false) — zeroing a returned nullptr was already a
    // no-op clear, and clearing an already-zero leaf is idempotent, so
    // leaf+zero is exactly this walk+zero.  Per-level [UNMAP-DROP] notes
    // fold into one (no test observes the level suffix); the snapshot
    // flags below stay per-arch policy (#363 P4).
#if defined(CONFIG_ARCH_RISCV64)
    // Issue #152: no identity flag on riscv64 (dead boot map — see
    // map_page note above). Task-private low tables need no snapshot.
#else
    size_t idx[4] = {0, 0, 0, 0};
    vmm_arch_walk_indices(virt_addr, idx);
    // Issue #197: mirror unmap_page — flag low-VA surgery for the
    // PD_IDENTITY restore (see map_page_in_pml4 note above).
    arm_test_touch_flags(false, idx[0] < arch::PML4_USER_COUNT);
#endif
    uint64_t *leaf = pte_leaf_in_pml4(virt_addr, pml4_phys);
    if (!leaf) [[unlikely]] {
        note_silent_drop_once("[UNMAP-DROP] ", virt_addr);
    } else {
        *leaf = 0;
    }
    // Unconditional flush (issue #225): the pre-convergence walk flushed
    // whenever it reached the leaf parent, including absent-leaf clears.
    tlb_shootdown(virt_addr, 0, false);
    if (leaf != nullptr) {
        // Issue #789 (INV-RECLAIM-1): release now-empty user-half
        // intermediate page tables AFTER the leaf flush (INV-RECLAIM-3).
        // The helper owns every guard: kernel root / kernel-half index,
        // fully-empty table, PMM ownership + window, VSpaceMap link,
        // preallocated-window exemption; the root PML4 is never freed.
        reclaim_empty_user_tables(virt_addr, pml4_phys);
    }
}

void VMM::reclaim_empty_user_tables(uint64_t virt_addr, uint64_t pml4_phys) {
    // Issue #789 (INV-RECLAIM-1 (a)-(k)): walk back up the user-half
    // table chain recorded from the live root and free each now-empty,
    // PMM USER-owned, not-VSpace-linked intermediate table, zeroing its
    // parent entry before PMM::free_page.  Stops at the first table that
    // is not reclaimable (leak-safe, never panic).  Bounded, no alloc,
    // no logging, no lock other than the leaf PMM/VSpaceMap takes.
    if (pml4_phys == 0 || pml4_phys == get_kernel_pml4()) {
        return; // (a) kernel root and every kernel-half table untouched
    }
    if (cap::carve_root_is_activated(pml4_phys)) {
        return; // (k) carved-VSpace root: table caps own the pages
    }
    if (s_prealloc_window_overflow ||
        is_prealloc_window(pml4_phys, virt_addr)) {
        return; // (f) preallocated window spines exempt / overflow fail-closed
    }
    size_t idx[4] = {0, 0, 0, 0};
    vmm_arch_walk_indices(virt_addr, idx);
    if (idx[0] >= arch::PML4_USER_COUNT) {
        return; // (b) user-half root index only
    }
    const unsigned levels = vmm_arch_walk_levels();
    if (levels < 2u || levels > 4u) {
        return;
    }
    uint64_t *entry_ptr[4] = {nullptr, nullptr, nullptr, nullptr};
    uint64_t *table_ptr[4] = {nullptr, nullptr, nullptr, nullptr};
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    table_ptr[0] = reinterpret_cast<uint64_t *>(
        arch::HHDM_OFFSET + (pml4_phys & PAGE_TABLE_ADDR_MASK));
    // Descend create=false recording the parent entry pointers (c)/(g).
    for (unsigned level = 0; level + 1 < levels; ++level) {
        const uint64_t entry = table_ptr[level][idx[level]];
        if ((entry & PAGE_PRESENT) == 0) {
            return;
        }
        if (!is_table_entry(entry, level)) {
            return; // huge/block leaf: not a table chain
        }
        const uint64_t child = vmm_arch_table_child(entry);
        if (child == 0 || !PMM::is_managed_page(child) ||
            !PMM::is_allocated(child)) {
            return;
        }
        entry_ptr[level] = &table_ptr[level][idx[level]];
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        table_ptr[level + 1] =
            reinterpret_cast<uint64_t *>(arch::HHDM_OFFSET + child);
    }
    // Upward reclaim: (c) table fully empty, (d) managed + user-owned,
    // (e) not a carved VSpace table cap, (h) unlink before free, (i) root
    // (table_ptr[0]) is never touched, (j) stop on the first refusal.
    for (int lvl = static_cast<int>(levels) - 1; lvl >= 1; --lvl) {
        bool empty = true;
        for (size_t i = 0; i < PAGE_TABLE_ENTRIES; ++i) {
            if (table_ptr[lvl][i] != 0) {
                empty = false;
                break;
            }
        }
        if (!empty) {
            return;
        }
        const uint64_t table_phys = vmm_arch_table_child(*entry_ptr[lvl - 1]);
        if (!PMM::is_managed_page(table_phys) ||
            !PMM::is_user_page(table_phys)) {
            return;
        }
        if (cap::VSpaceMap::is_linked(table_phys)) {
            return;
        }
        *entry_ptr[lvl - 1] = 0;
        PMM::free_page(table_phys);
    }
}

errors::VmmError VMM::preallocate_user_window(uint64_t pml4_phys,
                                              uint64_t base_va,
                                              uint64_t region_count,
                                              uint64_t region_size) {
    if (pml4_phys == 0 || region_count == 0 ||
        region_size < arch::PAGE_SIZE || (region_size & (arch::PAGE_SIZE - 1)) != 0 ||
        base_va + region_count * region_size < base_va) {
        return errors::VMM_ERR_INVALID_ADDR;
    }
    // Issue #789 (INV-RECLAIM-1(f)): register the window BEFORE the
    // create loop so an OOM-partial spine is exempt too (fail-closed).
    register_prealloc_window(pml4_phys, base_va,
                             base_va + region_count * region_size);
    const unsigned levels = vmm_arch_walk_levels();
    for (uint64_t r = 0; r < region_count; ++r) {
        const uint64_t va = base_va + r * region_size;
        size_t idx[4] = {0, 0, 0, 0};
        vmm_arch_walk_indices(va, idx);
        uint64_t *table = reinterpret_cast<uint64_t *>(
            arch::HHDM_OFFSET + (pml4_phys & PAGE_TABLE_ADDR_MASK));
        // Descend/create through the levels above the leaf table: each
        // get_table call returns the child table and links it in place.
        for (unsigned level = 0; level + 1 < levels; ++level) {
            table = get_table(table, idx[level], true, true);
            if (table == nullptr) {
                return errors::VMM_ERR_PAGE_ALLOC;
            }
        }
    }
    return errors::VMM_ERR_OK;
}

errors::VmmError VMM::unmap_page_in_pml4_err(uint64_t virt_addr,
                                             uint64_t pml4_phys) {
    if ((virt_addr & (arch::PAGE_SIZE - 1)) != 0) {
        return errors::VMM_ERR_INVALID_ADDR;
    }
    // Presence probe (issue #366 Q2b): pte_leaf excludes missing tables,
    // clear leaves, and huge/block entries — all NOT_MAPPED, never
    // cleared.  The void twin below owns the test-touch arm side effects,
    // which only fire for actually-present leaves.
    if (pte_leaf_in_pml4(virt_addr, pml4_phys) == nullptr) {
        return errors::VMM_ERR_NOT_MAPPED;
    }
    unmap_page_in_pml4(virt_addr, pml4_phys);
    return errors::VMM_ERR_OK;
}

size_t VMM::enumerate_user_regions(uint64_t root_phys, UserRegion *out,
                                   size_t max_out) noexcept {
    // Issue #564, F11 Stage C: bounded, allocation-free, read-only walk
    // of the user half.  Zero side effects: no allocation, no store, no
    // lock, no flush.  Permissions decode only through the per-arch
    // codecs (LEARNINGS #363); the merged kernel half is skipped, never
    // enumerated.  Present-table descent only, so the walk is bounded by
    // mapped memory; recursion depth is at most the walk depth (4).
    if (root_phys == 0 || out == nullptr || max_out == 0)
        return 0;
    const unsigned levels = vmm_arch_walk_levels();
    if (levels != 3 && levels != 4)
        return 0;
    size_t total = 0;  // regions found (may exceed max_out)
    size_t filled = 0; // regions written to out
    bool have_run = false;
    UserRegion run{};
    auto flush_run = [&]() {
        if (!have_run)
            return;
        if (filled < max_out)
            out[filled] = run;
        ++filled;
        ++total;
        have_run = false;
    };
    auto emit_leaf = [&](uint64_t va, uint64_t bytes, uint64_t entry) {
        if ((entry & PAGE_USER) == 0)
            return; // kernel-owned (merge/shared) — never enumerated
        bool exec_probe = false;
        const bool read_only = vmm_arch_leaf_is_ro(entry, &exec_probe);
        const bool writable = !read_only;
        // pte_is_ro contract: executable_out is written ONLY when the
        // leaf is RO — RW executability needs the NX-codec probe.
        const bool executable =
            read_only ? exec_probe : vmm_arch_leaf_is_executable(entry);
        if (have_run && run.va + run.bytes == va &&
            run.executable == executable && run.writable == writable &&
            run.bytes + bytes >= run.bytes) {
            run.bytes += bytes; // coalesce contiguous identical perms
            return;
        }
        flush_run();
        run.va = va;
        run.bytes = bytes;
        run.executable = executable;
        run.writable = writable;
        have_run = true;
    };
    auto walk = [&](auto &&self, uint64_t table_phys, unsigned depth,
                    uint64_t base_va) -> void {
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        const auto *table = reinterpret_cast<const uint64_t *>(
            arch::HHDM_OFFSET + (table_phys & PAGE_TABLE_ADDR_MASK));
        const uint64_t level_bytes = 1ULL << (12 + 9 * (levels - 1u - depth));
        const size_t span =
            (depth == 0) ? arch::PML4_USER_COUNT : PAGE_TABLE_ENTRIES;
        const bool last_level = (depth == levels - 1u);
        for (size_t entry_idx = 0; entry_idx < span; ++entry_idx) {
            const uint64_t entry = table[entry_idx];
            if (entry == 0)
                continue;
            const uint64_t entry_va = base_va + entry_idx * level_bytes;
            if (!last_level && is_table_entry(entry, depth)) {
                self(self, vmm_arch_table_child(entry), depth + 1u,
                     entry_va);
                continue;
            }
            // Leaf (or block) at any depth: one region of level size.
            // A table pointer stranded at the leaf level is a reserved
            // encoding — never mapped by any in-tree path — so skip it
            // rather than enumerating a bogus region.
            if (last_level && is_table_entry(entry, depth))
                continue;
            emit_leaf(entry_va, level_bytes, entry);
        }
    };
    walk(walk, root_phys & PAGE_TABLE_ADDR_MASK, 0, 0);
    flush_run();
    return total;
}


} // namespace kernel
