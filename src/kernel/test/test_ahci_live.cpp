/*
 * NexIOS RTOS — Development Roadmap / Kernel Core
 * Copyright (C) 2026 Arnold Hasshold
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 3, as
 * published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

/// @file test_ahci_live.cpp
/// @brief AHCI live variant checks (#476 S5-A): the in-kernel AhciDriver
///        retired with the legacy driver tree; block-srv owns the disk
///        behind the SDF row.  The q35+ICH9 QEMU variant (`ahci_live`
///        class) still proves the AHCI HBA is enumerated at boot and the
///        SDF block row publishes the shared FRAME backing window.

#include <test.hpp>
#include <logger.hpp>

using namespace kernel;

#if defined(CONFIG_ARCH_X86_64)
#include <kernel/arch/pci.hpp>
#include <kernel/task/boot_sdf.hpp>
#include <kernel/ipc/vfs_types.hpp>

// Runmode: kernel
// Testidea: The q35 ich9-ahci HBA is enumerated in the boot PCI scan.
// Input: arch::pci_find_device(0x01, 0x06) (mass storage / AHCI).
// Expect: device found with prog_if 0x01 and Intel vendor id.
// Depends: kernel/arch/pci.hpp boot scan cache
JARVIS_TEST(ahci_live_hba_present, "PRE: none | POST: none") {
    const arch::PciDeviceInfo *ahci =
        arch::pci_find_device(0x01, 0x06);
    JARVIS_ASSERT(ahci != nullptr);
    JARVIS_ASSERT_EQ(static_cast<uint16_t>(0x8086), ahci->vendor_id);
    JARVIS_ASSERT_EQ(static_cast<uint8_t>(0x01), ahci->prog_if);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: BAR5 (ABAR) is a valid non-zero MMIO region large enough
// for the AHCI GHC register page.
// Input: copy the scanned AHCI device info + arch::pci_parse_bars.
// Expect: bars[5] is memory type, address != 0, size >= 0x1000.
// Depends: kernel/arch/pci.hpp pci_parse_bars
JARVIS_TEST(ahci_live_bar5_geometry, "PRE: none | POST: none") {
    const arch::PciDeviceInfo *ahci =
        arch::pci_find_device(0x01, 0x06);
    JARVIS_ASSERT(ahci != nullptr);
    arch::PciDeviceInfo info = *ahci;
    arch::pci_parse_bars(info);
    const arch::PciBar &abar = info.bars[5];
    JARVIS_ASSERT(abar.address != 0);
    JARVIS_ASSERT(abar.size >= 0x1000ULL);
    JARVIS_ASSERT(abar.type != arch::PciBarType::IO);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: SDF BLOCK_SRV row always carries the BLOCK_SHARED FRAME cap
// first when the boot backing exists (degraded device caps allowed).
// Input: sdf_row(PdRole::BLOCK_SRV, specs).
// Expect: count >= 1 with specs[0].kind == FRAME and size == 4 pages.
// Depends: kernel/task/boot_sdf.hpp sdf_row
JARVIS_TEST(ahci_live_block_row_frame_backing,
            "PRE: none | POST: none") {
    kernel::sdf::CapSpec specs[kernel::sdf::kMaxCapsPerRole] = {};
    const uint64_t count =
        kernel::sdf::sdf_row(kernel::sdf::PdRole::BLOCK_SRV, specs);
    JARVIS_ASSERT(count >= 1);
    JARVIS_ASSERT(specs[0].kind == kernel::sdf::CapKind::FRAME);
    JARVIS_ASSERT_EQ(static_cast<uint64_t>(4 * CONFIG_PAGE_SIZE),
                     specs[0].size);
    JARVIS_TEST_PASS();
}

void register_ahci_live_tests() {
    Logger::info("Registering ahci live tests");
    JARVIS_REGISTER_TEST(ahci_live_hba_present);
    JARVIS_REGISTER_TEST(ahci_live_bar5_geometry);
    JARVIS_REGISTER_TEST(ahci_live_block_row_frame_backing);
}
#else
void register_ahci_live_tests() {}
#endif
