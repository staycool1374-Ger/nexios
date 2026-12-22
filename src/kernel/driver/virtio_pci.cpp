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

/// @file virtio_pci.cpp
/// @brief Virtio PCI transport implementation (modern 1.0 interface).

#include <kernel/arch/virtio.hpp>
#include <kernel/log/dmesg.hpp>
#include <kernel/arch/pci.hpp>
#include <kernel/memory/vmm_errors.hpp> // issue #366 Q1a: checked maps
#include <logger.hpp>
#include <lib/atomic.hpp>

using namespace kernel;

namespace arch {

static uint64_t page_align_down(uint64_t x) {
    return x & ~0xFFFULL;
}
static uint64_t page_align_up(uint64_t x) {
    return (x + 0xFFF) & ~0xFFFULL;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
bool virtio_map_mmio(uint8_t bar, uint32_t offset, uint32_t length,
                     VirtioMmio &mmio_out, PciBdf bdf) {
    PciDeviceInfo info = pci_read_device_info(bdf);
    if (bar >= 6 || info.bars[bar].address == 0)
        return false;

    uint64_t bar_phys = info.bars[bar].address;
    uint64_t region_start = bar_phys + offset;
    uint64_t region_end = region_start + length;

    uint64_t map_start = page_align_down(region_start);
    uint64_t map_end = page_align_up(region_end);

    for (uint64_t page = map_start; page < map_end; page += PAGE_SIZE) {
        // Issue #366 Q1a: fail fast on table-OOM (was a silent drop).
        if (VMM::map_page_err(HHDM_OFFSET + page, page, false) !=
            kernel::errors::VMM_ERR_OK) {
            for (uint64_t u = map_start; u < page; u += PAGE_SIZE) {
                VMM::unmap_page(HHDM_OFFSET + u);
            }
            return false;
        }
    }

    mmio_out.phys_addr = region_start;
    mmio_out.virt_addr = HHDM_OFFSET + region_start;
    mmio_out.length = length;
    return true;
}

// PCI-finder helpers (x86-only since the finder moved under
// CONFIG_ARCH_X86_64; kept in this TU to preserve the PCI path verbatim).
#if defined(CONFIG_ARCH_X86_64)
static bool parse_virtio_cap(PciBdf bdf, uint8_t cap_offset,
                              VirtioPciCap &cap) {
    cap.cap_vndr = pci_config_readb(pci_make_addr(bdf, cap_offset));
    cap.cap_next = pci_config_readb(pci_make_addr(bdf, cap_offset + 1));
    cap.cap_len = pci_config_readb(pci_make_addr(bdf, cap_offset + 2));
    cap.cfg_type = pci_config_readb(pci_make_addr(bdf, cap_offset + 3));
    cap.bar = pci_config_readb(pci_make_addr(bdf, cap_offset + 4));
    cap.padding[0] = pci_config_readb(pci_make_addr(bdf, cap_offset + 5));
    cap.padding[1] = pci_config_readb(pci_make_addr(bdf, cap_offset + 6));
    cap.padding[2] = pci_config_readb(pci_make_addr(bdf, cap_offset + 7));
    cap.offset = pci_config_readl(pci_make_addr(bdf, cap_offset + 8));
    cap.length = pci_config_readl(pci_make_addr(bdf, cap_offset + 12));
    return true;
}

static VirtioMmio *virtio_cfg_target(VirtioTransport &t, uint8_t cfg_type) {
    switch (cfg_type) {
    case VIRTIO_CFG_COMMON:
        return &t.common_cfg;
    case VIRTIO_CFG_NOTIFY:
        return &t.notify_cfg;
    case VIRTIO_CFG_ISR:
        return &t.isr_cfg;
    case VIRTIO_CFG_DEVICE:
        return &t.device_cfg;
    default:
        return nullptr;
    }
}
#endif // CONFIG_ARCH_X86_64 (PCI-finder helpers)

// The PCI finder owns the virtio_find_device symbol on x86_64; the MMIO
// finder (virtio_mmio.cpp) owns it elsewhere (issue #350).
#if defined(CONFIG_ARCH_X86_64)
bool virtio_find_device(uint16_t device_id, VirtioTransport &transport) {
    pci_scan_all();
    const PciDeviceInfo *dev = nullptr;
    size_t count = pci_device_count();
    for (size_t i = 0; i < count; ++i) {
        const auto &d = pci_devices()[i];
        if (d.vendor_id == VIRTIO_PCI_VENDOR && d.device_id == device_id) {
            dev = &d;
            break;
        }
    }
    if (!dev)
        return false;

    transport.bdf = dev->bdf;
    transport.device_id = dev->device_id;
    transport.modern = (dev->device_id & 0xFFF0) == 0x1040;
    transport.notify_off_multiplier = 0;

    PciBdf bdf = dev->bdf;

    // Walk Virtio-specific capabilities
    uint8_t cap_offset = pci_find_capability(bdf, 0x09);
    while (cap_offset != 0) {
        VirtioPciCap cap{};
        parse_virtio_cap(bdf, cap_offset, cap);

        if (cap.cfg_type >= VIRTIO_CFG_COMMON &&
            cap.cfg_type <= VIRTIO_CFG_DEVICE) {
            VirtioMmio *target = virtio_cfg_target(transport, cap.cfg_type);
            if (target && !virtio_map_mmio(cap.bar, cap.offset, cap.length,
                                           *target, bdf)) {
                Logger::error(
                    "virtio: failed to map cfg type %d at bar %d + 0x%x",
                    cap.cfg_type, cap.bar, cap.offset);
                // Issue #234: MMIO mapping failure enters the ring.
                kernel::log::dmesg_push_sev(
                    kernel::log::ErrorSubsystem::DRIVER,
                    kernel::log::kDmesgBase_DRIVER + 2,
                    kernel::log::LogSeverity::ERROR, "virtio cfg map",
                    cap.cfg_type);
            }
        }

        if (cap.cfg_type == VIRTIO_CFG_NOTIFY) {
            transport.notify_off_multiplier =
                pci_config_readl(pci_make_addr(bdf, cap_offset + 16));
        }

        cap_offset = cap.cap_next;
    }

    Logger::info("virtio: found device %x at %d:%d.%d (modern=%d)", device_id,
                 bdf.bus, bdf.device, bdf.function, transport.modern);
    return true;
}

// #476 S3 topology-only discovery: read the PCI scan cache + config-space
// capabilities and return metadata only.  No VMM map, no device reset, no
// feature negotiation, no queue programming — the net PD owns all of that.
bool virtio_find_device_topology(uint16_t device_id,
                                 VirtioTopology &topology) {
    topology = VirtioTopology{};
    pci_scan_all();
    const PciDeviceInfo *dev =
        pci_find_vendor_device(VIRTIO_PCI_VENDOR, device_id);
    if (dev == nullptr) {
        return false;
    }
    const PciBdf bdf = dev->bdf;
    uint64_t min_phys = 0;
    uint64_t max_end = 0;
    bool any_window = false;
    auto merge = [&](uint64_t phys, uint32_t length) {
        if (phys == 0 || length == 0) {
            return;
        }
        const uint64_t end = phys + length;
        if (end < phys) {
            return;
        }
        if (!any_window || phys < min_phys) {
            min_phys = phys;
        }
        if (!any_window || end > max_end) {
            max_end = end;
        }
        any_window = true;
    };
    uint8_t cap_offset = pci_find_capability(bdf, 0x09);
    while (cap_offset != 0) {
        VirtioPciCap cap{};
        parse_virtio_cap(bdf, cap_offset, cap);
        if (cap.cfg_type >= VIRTIO_CFG_COMMON &&
            cap.cfg_type <= VIRTIO_CFG_DEVICE && cap.bar < 6) {
            const PciBar &bar = dev->bars[cap.bar];
            if (bar.address != 0 && bar.type != PciBarType::IO &&
                (bar.size == 0 ||
                 static_cast<uint64_t>(cap.offset) + cap.length <=
                     bar.size)) {
                merge(bar.address + static_cast<uint64_t>(cap.offset),
                      cap.length);
            }
        }
        cap_offset = cap.cap_next;
    }
    if (!any_window || min_phys == 0 || max_end <= min_phys) {
        return false;
    }
    topology.found = true;
    topology.mmio = false;
    topology.modern = (device_id & 0xFFF0) == 0x1040;
    topology.mmio_base_phys = min_phys;
    topology.mmio_size = max_end - min_phys;
    topology.pci_bdf = (static_cast<uint32_t>(bdf.bus) << 16) |
                       (static_cast<uint32_t>(bdf.device) << 8) |
                       static_cast<uint32_t>(bdf.function);
    topology.device_id = device_id;
    topology.msix =
        pci_find_capability(bdf, arch::PCI_CAP_ID_MSIX) != 0;
    return true;
}
#endif // CONFIG_ARCH_X86_64

bool virtio_init_transport(VirtioTransport &transport) {
    // v0.4.0 MP-1 hardening: a transport with no MMIO mapping (null
    // virt_addr — e.g. a default-constructed transport) must be rejected
    // instead of dereferencing address 0x14 (the status register offset).
    // Pre-MP-1 the boot identity map in the kernel PML4 masked this latent
    // null-deref; private kernel-half PML4s no longer carry it.
    if (transport.common_cfg.virt_addr == 0 &&
        transport.notify_cfg.virt_addr == 0 &&
        transport.isr_cfg.virt_addr == 0 &&
        transport.device_cfg.virt_addr == 0) {
        return false;
    }
#if !defined(CONFIG_ARCH_X86_64)
    // Issue #350: an MMIO transport without a discovered base never
    // reaches the status handshake (avoids faulting on address 0x70).
    if (transport.mmio && transport.mmio_base_phys == 0) {
        return false;
    }
#endif

    virtio_write_status(transport, VIRTIO_STATUS_RESET);
    for (int i = 0; i < 100; ++i) {
        if (virtio_read_status(transport) == VIRTIO_STATUS_RESET)
            break;
        io_wait();
    }

    virtio_write_status(transport, VIRTIO_STATUS_ACK);
    virtio_write_status(transport, VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER);
    return true;
}

bool virtio_negotiate_features(VirtioTransport &t, uint64_t driver_features) {
    virtio_write_common(t, VIRTIO_COMMON_DEVICE_FEATURE_SEL, 0);
    uint32_t dev_features_lo =
        virtio_read_common(t, VIRTIO_COMMON_DEVICE_FEATURE);
    virtio_write_common(t, VIRTIO_COMMON_DEVICE_FEATURE_SEL, 1);
    uint32_t dev_features_hi =
        virtio_read_common(t, VIRTIO_COMMON_DEVICE_FEATURE);
    uint64_t dev_features =
        (static_cast<uint64_t>(dev_features_hi) << 32) | dev_features_lo;

    uint64_t accepted = driver_features & dev_features;

    virtio_write_common(t, VIRTIO_COMMON_DRIVER_FEATURE_SEL, 0);
    virtio_write_common(t, VIRTIO_COMMON_DRIVER_FEATURE,
                        static_cast<uint32_t>(accepted & 0xFFFFFFFF));
    virtio_write_common(t, VIRTIO_COMMON_DRIVER_FEATURE_SEL, 1);
    virtio_write_common(t, VIRTIO_COMMON_DRIVER_FEATURE,
                        static_cast<uint32_t>((accepted >> 32) & 0xFFFFFFFF));

    uint8_t status = virtio_read_status(t);
    virtio_write_status(t, status | VIRTIO_STATUS_FEATURES_OK);

    status = virtio_read_status(t);
    if (!(status & VIRTIO_STATUS_FEATURES_OK)) {
        Logger::error("virtio: device rejected feature negotiation");
        kernel::log::dmesg_push_sev(kernel::log::ErrorSubsystem::DRIVER,
                                    kernel::log::kDmesgBase_DRIVER + 7,
                                    kernel::log::LogSeverity::ERROR,
                                    "virtio features rejected", 0);
        return false;
    }

    Logger::info("virtio: features negotiated: %x", accepted);
    return true;
}

#if !defined(CONFIG_ARCH_X86_64)
// Legacy (v1) MMIO queue setup (issue #350): no per-ring address
// registers and no Ready bit — one contiguous chunk described by PFN,
// used ring at ALIGN_UP(desc + avail, 0x1000). desc_phys IS the chunk
// base (the driver allocates the 2-page chunk contiguously);
// avail_phys/used_phys are informational only on this path.
static bool virtio_setup_queue_legacy(VirtioTransport &t, uint16_t queue_idx,
                                      uint16_t queue_size, uint64_t chunk_phys) {
    // Geometry is single-sourced (virtio_legacy_used_off): the driver
    // addresses the used ring at the same offset the device computes.
    uint64_t used_off = virtio_legacy_used_off(queue_size);
    uint64_t used_size = 8 + static_cast<uint64_t>(queue_size) * 8;
    if (used_off + used_size >
        VIRTIO_LEGACY_CHUNK_PAGES * VIRTIO_LEGACY_ALIGN) {
        Logger::error("virtio-mmio: legacy queue %d overflows chunk",
                      queue_idx);
        kernel::log::dmesg_push_sev(kernel::log::ErrorSubsystem::DRIVER,
                                    kernel::log::kDmesgBase_DRIVER + 3,
                                    kernel::log::LogSeverity::ERROR,
                                    "virtio-mmio legacy chunk", queue_idx);
        return false;
    }
    // PFN is a page number — the chunk must be page-aligned.
    if ((chunk_phys % VIRTIO_LEGACY_ALIGN) != 0)
        return false;
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *page_size_reg = reinterpret_cast<volatile uint32_t *>(
        t.common_cfg.virt_addr + VIRTIO_MMIO_GUEST_PAGE_SIZE);
    *page_size_reg = static_cast<uint32_t>(PAGE_SIZE);
    virtio_write_common16(t, VIRTIO_COMMON_QUEUE_SEL, queue_idx);
    kernel::atomic_fence();
    uint16_t max = virtio_read_common16(t, VIRTIO_COMMON_QUEUE_SIZE);
    if (max == 0) {
        Logger::error("virtio-mmio: legacy queue %d not available",
                      queue_idx);
        kernel::log::dmesg_push_sev(kernel::log::ErrorSubsystem::DRIVER,
                                    kernel::log::kDmesgBase_DRIVER + 3,
                                    kernel::log::LogSeverity::ERROR,
                                    "virtio-mmio legacy queue", queue_idx);
        return false;
    }
    if (queue_size > max)
        queue_size = max;
    virtio_write_common(t, VIRTIO_COMMON_QUEUE_SIZE, queue_size);
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *align_reg = reinterpret_cast<volatile uint32_t *>(
        t.common_cfg.virt_addr + VIRTIO_MMIO_QUEUE_ALIGN);
    *align_reg = static_cast<uint32_t>(VIRTIO_LEGACY_ALIGN);
    kernel::atomic_fence();
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    auto *pfn_reg = reinterpret_cast<volatile uint32_t *>(
        t.common_cfg.virt_addr + VIRTIO_MMIO_QUEUE_PFN);
    *pfn_reg = static_cast<uint32_t>(chunk_phys / VIRTIO_LEGACY_ALIGN);
    kernel::atomic_fence();
    Logger::info("virtio-mmio: legacy queue %d setup (size=%d)", queue_idx,
                 queue_size);
    return true;
}
#endif // !CONFIG_ARCH_X86_64

// NOLINTBEGIN(bugprone-easily-swappable-parameters)
bool virtio_setup_queue(VirtioTransport &t, uint16_t queue_idx,
                        uint16_t queue_size, uint64_t desc_phys,
                        uint64_t avail_phys, uint64_t used_phys) {
    // NOLINTEND(bugprone-easily-swappable-parameters)
    virtio_write_common16(t, VIRTIO_COMMON_QUEUE_SEL, queue_idx);
    kernel::atomic_fence();
    uint16_t size = virtio_read_common16(t, VIRTIO_COMMON_QUEUE_SIZE);
    if (size == 0) {
        Logger::error("virtio: queue %d not available", queue_idx);
        kernel::log::dmesg_push_sev(kernel::log::ErrorSubsystem::DRIVER,
                                    kernel::log::kDmesgBase_DRIVER + 3,
                                    kernel::log::LogSeverity::ERROR,
                                    "virtio queue unavailable", queue_idx);
        return false;
    }
    if (queue_size > size)
        queue_size = size;

#if !defined(CONFIG_ARCH_X86_64)
    if (t.mmio) {
        // Legacy (v1) has no per-ring registers or Ready bit: PFN path.
        // desc_phys doubles as the chunk base (driver-side contract).
        if (t.mmio_version == VIRTIO_MMIO_VERSION_LEGACY)
            return virtio_setup_queue_legacy(t, queue_idx, queue_size,
                                             desc_phys);
        if (t.mmio_version != VIRTIO_MMIO_VERSION_MODERN)
            return false;
        // MMIO v2 order (issue #350): QueueNum BEFORE the addresses,
        // then QueueReady + readback. The shared PCI order below does
        // not apply.
        virtio_write_common(t, VIRTIO_COMMON_QUEUE_SIZE, queue_size);
        virtio_write_common(t, VIRTIO_COMMON_QUEUE_DESC_LO,
                            static_cast<uint32_t>(desc_phys & 0xFFFFFFFF));
        virtio_write_common(t, VIRTIO_COMMON_QUEUE_DESC_HI,
                            static_cast<uint32_t>((desc_phys >> 32) & 0xFFFFFFFF));
        virtio_write_common(t, VIRTIO_COMMON_QUEUE_DRIVER_LO,
                            static_cast<uint32_t>(avail_phys & 0xFFFFFFFF));
        virtio_write_common(t, VIRTIO_COMMON_QUEUE_DRIVER_HI,
                            static_cast<uint32_t>((avail_phys >> 32) & 0xFFFFFFFF));
        virtio_write_common(t, VIRTIO_COMMON_QUEUE_DEVICE_LO,
                            static_cast<uint32_t>(used_phys & 0xFFFFFFFF));
        virtio_write_common(t, VIRTIO_COMMON_QUEUE_DEVICE_HI,
                            static_cast<uint32_t>((used_phys >> 32) & 0xFFFFFFFF));
        virtio_write_common16(t, VIRTIO_COMMON_QUEUE_ENABLE, 1);
        kernel::atomic_fence();
        uint16_t ready = virtio_read_common16(t, VIRTIO_COMMON_QUEUE_ENABLE);
        if (ready != 1) {
            Logger::error("virtio-mmio: queue %d not ready", queue_idx);
            kernel::log::dmesg_push_sev(
                kernel::log::ErrorSubsystem::DRIVER,
                kernel::log::kDmesgBase_DRIVER + 3,
                kernel::log::LogSeverity::ERROR, "virtio-mmio queue ready",
                queue_idx);
            return false;
        }
        Logger::info("virtio-mmio: queue %d setup (size=%d)", queue_idx,
                     queue_size);
        return true;
    }
#endif

    virtio_write_common(t, VIRTIO_COMMON_QUEUE_DESC_LO,
                        static_cast<uint32_t>(desc_phys & 0xFFFFFFFF));
    virtio_write_common(t, VIRTIO_COMMON_QUEUE_DESC_HI,
                        static_cast<uint32_t>((desc_phys >> 32) & 0xFFFFFFFF));
    virtio_write_common(t, VIRTIO_COMMON_QUEUE_DRIVER_LO,
                        static_cast<uint32_t>(avail_phys & 0xFFFFFFFF));
    virtio_write_common(t, VIRTIO_COMMON_QUEUE_DRIVER_HI,
                        static_cast<uint32_t>((avail_phys >> 32) & 0xFFFFFFFF));
    virtio_write_common(t, VIRTIO_COMMON_QUEUE_DEVICE_LO,
                        static_cast<uint32_t>(used_phys & 0xFFFFFFFF));
    virtio_write_common(t, VIRTIO_COMMON_QUEUE_DEVICE_HI,
                        static_cast<uint32_t>((used_phys >> 32) & 0xFFFFFFFF));

    virtio_write_common16(t, VIRTIO_COMMON_QUEUE_SIZE, queue_size);
    kernel::atomic_fence();
    virtio_write_common16(t, VIRTIO_COMMON_QUEUE_ENABLE, 1);
    kernel::atomic_fence();

    Logger::info("virtio: queue %d setup (size=%d)", queue_idx, queue_size);
    return true;
}

} // namespace arch
