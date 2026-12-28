/*
 * NexIOS RTOS — Development Roadmap / Kernel Core
 * Copyright (C) 2026 Arnold Hasshold
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 3, as
 * published by the Free Software Foundation.
 */

/// @file test_acpi_parse.cpp
/// @brief ACPI/DMAR discovery tests (milestone v0.4.3 issue #113).
///        The parser internals (RSDP/RSDT/XSDT walkers) live in an
///        anonymous namespace and read boot-firmware physical memory, so
///        the externally drivable contract is the scan_dmar() result
///        envelope: fail-closed absence on machines without a DMAR,
///        sane unit geometry on machines with one (q35 iommu_live
///        variant — the DMAR-positive assertions additionally live in
///        test_iommu_live.cpp), purity across calls, and the DmarInfo
///        default-initialisation contract.

#if defined(CONFIG_ARCH_X86_64)
#include <test.hpp>
#include <logger.hpp>
#include <kernel/arch/x86_64/acpi.hpp>
#include <kernel/arch/page_table.hpp>
#include <kernel/memory/pmm.hpp>
#include <kernel/memory/vmm.hpp>
#include <kernel/multiboot2.hpp>

using namespace kernel;

namespace {

/// @brief The scan_dmar() parser walks the Multiboot2 info structure via
/// raw physical VAs — a mapping that exists at boot (boot identity map)
/// but is NOT part of the restored test-context page tables.  This helper
/// re-establishes the identity mapping for the info structure (bounded by
/// its own total_size, capped), verifies every page landed, and returns
/// true when the structure is readable again.  Pages are recorded so the
/// caller can drop the mapping afterwards.
constexpr uint64_t MB2_MAP_CAP = 256ULL * 1024ULL;
// Maximum tag-structure pages recorded (issue #180: hard bound so the
// table cannot overflow on corrupt total_size).
constexpr size_t MB2_MAP_MAX_PAGES = 64;

/// @brief Drops the identity mapping re-established by ensure_mb2_readable
/// (same active-PML4 walk the mapping used).
void drop_mb2_mapping(const uint64_t *mapped_pages, size_t count);

/// @brief A first-touch split of a huge identity PD entry: the entry slot
///        and the huge value it held before the split.
struct Mb2Split {
    uint64_t *slot;
    uint64_t saved;
};
constexpr size_t MB2_SPLIT_MAX = 8;
Mb2Split mb2_splits[MB2_SPLIT_MAX] = {};
size_t mb2_split_count = 0;

/// @brief #775: intermediate tables allocated by map_page_in_pml4 in the
///        test task's private active PML4 (excluding huge splits already
///        tracked by mb2_splits).
struct Mb2AllocTable {
    uint64_t *slot;
    uint64_t before;
    uint64_t after;
};
Mb2AllocTable mb2_alloc_tables[8] = {};
size_t mb2_alloc_table_count = 0;
void note_mb2_table(uint64_t *slot, uint64_t before, uint64_t after) {
    if ((after & 1ULL) && after != before &&
        !(before & (1ULL << 7)) && !(after & (1ULL << 7)) &&
        mb2_alloc_table_count < 8)
        mb2_alloc_tables[mb2_alloc_table_count++] = {slot, before, after};
}

/// @brief PD entry for @p va in @p pml4 (low identity map), or nullptr
///        when a level above is absent (no split can happen there).
uint64_t *identity_pd_entry(uint64_t va, uint64_t pml4) {
    auto *p4 =
        reinterpret_cast<uint64_t *>(arch::HHDM_OFFSET + (pml4 & ~0xFFFULL));
    if (!(p4[0] & 1ULL) || (p4[0] & (1ULL << 7)))
        return nullptr;
    auto *p3 =
        reinterpret_cast<uint64_t *>(arch::HHDM_OFFSET + (p4[0] & ~0xFFFULL));
    if (!(p3[0] & 1ULL) || (p3[0] & (1ULL << 7)))
        return nullptr;
    auto *pd =
        reinterpret_cast<uint64_t *>(arch::HHDM_OFFSET + (p3[0] & ~0xFFFULL));
    return &pd[(va >> 21) & 0x1FFULL];
}

/// @brief Records a huge PD entry that the next map_page_in_pml4 will split.
void note_mb2_split(uint64_t va, uint64_t pml4) {
    uint64_t *slot = identity_pd_entry(va, pml4);
    if (slot == nullptr || !(*slot & (1ULL << 7)))
        return;
    for (size_t i = 0; i < mb2_split_count; ++i) {
        if (mb2_splits[i].slot == slot)
            return;
    }
    if (mb2_split_count >= MB2_SPLIT_MAX)
        return;
    mb2_splits[mb2_split_count].slot = slot;
    mb2_splits[mb2_split_count].saved = *slot;
    ++mb2_split_count;
}

bool ensure_mb2_readable(uint64_t *mapped_pages_out, size_t *count_out) {
    *count_out = 0;
    if (multiboot_magic != 0x36D76289 || multiboot_info_ptr == 0)
        return false;
    // Map into the ACTIVE page table (a test task runs on its own private
    // kernel-half PML4 — the boot-time kernel_pml4_ target of map_page is
    // not the table the CPU is walking here).
    uint64_t active_pml4 = VMM::current_pml4();
    uint64_t base_page = multiboot_info_ptr & ~0xFFFULL;
    note_mb2_split(base_page, active_pml4);
#if defined(CONFIG_ARCH_X86_64)
    auto *pml4p = reinterpret_cast<uint64_t *>(
        arch::HHDM_OFFSET + (active_pml4 & ~0xFFFULL));
    size_t i0 = (base_page >> 39) & 0x1FF;
    size_t i1 = (base_page >> 30) & 0x1FF;
    size_t i2 = (base_page >> 21) & 0x1FF;
    uint64_t e0 = pml4p[i0];
    uint64_t e1 = (e0 & 1ULL) ? reinterpret_cast<uint64_t *>(
        arch::HHDM_OFFSET + (e0 & ~0xFFFULL))[i1] : 0;
    uint64_t e2 = (e1 & 1ULL) ? reinterpret_cast<uint64_t *>(
        arch::HHDM_OFFSET + (e1 & ~0xFFFULL))[i2] : 0;
#endif
    VMM::map_page_in_pml4(base_page, base_page, false, false, active_pml4);
#if defined(CONFIG_ARCH_X86_64)
    uint64_t n0 = pml4p[i0];
    note_mb2_table(&pml4p[i0], e0, n0);
    if (n0 & 1ULL) {
        auto *pdptp = reinterpret_cast<uint64_t *>(
            arch::HHDM_OFFSET + (n0 & ~0xFFFULL));
        uint64_t n1 = pdptp[i1];
        note_mb2_table(&pdptp[i1], e1, n1);
        if (n1 & 1ULL) {
            auto *pdp = reinterpret_cast<uint64_t *>(
                arch::HHDM_OFFSET + (n1 & ~0xFFFULL));
            note_mb2_table(&pdp[i2], e2, pdp[i2]);
        }
    }
#endif
    uint64_t pt = VMM::virt_to_phys_in_pml4(base_page, active_pml4);
    if (pt != base_page)
        return false; // mapping did not take — leave nothing behind
    mapped_pages_out[(*count_out)++] = base_page;
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *info = reinterpret_cast<const volatile Multiboot2Info *>(
        multiboot_info_ptr);
    uint64_t total_size = info->total_size;
    if (total_size == 0 || total_size > MB2_MAP_CAP)
        return false;
    uint64_t end_va = multiboot_info_ptr + total_size;
    uint64_t end_page = (end_va + 0xFFFULL) & ~0xFFFULL;
    for (uint64_t page = base_page + 0x1000ULL; page < end_page;
         page += 0x1000ULL) {
        // Issue #180: bound the table and unwind on failure — the old
        // code leaked already-mapped pages on the check-failure path.
        if (*count_out >= MB2_MAP_MAX_PAGES) {
            drop_mb2_mapping(mapped_pages_out, *count_out);
            *count_out = 0;
            return false;
        }
        note_mb2_split(page, active_pml4);
        VMM::map_page_in_pml4(page, page, false, false, active_pml4);
        uint64_t check = VMM::virt_to_phys_in_pml4(page, active_pml4);
        if (check != page) {
            drop_mb2_mapping(mapped_pages_out, *count_out);
            *count_out = 0;
            return false;
        }
        mapped_pages_out[(*count_out)++] = page;
    }
    return true;
}

/// @brief Drops the identity mapping re-established by ensure_mb2_readable
/// (same active-PML4 walk the mapping used).
/// @note Issue #180: uses the canonical VMM::unmap_page_in_pml4 (leaf
///       clear + TLB flush).
/// @note Issue #731: a first-touch split of a huge PD entry (recorded by
///       note_mb2_split) is undone HERE: the huge entry is written back and
///       the split PT page is returned to the PMM.  Previously it stayed in
///       place "by design", but the ResourceTracker check runs BEFORE
///       snapshot_restore rewinds the PD, so every split was reported as a
///       permanent PMM +1 leak on the acpi_parse tests.  The active table is
///       this test task's private kernel-half PML4 and the entry was huge
///       before we touched it, so the split PT is exclusively ours.
void drop_mb2_mapping(const uint64_t *mapped_pages, size_t count) {
    if (count == 0)
        return;
    uint64_t active_pml4 = VMM::current_pml4();
    for (size_t i = 0; i < count; ++i)
        VMM::unmap_page_in_pml4(mapped_pages[i], active_pml4);
    for (size_t i = 0; i < mb2_split_count; ++i) {
        uint64_t *slot = mb2_splits[i].slot;
        // Restore only when the live entry is still the split table.
        if ((*slot & 1ULL) && !(*slot & (1ULL << 7))) {
            PMM::free_page(*slot & ~0xFFFULL);
            *slot = mb2_splits[i].saved;
        }
    }
#if defined(CONFIG_ARCH_X86_64)
    // #775 + #789: the recorded tables were allocated top-down by
    // map_page_in_pml4 (shallowest new link first). With #789 empty-table
    // reclaim, unmap_page_in_pml4 above may already have freed the chain
    // and cleared the shallowest link, so dereferencing the recorded slots
    // blind would read freed pages. Validate only reachable slots top-down
    // (entry i's slot must live in the table linked by entry i-1 and that
    // link must still match the recorded after value), then unlink/free
    // the verified prefix deepest-first. Pre-fix: every link present ->
    // same manual unlink/free as before; post-fix: first link already
    // cleared -> nothing to do (tables were reclaimed, tracker neutral).
    // The record is reset on every path.
    size_t verified = 0;
    for (size_t i = 0; i < mb2_alloc_table_count; ++i) {
        auto &e = mb2_alloc_tables[i];
        if (i > 0) {
            const uint64_t prev_table_phys =
                mb2_alloc_tables[i - 1].after & ~0xFFFULL;
            const uint64_t slot_phys =
                (reinterpret_cast<uint64_t>(e.slot) - arch::HHDM_OFFSET) &
                ~0xFFFULL;
            if (slot_phys != prev_table_phys)
                break;
        }
        if (!(*e.slot & 1ULL) ||
            (*e.slot & ~0xFFFULL) != (e.after & ~0xFFFULL))
            break;
        ++verified;
    }
    for (size_t i = verified; i > 0; --i) {
        auto &e = mb2_alloc_tables[i - 1];
        *e.slot = e.before;
        PMM::free_page(e.after & ~0xFFFULL);
    }
    mb2_alloc_table_count = 0;
#endif
    if (mb2_split_count != 0)
        arch::ArchPageTable::tlb_flush_all();
    mb2_split_count = 0;
}

} // namespace

// Runmode: kernel
// Testidea: The DmarInfo contract is pure data with safe defaults: a
// default-constructed result reports not-found and NOT malformed, with a
// zeroed unit (no base, no segment, no include-pci-all) — any consumer
// can act on the fields without extra gating.
// Input: Default-constructed dmar::DmarInfo.
// Expect: found == false, malformed == false, unit.present == false,
//         unit.base_phys == 0, unit.segment == 0,
//         unit.include_pci_all == false.
// Depends: kernel::iommu::acpi, dmar.hpp
JARVIS_TEST(acpi_parse_info_default_contract, "PRE: iocd | POST: none") {
    iommu::dmar::DmarInfo info{};
    JARVIS_ASSERT(!info.found);
    JARVIS_ASSERT(!info.malformed);
    JARVIS_ASSERT(!info.unit.present);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(0), info.unit.base_phys);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(0),
                     static_cast<uint64_t>(info.unit.segment));
    JARVIS_ASSERT(!info.unit.include_pci_all);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: scan_dmar on the RUNNING machine is fail-closed: absence of a
// DMAR is reported as not-found WITHOUT the malformed flag (only a
// present-but-broken table may set malformed).  The parser reads the
// Multiboot2 info via raw physical VAs, so the test first re-establishes
// the boot identity mapping for the info structure (bounded by its own
// total_size) and drops it afterwards — boot firmware data must never be
// dereferenced through an unverified mapping.
// Input: scan_dmar() on the live firmware tables (pc: ACPI tags present,
//        no DMAR table; q35 iommu_live variant: real DMAR).
// Expect: Mapping of the info structure succeeds; if found: base_phys !=
//         0 && page-aligned && unit.present && !malformed.  If !found:
//         !malformed.  Identity mapping removed afterwards.
// Depends: kernel::iommu::acpi::scan_dmar, VMM, multiboot2 globals
JARVIS_TEST(acpi_parse_scan_fail_closed, "PRE: iocd | POST: none") {
    uint64_t mapped[64] = {};
    size_t count = 0;
    bool readable = ensure_mb2_readable(mapped, &count);
    if (readable) {
        iommu::dmar::DmarInfo info = iommu::acpi::scan_dmar();
        if (info.found) {
            bool aligned = (info.unit.base_phys & 0xFFFULL) == 0;
            JARVIS_ASSERT(info.unit.base_phys != 0);
            JARVIS_ASSERT(aligned);
            JARVIS_ASSERT(info.unit.present);
            JARVIS_ASSERT(!info.malformed);
        } else {
            JARVIS_ASSERT(!info.malformed);
        }
    }
    drop_mb2_mapping(mapped, count);
    JARVIS_ASSERT(readable);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: scan_dmar is pure — two consecutive scans return identical
// results (no hidden state mutation; the firmware tables are static).
// Input: scan_dmar() twice under the re-established boot-info mapping,
//        field-by-field comparison.
// Expect: found/malformed and all unit fields identical.
// Depends: kernel::iommu::acpi::scan_dmar, VMM, multiboot2 globals
JARVIS_TEST(acpi_parse_scan_is_pure, "PRE: iocd | POST: none") {
    uint64_t mapped[64] = {};
    size_t count = 0;
    bool readable = ensure_mb2_readable(mapped, &count);
    if (readable) {
        iommu::dmar::DmarInfo first = iommu::acpi::scan_dmar();
        iommu::dmar::DmarInfo second = iommu::acpi::scan_dmar();
        JARVIS_ASSERT_EQ(first.found, second.found);
        JARVIS_ASSERT_EQ(first.malformed, second.malformed);
        JARVIS_ASSERT_EQ(first.unit.present, second.unit.present);
        JARVIS_ASSERT_EQ(first.unit.base_phys, second.unit.base_phys);
        JARVIS_ASSERT_EQ(first.unit.segment, second.unit.segment);
            JARVIS_ASSERT_EQ(first.unit.include_pci_all,
                             second.unit.include_pci_all);
    }
    drop_mb2_mapping(mapped, count);
    JARVIS_ASSERT(readable);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: mb2_find_tag is bounded on corrupt tag streams (issue #180):
//           a non-terminal tag reporting size 0 used to stall the walk
//           forever (`addr += (0+7)&~7` advances 0) with no panic text.
// Input: Crafted static tag stream [type=1,size=0][type=0,size=8] under
//        saved/restored live multiboot globals.
// Expect: Lookup of the absent type returns 0 promptly; lookup of the
//         present type still finds it (no over-rejection).
// Depends: kernel::mb2_find_tag
JARVIS_TEST(mb2_tag_zero_size_bounded, "PRE: none | POST: none") {
    uint64_t saved_magic = multiboot_magic;
    uint64_t saved_ptr = multiboot_info_ptr;
    alignas(8) static uint32_t fake_words[6] = {24, 0, 1, 0, 0, 8};
    multiboot_magic = 0x36D76289;
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    multiboot_info_ptr = reinterpret_cast<uint64_t>(&fake_words[0]);
    // Zero-size lookup first: pre-fix this never returns (hangs the class).
    uint64_t hit_zero = mb2_find_tag(15);
    uint64_t hit_valid = mb2_find_tag(1);
    multiboot_magic = saved_magic;
    multiboot_info_ptr = saved_ptr;
    JARVIS_ASSERT_EQ(0ULL, hit_zero);
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    JARVIS_ASSERT_EQ(reinterpret_cast<uint64_t>(&fake_words[0]) + 8,
                     hit_valid);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Repeated ensure/scan/drop cycles are stable (issue #180):
//           exercises the exact failing shape (back-to-back scans under a
//           re-established mapping) several times in one test.
// Input: ensure_mb2_readable once, scan_dmar() 4x with field comparison,
//        drop_mb2_mapping.
// Expect: readable every time; all scans agree field-by-field.
// Depends: kernel::iommu::acpi::scan_dmar
JARVIS_TEST(acpi_scan_repeat_stable, "PRE: iocd | POST: none") {
    uint64_t mapped[64] = {};
    size_t count = 0;
    bool readable = ensure_mb2_readable(mapped, &count);
    if (readable) {
        iommu::dmar::DmarInfo first = iommu::acpi::scan_dmar();
        for (size_t idx = 0; idx < 3; ++idx) {
            iommu::dmar::DmarInfo cur = iommu::acpi::scan_dmar();
            JARVIS_ASSERT_EQ(first.found, cur.found);
            JARVIS_ASSERT_EQ(first.malformed, cur.malformed);
            JARVIS_ASSERT_EQ(first.unit.present, cur.unit.present);
            JARVIS_ASSERT_EQ(first.unit.base_phys, cur.unit.base_phys);
            JARVIS_ASSERT_EQ(first.unit.segment, cur.unit.segment);
            JARVIS_ASSERT_EQ(first.unit.include_pci_all,
                             cur.unit.include_pci_all);
        }
    }
    drop_mb2_mapping(mapped, count);
    JARVIS_ASSERT(readable);
    JARVIS_TEST_PASS();
}

void register_acpi_parse_tests() {
    Logger::info("Registering acpi parse tests");
    JARVIS_REGISTER_TEST(acpi_parse_info_default_contract);
    JARVIS_REGISTER_TEST(acpi_parse_scan_fail_closed);
    JARVIS_REGISTER_TEST(acpi_parse_scan_is_pure);
    JARVIS_REGISTER_TEST(mb2_tag_zero_size_bounded);
    JARVIS_REGISTER_TEST(acpi_scan_repeat_stable);
}
#endif // CONFIG_ARCH_X86_64
