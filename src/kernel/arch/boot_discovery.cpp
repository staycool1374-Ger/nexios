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

/// @file boot_discovery.cpp
/// @brief Retained boot-time hardware discovery for the SDF rows
///        (#476 S5-A): read-only Virtio transport topology (x86 PCI
///        capabilities / off-x86 DTB + MMIO slot probe) and read-only
///        fw_cfg signature/file-directory discovery for `etc/ramfb`.
///        No device reset, queue setup, DMA or driver state lives here;
///        device ownership is in the PDs.

#include <kernel/arch/virtio.hpp>
#include <kernel/memory/address.hpp>
#if defined(CONFIG_ARCH_X86_64)
#include <kernel/arch/pci.hpp>
#else
#include <kernel/arch/hal/fw_cfg.hpp>
#include <kernel/boot/dtb.hpp>
#include <lib/atomic.hpp>
#if defined(CONFIG_ARCH_AARCH64)
#include <kernel/arch/aarch64/hal/gic.hpp>
#elif defined(CONFIG_ARCH_RISCV64)
#include <kernel/arch/riscv64/hal/plic.hpp>
#endif
#endif

#if defined(CONFIG_ARCH_X86_64)
namespace arch {
namespace {
void vt_parse_cap(PciBdf bdf, uint8_t off, VirtioPciCap &cap) {
    cap.cap_vndr = pci_config_readb(pci_make_addr(bdf, off));
    cap.cap_next = pci_config_readb(pci_make_addr(bdf, off + 1));
    cap.cap_len = pci_config_readb(pci_make_addr(bdf, off + 2));
    cap.cfg_type = pci_config_readb(pci_make_addr(bdf, off + 3));
    cap.bar = pci_config_readb(pci_make_addr(bdf, off + 4));
    cap.padding[0] = pci_config_readb(pci_make_addr(bdf, off + 5));
    cap.padding[1] = pci_config_readb(pci_make_addr(bdf, off + 6));
    cap.padding[2] = pci_config_readb(pci_make_addr(bdf, off + 7));
    cap.offset = pci_config_readl(pci_make_addr(bdf, off + 8));
    cap.length = pci_config_readl(pci_make_addr(bdf, off + 12));
}
} // namespace
bool virtio_find_device_topology(uint16_t device_id,
                                 VirtioTopology &topology) {
    topology = VirtioTopology{};
    pci_scan_all();
    const PciDeviceInfo *dev =
        pci_find_vendor_device(VIRTIO_PCI_VENDOR, device_id);
    if (dev == nullptr) return false;
    const PciBdf bdf = dev->bdf;
    uint64_t min_phys = 0;
    uint64_t max_end = 0;
    bool any = false;
    uint8_t off = pci_find_capability(bdf, 0x09);
    while (off != 0) {
        VirtioPciCap cap{};
        vt_parse_cap(bdf, off, cap);
        if (cap.cfg_type >= VIRTIO_CFG_COMMON &&
            cap.cfg_type <= VIRTIO_CFG_DEVICE && cap.bar < 6) {
            const PciBar &bar = dev->bars[cap.bar];
            if (bar.address != 0 && bar.type != PciBarType::IO &&
                (bar.size == 0 ||
                 static_cast<uint64_t>(cap.offset) + cap.length <=
                     bar.size)) {
                const uint64_t phys =
                    bar.address + static_cast<uint64_t>(cap.offset);
                const uint64_t end = phys + cap.length;
                if (end >= phys && cap.length != 0) {
                    if (!any || phys < min_phys) min_phys = phys;
                    if (!any || end > max_end) max_end = end;
                    any = true;
                }
            }
        }
        off = cap.cap_next;
    }
    if (!any || min_phys == 0 || max_end <= min_phys) return false;
    topology.found = true;
    topology.mmio = false;
    topology.modern = (device_id & 0xFFF0) == 0x1040;
    topology.mmio_base_phys = min_phys;
    topology.mmio_size = max_end - min_phys;
    topology.pci_bdf = (static_cast<uint32_t>(bdf.bus) << 16) |
                       (static_cast<uint32_t>(bdf.device) << 8) |
                       static_cast<uint32_t>(bdf.function);
    topology.device_id = device_id;
    topology.msix = pci_find_capability(bdf, PCI_CAP_ID_MSIX) != 0;
    return true;
}
bool virtio_find_device(uint16_t device_id, VirtioTransport &transport) {
    VirtioTopology topo{};
    if (!virtio_find_device_topology(device_id, topo) || !topo.found)
        return false;
    transport = VirtioTransport{};
    transport.device_id = topo.device_id;
    transport.modern = topo.modern;
    transport.bdf.bus = static_cast<uint8_t>((topo.pci_bdf >> 16) & 0xFF);
    transport.bdf.device = static_cast<uint8_t>((topo.pci_bdf >> 8) & 0xFF);
    transport.bdf.function = static_cast<uint8_t>(topo.pci_bdf & 0xFF);
    transport.common_cfg.phys_addr = topo.mmio_base_phys;
    transport.common_cfg.length = static_cast<uint32_t>(topo.mmio_size);
    return true;
}
} // namespace arch
#else
namespace arch {
namespace {
uint32_t vt_mmio_read(uint64_t virt, uint32_t reg) {
    return *reinterpret_cast<volatile uint32_t *>(virt + reg);
}
bool vt_try_slot(uint64_t base, uint16_t irq, uint16_t slot, uint16_t want,
                 VirtioTopology &topo) {
    const uint64_t virt = virtio_mmio_virt(base);
    if (virt == 0) return false;
    if (vt_mmio_read(virt, VIRTIO_MMIO_MAGIC) != VIRTIO_MMIO_MAGIC_VALUE)
        return false;
    const uint32_t ver = vt_mmio_read(virt, VIRTIO_MMIO_VERSION);
    if (ver != VIRTIO_MMIO_VERSION_MODERN &&
        ver != VIRTIO_MMIO_VERSION_LEGACY) return false;
    const uint16_t mmio_id = virtio_mmio_device_id(want);
    if (mmio_id == 0 ||
        vt_mmio_read(virt, VIRTIO_MMIO_DEVICE_ID) != mmio_id)
        return false;
    topo = VirtioTopology{};
    topo.found = true;
    topo.mmio = true;
    topo.modern = ver == VIRTIO_MMIO_VERSION_MODERN;
    topo.mmio_base_phys = base;
    topo.mmio_size = VIRTIO_MMIO_REGION_SIZE;
    topo.irq = irq;
    topo.device_id = want;
    (void)slot;
    return true;
}
} // namespace
bool virtio_find_device_topology(uint16_t device_id,
                                 VirtioTopology &topology) {
    topology = VirtioTopology{};
    const void *fdt = kernel::boot::dtb_from_boot_info();
    if (fdt != nullptr) {
        int nodes[kernel::boot::DTB_MAX_MATCHES];
        const int found = kernel::boot::dtb_find_compatible_nodes(
            fdt, "virtio,mmio", nodes, kernel::boot::DTB_MAX_MATCHES);
        for (int i = 0; i < found; ++i) {
            uint64_t base = 0, size = 0;
            if (!kernel::boot::dtb_node_reg(fdt, nodes[i], base, size))
                continue;
            if (base < VIRTIO_MMIO_DTB_BASE ||
                base + VIRTIO_MMIO_REGION_SIZE >
                    VIRTIO_MMIO_DTB_BASE + VIRTIO_MMIO_DTB_WINDOW)
                continue;
            if (size < VIRTIO_MMIO_REGION_SIZE ||
                (base % VIRTIO_MMIO_REGION_SIZE) != 0) continue;
            uint32_t cells[4];
            int cc = 0;
            if (!kernel::boot::dtb_node_cells(fdt, nodes[i], "interrupts",
                                              cells, 4, cc)) continue;
            uint16_t irq = 0;
#if defined(CONFIG_ARCH_AARCH64)
            if (cc != 3 || cells[0] != 0) continue;
            const uint32_t intid = 32 + cells[1];
            if (intid < INTID_VIRTIO_BASE ||
                intid >= INTID_VIRTIO_BASE + INTID_VIRTIO_COUNT) continue;
            irq = static_cast<uint16_t>(intid);
#elif defined(CONFIG_ARCH_RISCV64)
            if (cc != 1 || cells[0] < IRQ_VIRTIO0 ||
                cells[0] >= IRQ_VIRTIO0 + IRQ_VIRTIO_COUNT) continue;
            irq = static_cast<uint16_t>(cells[0]);
#else
            continue;
#endif
            if (vt_try_slot(base, irq, static_cast<uint16_t>(i), device_id,
                            topology)) return true;
        }
    }
    for (uint32_t slot = 0; slot < VIRTIO_MMIO_SLOT_COUNT; ++slot) {
        const uint64_t base = VIRTIO_MMIO_SLOT_BASE +
                              static_cast<uint64_t>(slot) *
                                  VIRTIO_MMIO_SLOT_STRIDE;
#if defined(CONFIG_ARCH_AARCH64)
        const uint32_t intid = INTID_VIRTIO_BASE + slot;
        if (intid >= INTID_VIRTIO_BASE + INTID_VIRTIO_COUNT) continue;
        const uint16_t irq = static_cast<uint16_t>(intid);
#elif defined(CONFIG_ARCH_RISCV64)
        const uint32_t src = IRQ_VIRTIO0 + slot;
        if (src >= IRQ_VIRTIO0 + IRQ_VIRTIO_COUNT) continue;
        const uint16_t irq = static_cast<uint16_t>(src);
#else
        continue;
#endif
        if (vt_try_slot(base, irq, static_cast<uint16_t>(slot), device_id,
                        topology)) return true;
    }
    return false;
}
bool virtio_find_device(uint16_t device_id, VirtioTransport &transport) {
    VirtioTopology topo{};
    if (!virtio_find_device_topology(device_id, topo) || !topo.found)
        return false;
    transport = VirtioTransport{};
    transport.mmio = true;
    transport.mmio_base_phys = topo.mmio_base_phys;
    transport.mmio_irq = static_cast<uint16_t>(topo.irq);
    transport.mmio_version = topo.modern ? VIRTIO_MMIO_VERSION_MODERN
                                         : VIRTIO_MMIO_VERSION_LEGACY;
    transport.device_id = device_id;
    transport.modern = true;
    transport.common_cfg.virt_addr = virtio_mmio_virt(topo.mmio_base_phys);
    transport.common_cfg.phys_addr = topo.mmio_base_phys;
    transport.common_cfg.length = VIRTIO_MMIO_REGION_SIZE;
    return true;
}
} // namespace arch
#endif
#if !defined(CONFIG_ARCH_X86_64)
namespace kernel::fwcfg {
namespace {
inline volatile uint8_t *fg_data() {
    return reinterpret_cast<volatile uint8_t *>(arch::fw_cfg_virt() +
                                                arch::FW_CFG_DATA);
}
inline volatile uint16_t *fg_sel() {
    return reinterpret_cast<volatile uint16_t *>(arch::fw_cfg_virt() +
                                                 arch::FW_CFG_SELECTOR);
}
inline void fg_select(uint16_t sel) {
    *fg_sel() = arch::fw_cfg_be16(sel);
    kernel::atomic_fence();
}
inline uint8_t fg_byte() {
    const uint8_t v = *fg_data();
    kernel::atomic_fence();
    return v;
}
inline void fg_read(void *dst, uint32_t len) {
    auto *out = static_cast<uint8_t *>(dst);
    for (uint32_t i = 0; i < len; ++i)
        out[i] = fg_byte();
}
inline uint32_t fg_be32() {
    uint32_t host = 0;
    uint8_t *p = reinterpret_cast<uint8_t *>(&host);
    for (uint32_t i = 0; i < 4; ++i)
        p[i] = fg_byte();
    return __builtin_bswap32(host);
}
} // namespace
bool fw_cfg_probe() {
    if (arch::fw_cfg_virt() == 0)
        return false;
    fg_select(arch::FW_CFG_SIG);
    char sig[5] = {};
    fg_read(sig, 4);
    return sig[0] == 'Q' && sig[1] == 'E' && sig[2] == 'M' && sig[3] == 'U';
}
bool fw_cfg_find_file(const char *name, uint16_t &selector) {
    selector = 0;
    if (name == nullptr || *name == '\0')
        return false;
    size_t want = 0;
    while (want < 56 && name[want] != '\0')
        ++want;
    if (want == 0 || want >= 56 || name[want] != '\0')
        return false;
    fg_select(arch::FW_CFG_FILE_DIR);
    const uint32_t count = fg_be32();
    if (count == 0 || count > arch::FW_CFG_MAX_DIR_FILES)
        return false;
    struct DirEntry {
        uint32_t size;
        uint16_t select;
        uint16_t reserved;
        char filename[56];
    } __attribute__((packed));
    alignas(8) static uint8_t dir_buf[128 * 64] = {};
    fg_read(dir_buf, count * sizeof(DirEntry));
    for (uint32_t i = 0; i < count; ++i) {
        DirEntry e{};
        __builtin_memcpy(&e, dir_buf + i * sizeof(e), sizeof(e));
        if (__builtin_bswap16(e.select) == 0)
            continue;
        size_t j = 0;
        while (j < want && e.filename[j] == name[j])
            ++j;
        if (j == want && e.filename[j] == '\0') {
            selector = __builtin_bswap16(e.select);
            return true;
        }
    }
    return false;
}
bool discovery_ramfb_present() {
    uint16_t selector = 0;
    return fw_cfg_probe() && fw_cfg_find_file("etc/ramfb", selector);
}
} // namespace kernel::fwcfg
#endif
