#include <kernel/task/boot_sdf.hpp>

// Single source of truth for both the region guard below and the mint-tail
// arm in `sdf_compose` (issue #655): 0 means no PD/server exists in this
// build (release evaluates it out; debug keeps it via CONFIG_PROC_MGR).
#define NEXIOS_SDF_COMPOSE_ENABLED (CONFIG_DRIVER_PD_SERIAL ||                \
    CONFIG_DRIVER_PD_KBD || CONFIG_DRIVER_PD_RTC ||                           \
    CONFIG_DRIVER_PD_FB || CONFIG_DRIVER_PD_BLOCK ||                          \
    CONFIG_DRIVER_PD_NET || CONFIG_VFS_SRV || CONFIG_BLOCK_SRV ||             \
    CONFIG_LOG_SRV || CONFIG_CAP_BROKER ||                                    \
    CONFIG_WDOG_MON || CONFIG_PROCFS_SRV || CONFIG_PROC_MGR ||                \
    CONFIG_SERIAL_TX_SHM || CONFIG_TIMER_SRV || CONFIG_SYNC_SRV ||            \
    CONFIG_SHM_MGR || CONFIG_ENTROPY_SRV || CONFIG_SCHED_POLICY_SRV)

// Row-metadata includes (unconditional: sdf_row and friends compile in
// every build, issue #655).
#include <constants.hpp>
#include <kernel/task/task_fwd.hpp>
#include <kernel/elf/boot_image.hpp>
#include <kernel/ipc/vfs_client.hpp>
#include <kernel/ipc/block_client.hpp>
#include <kernel/log/dmesg.hpp>
#include <kernel/ipc/pd_registry.hpp>
#include <kernel/ipc/shm_mgr.hpp>
#include <kernel/arch/hal/device_regions.hpp>
#include <kernel/arch/hal/display_topology.hpp>
#include <kernel/arch/hal/irq_vectors.hpp>
#include <kernel/iommu/iommu.hpp>
#include <kernel/memory/address.hpp>
#include <kernel/memory/pmm.hpp>
#include <kernel/arch/virtio.hpp>
#include <string.hpp>
#if defined(CONFIG_ARCH_X86_64)
#include <kernel/multiboot2.hpp>
#else
#include <kernel/arch/hal/fw_cfg.hpp>
#include <kernel/memory/vmm.hpp>
#include <kernel/memory/vmm_errors.hpp>
#include <lib/atomic.hpp>
#include <kernel/boot/dtb.hpp>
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
    return reinterpret_cast<volatile uint8_t *>(arch::fwcfg_virt() + arch::FW_CFG_DATA);
}
inline volatile uint16_t *fg_sel() {
    return reinterpret_cast<volatile uint16_t *>(arch::fwcfg_virt() + arch::FW_CFG_SELECTOR);
}
inline volatile uint64_t *fg_dma() {
    return reinterpret_cast<volatile uint64_t *>(arch::fwcfg_virt() + arch::FW_CFG_DMA);
}
inline void fg_select(uint16_t sel) {
    *fg_sel() = arch::fwcfg_be16(sel);
    kernel::atomic_fence();
}
inline uint8_t fg_byte() {
    const uint8_t v = *fg_data();
    kernel::atomic_fence();
    return v;
}
inline void fg_read(void *dst, uint32_t len) {
    auto *out = static_cast<uint8_t *>(dst);
    for (uint32_t i = 0; i < len; ++i) out[i] = fg_byte();
}
inline uint32_t fg_be32() {
    uint32_t host = 0;
    uint8_t *p = reinterpret_cast<uint8_t *>(&host);
    for (uint32_t i = 0; i < 4; ++i) p[i] = fg_byte();
    return __builtin_bswap32(host);
}
struct DmaAccess {
    uint32_t control;
    uint32_t length;
    uint64_t address;
} __attribute__((packed, aligned(16)));
alignas(4096) uint8_t g_dma_page[4096] = {};
constexpr uint32_t kDmaPayloadOff = 64;
uint64_t fg_phys(const void *p) {
    uint64_t phys = 0;
    if (p == nullptr ||
        VMM::virt_to_phys_err(reinterpret_cast<uint64_t>(p), phys) !=
            errors::VMM_ERR_OK) return 0;
    return phys;
}
} // namespace
bool fwcfg_probe() {
    if (arch::fwcfg_virt() == 0) return false;
    fg_select(arch::FW_CFG_SIG);
    char sig[5] = {};
    fg_read(sig, 4);
    return sig[0] == 'Q' && sig[1] == 'E' && sig[2] == 'M' && sig[3] == 'U';
}
bool fwcfg_find_file(const char *name, uint16_t &selector) {
    selector = 0;
    if (name == nullptr || *name == '\0') return false;
    size_t want = 0;
    while (want < 56 && name[want] != '\0') ++want;
    if (want == 0 || want >= 56 || name[want] != '\0') return false;
    fg_select(arch::FW_CFG_FILE_DIR);
    const uint32_t count = fg_be32();
    if (count == 0 || count > arch::FW_CFG_MAX_DIR_FILES) return false;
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
        if (__builtin_bswap16(e.select) == 0) continue;
        size_t j = 0;
        while (j < want && e.filename[j] == name[j]) ++j;
        if (j == want && e.filename[j] == '\0') {
            selector = __builtin_bswap16(e.select);
            return true;
        }
    }
    return false;
}
bool fwcfg_dma_write(uint16_t selector, const void *src, uint32_t len) {
    if (selector == 0 || src == nullptr || len == 0 ||
        len > sizeof(g_dma_page) - kDmaPayloadOff) return false;
    const uint64_t page_phys = fg_phys(g_dma_page);
    if (page_phys == 0) return false;
    memcpy(g_dma_page + kDmaPayloadOff, src, len);
    auto *acc = reinterpret_cast<DmaAccess *>(g_dma_page);
    acc->control = arch::fwcfg_be32(arch::FW_CFG_DMA_SELECT |
                                    arch::FW_CFG_DMA_WRITE |
                                    (static_cast<uint32_t>(selector) << 16));
    acc->length = arch::fwcfg_be32(len);
    acc->address = arch::fwcfg_be64(page_phys + kDmaPayloadOff);
    kernel::atomic_fence();
    fg_select(selector);
    *fg_dma() = arch::fwcfg_be64(page_phys);
    kernel::atomic_fence();
    int timeout = arch::FW_CFG_DMA_TIMEOUT_ITERS;
    uint32_t ctrl = 0;
    volatile uint32_t *ctrl_reg =
        reinterpret_cast<volatile uint32_t *>(&acc->control);
    do {
        ctrl = __builtin_bswap32(*ctrl_reg);
        kernel::atomic_fence();
        --timeout;
    } while (ctrl != 0 && (ctrl & arch::FW_CFG_DMA_ERROR) == 0 && timeout > 0);
    if (timeout <= 0) return false;
    return (ctrl & arch::FW_CFG_DMA_ERROR) == 0;
}
} // namespace kernel::fwcfg
#endif
namespace kernel {
namespace sdf {
namespace {
// Row-metadata topology cells (unconditional, issue #655): read by the
// always-compiled row query surface (`sdf_row` and friends). Written only
// by the gated `capture_block_topology()` at boot compose. `[[maybe_unused]]`:
// in a knob-off build the only readers sit inside knob-gates that evaluate
// out (x86_64 release), while off-x86 arch legs still read them.
[[maybe_unused]] CapSpec g_block_mmio[kMaxCapsPerRole] = {};
[[maybe_unused]] uint64_t g_block_mmio_count = 0;
[[maybe_unused]] uint64_t g_block_irq_vector = 0;
[[maybe_unused]] uint64_t g_block_irq_phys = 0;
[[maybe_unused]] uint32_t g_block_ahci_bdf = 0;
[[maybe_unused]] bool g_block_ahci_valid = false;
// NET topology cells (#476 S3), written only by capture_net_topology()
// from HAL discovery metadata; read by the always-compiled sdf_row(NET).
[[maybe_unused]] bool g_net_present = false;
[[maybe_unused]] uint64_t g_net_mmio_phys = 0;
[[maybe_unused]] uint64_t g_net_mmio_size = 0;
[[maybe_unused]] uint32_t g_net_irq_vector = 0;
[[maybe_unused]] uint32_t g_net_pci_bdf = 0;
[[maybe_unused]] bool g_net_msix = false;
// Block shared backing cell (#476 S5-A): boot-lifetime, owned by
// ensure_block_shared_backing(); static so sdf_row (pure) can read it.
#if CONFIG_BLOCK_SRV
uint64_t g_block_shared_phys = 0;
uint64_t g_block_shared_pages = 0;
#endif
} // namespace
#if CONFIG_BLOCK_SRV
bool ensure_block_shared_backing() noexcept {
    if (g_block_shared_phys != 0) {
        return true;
    }
    static_assert(block_srv::kBlockDataOffset == arch::PAGE_SIZE,
                  "VFS_BLOCK_SHARED alias requires block data offset == page");
    const uint64_t pages = block_srv::kBlockRegionPages;
    if (pages == 0) {
        return false;
    }
    const uint64_t phys = PMM::alloc_user_contiguous(pages);
    if (phys == 0) {
        g_block_shared_phys = 0;
        g_block_shared_pages = 0;
        return false;
    }
    void *va = reinterpret_cast<void *>(arch::HHDM_OFFSET + phys);
    memset(va, 0, static_cast<size_t>(pages) * arch::PAGE_SIZE);
    g_block_shared_pages = pages;
    __atomic_store_n(&g_block_shared_phys, phys, __ATOMIC_RELEASE);
    return true;
}
#endif
// Composed cap records moved to pd_registry (#476 S1): publication/read
// runs under the dense Leaf lock and is generalized per role/cap.
bool capture_net_topology() {
    g_net_present = false;
    g_net_mmio_phys = 0;
    g_net_mmio_size = 0;
    g_net_irq_vector = 0;
    g_net_pci_bdf = 0;
    g_net_msix = false;
    static const uint16_t net_ids[] = {
        arch::VIRTIO_DEVICE_NET,        // 0x1041 modern-only
        0x1043,                         // alternate modern id
        arch::VIRTIO_DEVICE_NET_LEGACY  // 0x1000 transitional
    };
    for (uint16_t id : net_ids) {
        arch::VirtioTopology topo{};
        if (!arch::virtio_find_device_topology(id, topo) || !topo.found) {
            continue;
        }
        if (topo.mmio_base_phys == 0 || topo.mmio_size == 0) {
            continue;
        }
        g_net_present = true;
        g_net_mmio_phys = topo.mmio_base_phys;
        g_net_mmio_size = topo.mmio_size;
        g_net_irq_vector = topo.irq;
        g_net_pci_bdf = topo.pci_bdf;
        g_net_msix = topo.msix;
        break;
    }
    return g_net_present;
}
} // namespace sdf
namespace display_topology {
namespace {
Topology g_topology{};
} // namespace
const Topology &get() noexcept { return g_topology; }
bool dma_allowed() noexcept {
#if defined(CONFIG_ARCH_X86_64)
    // x86_64 has the VT-d gate; the LFB path itself needs no DMA.
    return true;
#else
    // aarch64 SMMU (#168) / riscv IOMMU (#577) pending: without a probed
    // IOMMU no DMA/IRQ/MMIO device caps are emitted (serial-only
    // degraded console text).
    return kernel::iommu::IoMmuManager::probe();
#endif
}
bool capture() noexcept {
    g_topology = Topology{};
#if defined(CONFIG_ARCH_X86_64)
    const uint64_t tag_addr = mb2_find_tag(8);
    if (tag_addr != 0) {
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        const auto *tag =
            reinterpret_cast<const FramebufferTag *>(tag_addr);
        const uint64_t bytes =
            static_cast<uint64_t>(tag->pitch) * tag->height;
        const bool bpp_ok = tag->bpp == 8 || tag->bpp == 16 ||
                            tag->bpp == 24 || tag->bpp == 32;
        if ((tag->type_specific == 1 || tag->type_specific == 2) &&
            tag->addr != 0 && tag->width != 0 && tag->height != 0 &&
            tag->pitch != 0 && bpp_ok && bytes != 0) {
            g_topology.backend = Backend::Multiboot2Lfb;
            g_topology.name = "multiboot2";
            g_topology.width = tag->width;
            g_topology.height = tag->height;
            g_topology.pitch = tag->pitch;
            g_topology.bpp = tag->bpp;
            g_topology.scanout_phys = tag->addr;
            g_topology.scanout_bytes = bytes;
            g_topology.ram_backed = false;
            g_topology.needs_dma = false;
        }
    }
#else
    // Discovery-only: virtio-gpu transport window + IRQ from DTB/board
    // tables, else fw_cfg `etc/ramfb` MMIO metadata. No device setup.
    arch::VirtioTransport transport{};
    if (arch::virtio_find_device(arch::VIRTIO_DEVICE_GPU, transport)) {
        g_topology.backend = Backend::VirtioGpu;
        g_topology.name = "virtio-gpu";
        g_topology.scanout_bytes = kMaxScanoutBytes;
        g_topology.ram_backed = true;
        g_topology.needs_dma = true;
        g_topology.virtio_mmio_phys = transport.mmio_base_phys;
        g_topology.virtio_mmio_size = 0x1000U;
        g_topology.virtio_irq = transport.mmio_irq;
    } else {
        uint16_t selector = 0;
        if (kernel::fwcfg::fwcfg_probe() &&
            kernel::fwcfg::fwcfg_find_file("etc/ramfb", selector)) {
            g_topology.backend = Backend::Ramfb;
            g_topology.name = "ramfb";
            g_topology.width = kMaxScanoutWidth;
            g_topology.height = kMaxScanoutHeight;
            g_topology.pitch = kMaxScanoutWidth * (kMaxScanoutBpp / 8);
            g_topology.bpp = static_cast<uint8_t>(kMaxScanoutBpp);
            g_topology.scanout_bytes = kMaxScanoutBytes;
            g_topology.ram_backed = true;
            g_topology.needs_dma = true;
            g_topology.fwcfg_mmio_phys = arch::FW_CFG_MMIO_BASE;
            g_topology.fwcfg_mmio_size = 0x1000U;
        }
    }
#endif
    return g_topology.backend != Backend::None;
}
bool ensure_scanout_backing() noexcept {
#if defined(CONFIG_ARCH_X86_64)
    return g_topology.backend == Backend::Multiboot2Lfb &&
           g_topology.scanout_phys != 0;
#else
    if (g_topology.backend == Backend::None) {
        return false;
    }
    if (!g_topology.ram_backed) {
        return g_topology.scanout_phys != 0;
    }
    if (!dma_allowed()) {
        return false;
    }
    if (g_topology.scanout_phys != 0) {
        return true;
    }
    if (g_topology.scanout_bytes == 0) {
        return false;
    }
    const uint64_t pages =
        (g_topology.scanout_bytes + arch::PAGE_SIZE - 1) / arch::PAGE_SIZE;
    if (pages == 0) {
        return false;
    }
    const uint64_t phys = PMM::alloc_user_contiguous(pages);
    if (phys == 0) {
        return false;
    }
    void *va = reinterpret_cast<void *>(arch::HHDM_OFFSET + phys);
    memset(va, 0, static_cast<size_t>(pages) * arch::PAGE_SIZE);
    g_topology.scanout_phys = phys;
    return true;
#endif
}
} // namespace display_topology
} // namespace kernel
#if NEXIOS_SDF_COMPOSE_ENABLED
#include <kernel/task/task.hpp>
#include <kernel/cap/cap.hpp>
#include <kernel/cap/mmio.hpp>
#include <kernel/cap/irq.hpp>
#include <kernel/cap/msix.hpp>
#include <kernel/cap/iommu.hpp>
#include <kernel/cap/frame.hpp>
#include <kernel/arch/pci.hpp>
#include <kernel/arch/virtio.hpp>
#include <kernel/iommu/iommu.hpp>
#include <kernel/log/dmesg.hpp>
#include <kernel/memory/pmm.hpp>
#include <kernel/memory/address.hpp>
#include <kernel/ipc/shm_ring.hpp>
#if CONFIG_BLOCK_SRV
#include <kernel/ipc/block_client.hpp>
#endif
namespace kernel {
namespace sdf {
namespace {
// Captured block topology (issue #47 S2): set once by
// capture_block_topology() before reboot_from_table()'s IrqGuard.
// (Row cells hoisted above the guard, issue #655.)
bool g_block_dma = false;
// Captured block IRQ (issue #47 step-b2): the transport IRQ for the
// first captured window — GIC INTID / PLIC source off-x86 (doubles as
// the delivery vector), x86 ATA uses fixed IRQ 14/15 instead.
// (Vector/phys cells hoisted above the guard, issue #655.)
// Captured AHCI BDF (issue #47 step-b2): valid when an AHCI HBA was
// found; the MSIX row variant conveys (bdf, entry 0).
// (BDF/valid cells hoisted above the guard, issue #655.)
// Last SHM mint record: mint_one stages (phys, pages) here; sdf_compose
// snapshots them per index and publishes the generalized role record set
// into pd_registry only after the whole row composes (all-or-nothing — a
// failed row leaves the role records cleared, and consumers fail-closed
// to the raw path).
uint64_t g_last_shm_phys = 0;
uint64_t g_last_shm_pages = 0;
// Last DMA_REGION mint record (issue #47 step-b1): same staging contract
// as SHM, but no ring header is initialised (raw sector/queue window).
// sdf_compose snapshots these per index right after each successful
// mint_one, so rows with one DMA_REGION window publish it on success.
uint64_t g_last_dma_phys = 0;
uint64_t g_last_dma_pages = 0;
/// @brief Mint one CapSpec into the task CSpace (all-or-nothing caller).
/// @return slot index or -1. Created caps are disposed by the caller on
///         any later failure (rollback) or owned by the CSpace on success.
int mint_one(TaskControlBlock &task, const CapSpec &spec, uint32_t *gen_out) {
    task.ensure_cspace();
    cap::CNode *space = task.get_cspace();
    if (space == nullptr) {
        return -1;
    }
    KernelObject *obj = nullptr;
    cap::CapType type = cap::CapType::Null;
    switch (spec.kind) {
    case CapKind::IRQ: {
        auto *cap =
            cap::IrqCap::create(static_cast<uint8_t>(spec.vector));
        if (cap == nullptr) {
            return -1;
        }
        obj = cap;
        type = cap::CapType::Irq;
        break;
    }
    case CapKind::MMIO: {
        const arch::PciBarType bar_type =
            (spec.io_port != 0) ? arch::PciBarType::IO
                                : arch::PciBarType::MEMORY_32;
        if (spec.io_port != 0) {
            // IO ports are not memory-mapped (grant ledger only), so
            // the exact range is kept: widening to whole pages would
            // widen the grant bound (least-privilege regression).
            auto *cap = cap::MmioCap::create(spec.addr, spec.size,
                                             bar_type);
            if (cap == nullptr) {
                return -1;
            }
            obj = cap;
            type = cap::CapType::Mmio;
            break;
        }
        // Window may start mid-page (issue #47 step-b1: virtio slots
        // stride 0x200); the map primitive needs whole pages, so the
        // cap covers [align_down(addr), align_up(addr+size)) and the
        // PD applies the intra-page offset (addr & 0xFFF) itself.
        const uint64_t mask = static_cast<uint64_t>(arch::PAGE_SIZE) - 1;
        const uint64_t base = spec.addr & ~mask;
        if (spec.size == 0 || spec.addr + spec.size < spec.addr) {
            return -1;
        }
        const uint64_t end = (spec.addr + spec.size + mask) & ~mask;
        if (end <= base) {
            return -1;
        }
        auto *cap = cap::MmioCap::create(base, end - base, bar_type);
        if (cap == nullptr) {
            return -1;
        }
        obj = cap;
        type = cap::CapType::Mmio;
        break;
    }
    case CapKind::DMA: {
        // #476 S3 NET row: bind the DMA domain to the PD task that will
        // hold the cap, not the composing kernel task (idle/init).
        auto *cap = cap::IoMmuDmaCap::create_for_task(
            static_cast<uint32_t>(task.id));
        if (cap == nullptr) {
            return -1;
        }
        obj = cap;
        type = cap::CapType::IoMmuDma;
        break;
    }
    case CapKind::FRAME: {
        // Non-owning pin over foreign-lifetime RAM (issue #51 console PD
        // scanout grant): the backing outlives every PD epoch, so the cap
        // must never free the frames (FrameCap::create_pinned) — PD death
        // still revokes the PD's mappings via the dispose closure.
        // Fail-closed unless the whole span is user pages (a MmioCap is
        // the only correct wrapper for true device MMIO; wrapping kernel
        // RAM would hand the PD supervisor memory).
        const size_t pages =
            (spec.size + arch::PAGE_SIZE - 1) / arch::PAGE_SIZE;
        if (spec.addr == 0 || pages == 0) {
            return -1;
        }
        for (size_t i = 0; i < pages; ++i) {
            if (!PMM::is_user_page(spec.addr + i * arch::PAGE_SIZE)) {
                return -1;
            }
        }
        auto *cap = cap::FrameCap::create_pinned(spec.addr, pages);
        if (cap == nullptr) {
            return -1;
        }
        obj = cap;
        type = cap::CapType::Frame;
        break;
    }
    case CapKind::SHM: {
        // TX-ring channel (issue #51 step-c-prime): allocate fresh user
        // frames, pin them in a FrameCap, and install it in the PD CSpace.
        // spec.size carries the total byte size; the page count rounds up
        // (header page + data pages, minimum 2). The header is initialised
        // here via the HHDM alias while the pages are still pristine —
        // the PD validates it on MAP and never trusts a torn header.
        // FrameCap::dispose frees the frames (is_user), so rollback and
        // PD-death teardown reclaim them; the kernel producer holds no
        // mapping (HHDM alias only) and re-resolves phys per epoch.
        if (spec.size == 0) {
            return -1;
        }
        const size_t pages =
            (spec.size + arch::PAGE_SIZE - 1) / arch::PAGE_SIZE;
        if (pages < 2) {
            return -1;
        }
        const uint64_t phys = PMM::alloc_user_contiguous(pages);
        if (phys == 0) {
            return -1;
        }
        auto *cap = cap::FrameCap::create(phys, pages, true);
        if (cap == nullptr) {
            for (size_t i = 0; i < pages; ++i) {
                PMM::free_page(phys + i * arch::PAGE_SIZE);
            }
            return -1;
        }
        auto *hdr = reinterpret_cast<shm::SharedRingHeader *>(
            arch::HHDM_OFFSET + phys);
        shm::shm_ring_init(hdr, pages, kSerialTxRingElemSize);
        if (!shm::shm_ring_valid(hdr)) {
            cap->release();
            return -1;
        }
#if CONFIG_SHM_MGR
        // F14 (#567): register the ring with the SHM manager (bind epoch
        // authority). Roll back through the existing compose path on a
        // full table — the compose fails closed at the same gate.
        if (!shm::shm_mgr::register_ring(phys, pages)) {
            cap->release();
            return -1;
        }
#endif
        g_last_shm_phys = phys;
        g_last_shm_pages = pages;
        obj = cap;
        type = cap::CapType::Frame;
        break;
    }
    case CapKind::DMA_REGION: {
        // Shared data window (issue #47 step-b1): fresh user frames
        // pinned in a FrameCap, installed in the PD CSpace; the kernel
        // side uses the HHDM alias. Raw window — no ring header.
        if (spec.size == 0) {
            return -1;
        }
        const size_t pages =
            (spec.size + arch::PAGE_SIZE - 1) / arch::PAGE_SIZE;
        if (pages == 0) {
            return -1;
        }
        const uint64_t phys = PMM::alloc_user_contiguous(pages);
        if (phys == 0) {
            return -1;
        }
        auto *cap = cap::FrameCap::create(phys, pages, true);
        if (cap == nullptr) {
            for (size_t i = 0; i < pages; ++i) {
                PMM::free_page(phys + i * arch::PAGE_SIZE);
            }
            return -1;
        }
        g_last_dma_phys = phys;
        g_last_dma_pages = pages;
        obj = cap;
        type = cap::CapType::Frame;
        break;
    }
    case CapKind::MSIX: {
        // MSI-X entry claim (issue #47 step-b2): the PD owns the vector
        // via this cap; arm() unmasks the table entry, revoke/dispose
        // re-masks it.  BDF arrives packed (bus<<16 | device<<8 |
        // function); the entry index rides spec.vector.
        const arch::PciBdf bdf{
            static_cast<uint8_t>((spec.pci_bdf >> 16) & 0xFF),
            static_cast<uint8_t>((spec.pci_bdf >> 8) & 0xFF),
            static_cast<uint8_t>(spec.pci_bdf & 0xFF)};
        auto *cap = cap::MsixCap::create(
            bdf, static_cast<uint16_t>(spec.msix_entry));
        if (cap == nullptr) {
            return -1;
        }
        obj = cap;
        type = cap::CapType::Msix;
        break;
    }
    }
    const cap::CapRights rights =
        cap::CapRights::READ | cap::CapRights::WRITE;
    const int slot = space->install(obj, type, rights, gen_out);
    // install() acquired the slot's own reference: drop the creator ref
    // so task teardown (CNode::dispose -> slot release) is the last
    // release and runs dispose() deterministically.  Without this the
    // composed cap survives its task with refcount 1 — FrameCaps pin
    // their user frames forever (issue #51 QE finding: +4 PMM/+2 Cap/
    // +2 MemPool in serial_tx_sdf_compose_shm ON).  All failure legs of
    // install() leave the creator ref held, so the release is
    // unconditional; matches every other install() call site.
    obj->release();
    if (slot < 0) {
        return -1;
    }
    return slot;
}
void rollback(TaskControlBlock &task, const int *slots, uint64_t count) {
    task.ensure_cspace();
    cap::CNode *space = task.get_cspace();
    if (space == nullptr) {
        return;
    }
    for (uint64_t i = 0; i < count; ++i) {
        if (slots[i] >= 0) {
            space->remove(static_cast<uint32_t>(slots[i]));
        }
    }
}
} // namespace
bool capture_block_topology() {
    g_block_mmio_count = 0;
    g_block_dma = false;
    g_block_irq_vector = 0;
    g_block_irq_phys = 0;
    g_block_ahci_bdf = 0;
    g_block_ahci_valid = false;
    for (uint64_t i = 0; i < kMaxCapsPerRole; ++i) {
        g_block_mmio[i] = CapSpec{CapKind::MMIO, 0, 0, 0, 0};
    }
    uint64_t n = 0;
    auto push_mmio = [&](uint64_t phys, uint64_t size) {
        if (n >= kMaxCapsPerRole || phys == 0 || size == 0) {
            return;
        }
        // Store the EXACT window (issue #47 step-b1): alignment to
        // whole pages happens at mint time; the row keeps the true
        // base so the PD can apply the intra-page offset.
        g_block_mmio[n++] =
            CapSpec{CapKind::MMIO, phys, size, 0, 0};
    };
#if defined(CONFIG_ARCH_X86_64)
    // AHCI HBA: class 0x01/subclass 0x06, BAR5 = ABAR.
    if (const arch::PciDeviceInfo *ahci =
            arch::pci_find_device(0x01, 0x06);
        ahci != nullptr) {
        arch::PciDeviceInfo info = *ahci;
        arch::pci_parse_bars(info);
        if (info.bar_count > 5) {
            push_mmio(info.bars[5].address, info.bars[5].size);
        }
        // Record the BDF for the MSIX row variant (issue #47 step-b2).
        g_block_ahci_bdf =
            (static_cast<uint32_t>(info.bdf.bus) << 16) |
            (static_cast<uint32_t>(info.bdf.device) << 8) |
            static_cast<uint32_t>(info.bdf.function);
        g_block_ahci_valid = true;
    }
#endif
    // Virtio-blk transport window (any arch with a finder).
    {
        arch::VirtioTransport transport{};
        if (arch::virtio_find_device(arch::VIRTIO_DEVICE_BLOCK,
                                     transport) ||
            arch::virtio_find_device(arch::VIRTIO_DEVICE_BLOCK_LEGACY,
                                     transport)) {
            push_mmio(transport.common_cfg.phys_addr,
                      transport.common_cfg.length);
            // Record the transport IRQ for the IRQ row cap (issue #47
            // step-b2): GIC INTID / PLIC source, the delivery vector.
            if (transport.mmio_irq != 0) {
                g_block_irq_vector = transport.mmio_irq;
                g_block_irq_phys = transport.common_cfg.phys_addr;
            }
        }
    }
    g_block_mmio_count = n;
    g_block_dma = kernel::iommu::IoMmuManager::probe_hardware();
    return true;
}
// The server-PD gate above covers compose machinery with server-type
// dependencies. The two pure bound helpers below intentionally compile
// unconditionally (F10 QE seam, testbed cap_sdf): values-only over header
// constants, no locks, no state, no server types — so unit tests can link
// them in builds with every server PD disabled.
// Issue #564 F11 Stage B: the gated block above leaves `kernel::sdf`
// open, so these helpers must close it first — otherwise a knob-ON build
// nests a second `kernel::sdf` here and the helpers define
// `kernel::sdf::kernel::sdf::*` (ambiguous against the header).
} // namespace sdf
} // namespace kernel
#endif // NEXIOS_SDF_COMPOSE_ENABLED (mint machinery + capture; row metadata lives above, unconditional)
// Namespace reopened: the kernel::sdf opening above sits inside the gated
// region, so the unconditional helpers below need their own scope.
namespace kernel {
namespace sdf {
bool sdf_shm_tx_phys(PdRole role, uint64_t &phys_out, uint64_t &pages_out) {
    return pd_registry::get_role_shm(role, phys_out, pages_out);
}
bool sdf_role_frame(PdRole role, uint64_t idx, uint64_t &phys_out,
                    uint64_t &pages_out) {
    return pd_registry::get_role_frame(role, idx, phys_out, pages_out);
}
uint64_t sdf_row(PdRole role, CapSpec *out) {
    if (out == nullptr) {
        return 0;
    }
    switch (role) {
    case PdRole::SERIAL: {
        // Owned PD (issue #476 S1): tagged UART + TX/RX SHM rings, in the
        // published order [SERIAL_UART, SERIAL_TX, SERIAL_RX].  The
        // kernel keeps only the panic raw_write fallback (Logger::
        // raw_write bypasses Terminal entirely).
        uint64_t n = 0;
#if defined(CONFIG_ARCH_X86_64)
        out[n++] = CapSpec{CapKind::MMIO, arch::device::COM1_PORT, 8, 0, 1,
                           0, 0, CapTag::SERIAL_UART};
#elif defined(CONFIG_ARCH_AARCH64)
        out[n++] = CapSpec{CapKind::MMIO, arch::device::PL011_BASE,
                           arch::device::PL011_SIZE, 0, 0, 0, 0,
                           CapTag::SERIAL_UART};
#elif defined(CONFIG_ARCH_RISCV64)
        out[n++] = CapSpec{CapKind::MMIO, arch::device::UART0_BASE, 0x1000,
                           0, 0, 0, 0, CapTag::SERIAL_UART};
#endif
#if CONFIG_SERIAL_TX_SHM
        // Tagged SHM TX/RX ring endpoints (#476 S1).  The tag conveys
        // purpose; BIND_CAP descriptors carry index/tag/kind/handle/phys/
        // size so PDs parse by tag, not fixed padding.
        out[n++] = CapSpec{CapKind::SHM, 0,
                           kSerialTxRingPages * arch::PAGE_SIZE, 0, 0, 0, 0,
                           CapTag::SERIAL_TX};
        out[n++] = CapSpec{CapKind::SHM, 0,
                           kSerialRxRingPages * arch::PAGE_SIZE, 0, 0, 0, 0,
                           CapTag::SERIAL_RX};
#endif
        return n;
    }
    case PdRole::KBD: {
#if defined(CONFIG_ARCH_X86_64)
        out[0] = CapSpec{CapKind::IRQ, 0, 0, 33, 0, 0, 0, CapTag::KBD_IRQ};
        out[1] = CapSpec{CapKind::MMIO, arch::device::KBD_DATA_PORT, 5, 0,
                         1, 0, 0, CapTag::KBD_MMIO};
        out[2] = CapSpec{CapKind::SHM, 0,
                         kKbdInputRingPages * arch::PAGE_SIZE, 0, 0, 0, 0,
                         CapTag::KBD_INPUT};
        return 3;
#else
        // No PS/2 off-x86: KBD row is x86_64-only and must stay disabled
        // off-x86 (CONFIG_DRIVER_PD_KBD compile guard); serial RX/input is
        // the arch-equivalent path.
        (void)out;
        return 0;
#endif
    }
    case PdRole::RTC: {
#if defined(CONFIG_ARCH_X86_64)
        out[0] = CapSpec{CapKind::MMIO, arch::device::CMOS_INDEX_PORT, 2, 0,
                         1, 0, 0, CapTag::RTC_MMIO};
        return 1;
#elif defined(CONFIG_ARCH_AARCH64)
        out[0] = CapSpec{CapKind::MMIO, arch::device::PL031_BASE,
                         arch::device::PL031_SIZE, 0, 0, 0, 0,
                         CapTag::RTC_MMIO};
        return 1;
#elif defined(CONFIG_ARCH_RISCV64)
        out[0] = CapSpec{CapKind::MMIO, arch::device::GOLDFISH_RTC_BASE,
                         arch::device::GOLDFISH_RTC_SIZE, 0, 0, 0, 0,
                         CapTag::RTC_MMIO};
        return 1;
#else
        return 0;
#endif
    }
    case PdRole::FB: {
        // Console PD row (#476 S2): parse by tag, never fixed index:
        //   CONSOLE_RING   SHM text ring (kernel -> console PD);
        //   CONSOLE_STATUS DMA_REGION render/status counters;
        //   SCANOUT x1..4  scanout chunks (x86_64 LFB MMIO; off-x86
        //                  FRAME pins over the SDF-minted PMM backing);
        //   off-x86 transport caps (only with a DMA gate): virtio-gpu
        //                  VIRTIO_MMIO (4 KiB) + VIRTIO_IRQ + DMA_REGION
        //                  (2 pages), or ramfb FWCFG_MMIO (4 KiB) +
        //                  DMA_REGION (2 pages). No fw_cfg I/O-port caps
        //                  and no x86 fw_cfg/ramfb.
        // A truncated/undiscovered display row returns only the two
        // channel caps; the client refuses to bind (serial-only fallback).
        uint64_t n = 0;
        if (n < kMaxCapsPerRole) {
            out[n++] = CapSpec{CapKind::SHM, 0,
                               kConsoleRingPages * arch::PAGE_SIZE, 0, 0, 0,
                               0, CapTag::CONSOLE_RING};
        }
        if (n < kMaxCapsPerRole) {
            out[n++] = CapSpec{CapKind::DMA_REGION, 0,
                               kConsoleStatusPages * arch::PAGE_SIZE, 0, 0,
                               0, 0, CapTag::CONSOLE_STATUS};
        }
        const display_topology::Topology &topo = display_topology::get();
        if (topo.backend == display_topology::Backend::None ||
            topo.scanout_bytes == 0 || topo.scanout_phys == 0) {
            return n;
        }
#if !defined(CONFIG_ARCH_X86_64)
        if (!topo.ram_backed || !display_topology::dma_allowed()) {
            return n;
        }
#endif
        const uint64_t chunk =
            topo.ram_backed ? kConsoleFrameChunk : kConsoleMmioChunk;
        if (chunk == 0) {
            return n;
        }
        const uint64_t bytes = topo.scanout_bytes;
        const uint64_t chunks = (bytes + chunk - 1) / chunk;
        if (chunks == 0 || chunks > kConsoleMaxScanoutChunks) {
            return n;
        }
        uint64_t transport = 0;
#if !defined(CONFIG_ARCH_X86_64)
        if (topo.backend == display_topology::Backend::VirtioGpu) {
            if (topo.virtio_mmio_phys == 0 || topo.virtio_irq == 0 ||
                topo.virtio_mmio_size == 0) {
                return n;
            }
            transport = 3;
        } else if (topo.backend == display_topology::Backend::Ramfb) {
            if (topo.fwcfg_mmio_phys == 0 || topo.fwcfg_mmio_size == 0) {
                return n;
            }
            transport = 2;
        } else {
            return n;
        }
#endif
        if (n + chunks + transport > kMaxCapsPerRole) {
            // Never hand the PD a truncated scanout.
            return n;
        }
        const sdf::CapKind kind =
            topo.ram_backed ? CapKind::FRAME : CapKind::MMIO;
        for (uint64_t i = 0; i < chunks; ++i) {
            const uint64_t off = i * chunk;
            uint64_t size = bytes - off;
            if (size > chunk) {
                size = chunk;
            }
            out[n++] = CapSpec{kind, topo.scanout_phys + off, size, 0, 0, 0,
                               0, CapTag::SCANOUT};
        }
#if !defined(CONFIG_ARCH_X86_64)
        if (topo.backend == display_topology::Backend::VirtioGpu) {
            out[n++] = CapSpec{CapKind::MMIO, topo.virtio_mmio_phys,
                               topo.virtio_mmio_size, 0, 0, 0, 0,
                               CapTag::VIRTIO_MMIO};
            out[n++] = CapSpec{CapKind::IRQ, 0, 0, topo.virtio_irq, 0, 0, 0,
                               CapTag::VIRTIO_IRQ};
            out[n++] = CapSpec{CapKind::DMA_REGION, 0,
                               2 * arch::PAGE_SIZE, 0, 0, 0, 0,
                               CapTag::DMA_REGION};
        } else {
            out[n++] = CapSpec{CapKind::MMIO, topo.fwcfg_mmio_phys,
                               topo.fwcfg_mmio_size, 0, 0, 0, 0,
                               CapTag::FWCFG_MMIO};
            out[n++] = CapSpec{CapKind::DMA_REGION, 0,
                               2 * arch::PAGE_SIZE, 0, 0, 0, 0,
                               CapTag::DMA_REGION};
        }
#endif
        (void)transport;
        return n;
    }
    case PdRole::BLOCK:
        // Retired (#476): block-srv is the sole block owner; drv-block is
        // not registered/spawned (legacy files deleted in S5).
        return 0;
    case PdRole::NET: {
        // NET PD row (#476 S3): parse by tag, never fixed index:
        //   NET_MMIO          virtio transport window (HAL topology only)
        //   NET_IRQ           IRQ / MSI-X cap (x86 MSI-X when present)
        //   NET_DMA           IOMMU DMA domain grant (x86_64 VT-d gate)
        //   NET_RX_RING       kernel-consumed RX descriptor SHM ring
        //   NET_TX_RING       kernel-produced TX descriptor SHM ring
        //   NET_SHARED_WINDOW packet slots + virtqueue staging window
        // Zero caps is the explicit degraded no-device row: no topology
        // captured, or no DMA gate (x86_64 VT-d absent / aarch64 SMMU #168 /
        // riscv IOMMU #577 pending -> fail-closed no device caps;
        // sdf_zero_caps_allowed).
        if (!g_net_present || g_net_mmio_phys == 0 ||
            g_net_mmio_size == 0) {
            return 0;
        }
        if (!kernel::iommu::IoMmuManager::probe()) {
            return 0;
        }
        if (!g_net_msix && g_net_irq_vector == 0) {
            return 0;
        }
        uint64_t n = 0;
        if (n + 6 > kMaxCapsPerRole) {
            return 0;
        }
        out[n++] = CapSpec{CapKind::MMIO, g_net_mmio_phys,
                           g_net_mmio_size, 0, 0, 0, 0,
                           CapTag::NET_MMIO};
        if (g_net_msix) {
            out[n++] = CapSpec{CapKind::MSIX, 0, 0, 0, 0, g_net_pci_bdf,
                               0, CapTag::NET_IRQ};
        } else {
            out[n++] = CapSpec{CapKind::IRQ, 0, 0, g_net_irq_vector, 0, 0,
                               0, CapTag::NET_IRQ};
        }
        out[n++] = CapSpec{CapKind::DMA, 0, 0, 0, 0, 0, 0,
                           CapTag::NET_DMA};
        out[n++] = CapSpec{CapKind::SHM, 0,
                           kNetRxRingPages * arch::PAGE_SIZE, 0, 0, 0, 0,
                           CapTag::NET_RX_RING};
        out[n++] = CapSpec{CapKind::SHM, 0,
                           kNetTxRingPages * arch::PAGE_SIZE, 0, 0, 0, 0,
                           CapTag::NET_TX_RING};
        out[n++] = CapSpec{CapKind::DMA_REGION, 0,
                           kNetSharedWindowPages * arch::PAGE_SIZE, 0, 0,
                           0, 0, CapTag::NET_SHARED_WINDOW};
        return n;
    }
    case PdRole::VFS_SRV: {
        // VFSD row (#476 S4): control DMA_REGION (4 pages, TAG_VFS_CONTROL)
        // + up to 3 initrd DMA_REGION chunks (each <= 2 MiB,
        // TAG_VFS_INITRD_CHUNK, order-indexed).  The kernel copies the
        // linked initrd image into the chunks via HHDM at compose.  The
        // row carries no device caps (MMIO/IRQ/DMA-device), so
        // sdf_policy_only still holds.  An oversized initrd fails closed
        // (row metadata returns zero; sdf_compose refuses explicitly).
        uint64_t n = 0;
        out[n++] = CapSpec{CapKind::DMA_REGION, 0,
                           kernel::vfs_client::kControlPages *
                               arch::PAGE_SIZE,
                           0, 0, 0, 0, CapTag::VFS_CONTROL};
        if (kernel::boot_image::initrd_oversize()) {
            return 0;
        }
        const uint64_t chunks = kernel::boot_image::initrd_chunk_count();
        if (chunks > CONFIG_VFS_INITRD_MAX_CHUNKS) {
            return 0;
        }
        for (uint64_t i = 0; i < chunks; ++i) {
            const uint64_t size = kernel::boot_image::initrd_chunk_size(i);
            if (size == 0 || size > CONFIG_USER_SHM_REGION_SIZE ||
                n >= kMaxCapsPerRole) {
                return 0;
            }
            out[n++] = CapSpec{CapKind::DMA_REGION, 0, size, 0, 0, 0, 0,
                               CapTag::VFS_INITRD_CHUNK};
        }
#if CONFIG_BLOCK_SRV
        // #476 S5-A: 1-page FRAME alias into the boot-lifetime block shared
        // backing data page (block_phys + block_srv::kBlockDataOffset).  Omitted when
        // the backing allocation failed (VFSD still binds, FAT32 degraded).
        if (g_block_shared_phys != 0 && g_block_shared_pages != 0) {
            if (n >= kMaxCapsPerRole) {
                return 0;
            }
            out[n++] = CapSpec{CapKind::FRAME,
                               g_block_shared_phys + block_srv::kBlockDataOffset,
                               arch::PAGE_SIZE, 0, 0, 0, 0,
                               CapTag::VFS_BLOCK_SHARED};
        }
#endif
        return n;
    }
    case PdRole::BLOCK_SRV: {
        // Block-storage server row (issue #47 step-b2; #476 S4 tags):
        // order [BLOCK_SHARED, BLOCK_MMIO, BLOCK_IRQ].  x86_64 ATA PIO
        // command/control port caps + IRQ caps; AHCI MSI variant when
        // captured; aarch64/riscv64 virtio-blk only behind the probed
        // IOMMU gate (#168/#577 pending -> degraded zero).  The shared
        // 4-page sector/queue window is the first cap.  Degraded rows
        // compose zero caps (explicit allowlist, logged by caller).
        uint64_t n = 0;
#if CONFIG_BLOCK_SRV
        // #476 S5-A: backing is allocated once at boot/compose; sdf_row is
        // a pure query.  Absent backing => capless degraded row (allowed by
        // sdf_zero_caps_allowed(BLOCK_SRV)); block I/O fails closed.
        if (g_block_shared_phys == 0 || g_block_shared_pages == 0) {
            return 0;
        }
        if (n < kMaxCapsPerRole) {
            out[n++] = CapSpec{CapKind::FRAME, g_block_shared_phys,
                               g_block_shared_pages * arch::PAGE_SIZE, 0, 0,
                               0, 0, CapTag::BLOCK_SHARED};
        }
#else
        return 0;
#endif
#if defined(CONFIG_ARCH_X86_64)
#if CONFIG_BLOCK_SRV_AHCI_MSI
        if (g_block_ahci_valid && n + 2 <= kMaxCapsPerRole &&
            g_block_mmio_count > 0 && g_block_mmio[0].addr != 0) {
            out[n] = CapSpec{CapKind::MMIO, g_block_mmio[0].addr,
                             g_block_mmio[0].size, 0, 0, 0, 0,
                             CapTag::BLOCK_MMIO};
            ++n;
            out[n] = CapSpec{CapKind::MSIX, 0, 0, 0, 0, g_block_ahci_bdf,
                             0, CapTag::BLOCK_IRQ};
            ++n;
            return n;
        }
#endif
        const uint64_t ports[4] = {0x1F0, 0x170, 0x3F6, 0x376};
        const uint64_t counts[4] = {8, 8, 1, 1};
        for (uint64_t i = 0; i < 4 && n < kMaxCapsPerRole; ++i) {
            out[n++] = CapSpec{CapKind::MMIO, ports[i], counts[i], 0, 1,
                               0, 0, CapTag::BLOCK_MMIO};
        }
        if (n < kMaxCapsPerRole) {
            out[n++] = CapSpec{CapKind::IRQ, 0x1F0, 0, 46, 0, 0, 0,
                               CapTag::BLOCK_IRQ};
        }
        if (n < kMaxCapsPerRole) {
            out[n++] = CapSpec{CapKind::IRQ, 0x170, 0, 47, 0, 0, 0,
                               CapTag::BLOCK_IRQ};
        }
#else
        // aarch64/riscv64: no probed IOMMU -> degraded device caps, but the
        // FRAME BLOCK_SHARED cap remains (VFSD binds; FAT32 live bit 0).
        if (!kernel::iommu::IoMmuManager::probe() ||
            g_block_mmio_count == 0 || g_block_irq_vector == 0) {
            return n;
        }
        if (n < kMaxCapsPerRole) {
            CapSpec mmio = g_block_mmio[0];
            mmio.tag = CapTag::BLOCK_MMIO;
            out[n++] = mmio;
        }
        if (n < kMaxCapsPerRole) {
            const uint32_t irq_vec =
                static_cast<uint32_t>(g_block_irq_vector);
            if (arch::irq_cap_vector_valid(static_cast<uint16_t>(irq_vec))) {
                out[n++] = CapSpec{CapKind::IRQ, g_block_irq_phys, 0,
                                   irq_vec, 0, 0, 0, CapTag::BLOCK_IRQ};
            } else {
                return n;
            }
        }
#endif
        return n;
    }
    case PdRole::TERM_SRV:
        // Emulation policy only (issue #51): serial TX/RX + fb present are
        // borrowed kernel mechanisms, never owned caps. The row is the
        // empty set by structural rule (see sdf_policy_only).
        return 0;
    case PdRole::LOG_SRV:
        // Log sink policy only (issue #51): Klog/Dmesg sink + drop/meter.
        // No device caps ever; same structural rule as TERM_SRV.
        return 0;
    case PdRole::CAP_BROKER:
        // Delegation policy only (issue #240): broker-allows /
        // kernel-enforces over a cached per-CNode word. No device caps
        // ever; the row is the empty set by structural rule.
        return 0;
    case PdRole::WDOG_MON:
        // Supervision policy only (issue #390): monitor-composes-policy
        // over the kernel tick-scan + death pulses + watchdogd base.
        // No device caps ever; the row is the empty set by rule.
        return 0;
    case PdRole::PROCFS_SRV:
        // Render policy only (issue #54): renders stay in-kernel
        // pre-flip (vfsd PROCFS_RENDER=7 probe retains sole ownership).
        // No device caps ever; the row is the empty set by rule.
        return 0;
    case PdRole::PROC_MGR:
        // Process policy only (issue #564, strangler step a): the
        // mechanism stays in-kernel pre-flip (all seven ops on the
        // kernel path with CONFIG_PROC_MGR=0). No device caps ever;
        // the row is the empty set by structural rule (Stage B wires
        // the verdict path).
        return 0;
    case PdRole::TIMER_SRV:
        // Message-only policy (issue #194): no device caps ever (the
        // RTC device stays owned by drv-rtc via its own row); the row
        // is the empty set by structural rule (see sdf_policy_only).
        return 0;
    case PdRole::SUPERVISOR:
        // Policy-only skeleton (issue #191, M5): the in-kernel supervisor
        // holds no device caps; its channels ride the task notify.
        // Zero-cap by structural rule (see sdf_policy_only).
        return 0;
    case PdRole::SYNC_SRV:
        // Message-only policy (issue #565, F12): sync state lives in the
        // PD's static table, wake delivery rides the caller notify.
        // No device caps ever; the row is the empty set by structural
        // rule (see sdf_policy_only).
        return 0;
    case PdRole::SHM_MGR:
        // Bind-authority policy only (issue #567, F14): SHM bind
        // decisions + ring epochs live in the PD's static table; the
        // kernel keeps page-table/PMM mechanism. No device caps ever;
        // the row is the empty set by structural rule.
        return 0;
    case PdRole::ENTROPY_SRV:
        // Draw-authority policy only (issue #566, F13): draw authority +
        // seed material live in the PD static tables; the CSPRNG and the
        // user copy are kernel mechanism. No device caps ever; the row
        // is the empty set by structural rule.
        return 0;
    case PdRole::SCHED_POLICY_SRV:
        // Placement-verdict policy only (issue #568, F15): envelope +
        // cross-family authority + churn budget live in the PD static
        // tables; the clamp chain, the admission arithmetic and the
        // mutation are kernel mechanism (§3.5). No device caps ever; the
        // row is the empty set by structural rule.
        return 0;
    }
    return 0;
}
bool sdf_zero_caps_allowed(PdRole role) {
    // Explicit allowlist: VFS_SRV + TERM_SRV + LOG_SRV + CAP_BROKER +
    // WDOG_MON + PROCFS_SRV + PROC_MGR + TIMER_SRV + SUPERVISOR + SYNC_SRV
    // + SHM_MGR + ENTROPY_SRV + SCHED_POLICY_SRV (empty sets by design),
    // degraded BLOCK_SRV (no controller/IOMMU captured) and degraded NET
    // (no NIC captured or no DMA gate off-x86) may start capless.
    // Every other zero-cap row is a compose failure.
    return role == PdRole::VFS_SRV || role == PdRole::TERM_SRV ||
           role == PdRole::LOG_SRV || role == PdRole::BLOCK_SRV ||
           role == PdRole::NET ||
           role == PdRole::CAP_BROKER || role == PdRole::WDOG_MON ||
           role == PdRole::PROCFS_SRV || role == PdRole::PROC_MGR ||
           role == PdRole::TIMER_SRV || role == PdRole::SUPERVISOR ||
           role == PdRole::SYNC_SRV || role == PdRole::SHM_MGR ||
           role == PdRole::ENTROPY_SRV || role == PdRole::SCHED_POLICY_SRV;
}
bool sdf_policy_only(PdRole role) {
    // Structural no-double-ownership rule (issues #47/#51, #240, #390,
    // #54, #564, #194, #191, #565, #567, #566, #568): policy-only roles must
    // never hold device caps. The #48 SDF boundary test consumes this
    // predicate directly.
    return role == PdRole::VFS_SRV || role == PdRole::TERM_SRV ||
           role == PdRole::LOG_SRV || role == PdRole::CAP_BROKER ||
           role == PdRole::WDOG_MON || role == PdRole::PROCFS_SRV ||
           role == PdRole::PROC_MGR || role == PdRole::TIMER_SRV ||
           role == PdRole::SUPERVISOR || role == PdRole::SYNC_SRV ||
           role == PdRole::SHM_MGR || role == PdRole::ENTROPY_SRV ||
           role == PdRole::SCHED_POLICY_SRV;
}
bool sdf_role_cap(PdRole role, uint64_t idx, int &slot, uint32_t &gen) {
    pd_registry::CapRecord rec{};
    if (!pd_registry::get_role_cap(role, idx, rec)) {
        return false;
    }
    slot = rec.slot;
    gen = rec.gen;
    return true;
}
bool sdf_compose(TaskControlBlock &task, PdRole role) {
    CapSpec specs[kMaxCapsPerRole] = {};
    // Issue #191 (S1) + #646 (S2, INV-B): clear the persisted slot cells
    // at (re)compose start — the FIRST side effect, ahead of every refusal
    // below (count guard, sdf_check_bounds, policy-only, fail-safe,
    // zero-cap). They are written only on success at the end of this
    // function, so a refused rebind would otherwise leave the dead PD's
    // (slot, gen) pairs published and sdf_role_cap() would keep conveying
    // them to kernel→PD BIND; after any refused compose the role publishes
    // nothing and BIND keeps its raw fallback.
    // DO NOT move this below a refusal — that is the #191/#646 defect
    // shape.  #476 S1: the generalized pd_registry record set (slot/gen/
    // tag/kind/phys/size/pages/vector/bdf/msix) is cleared as one unit
    // under the registry's short Leaf lock; nothing is republished until
    // the whole row composed.
    pd_registry::clear_role_caps(role);
    if (role == PdRole::VFS_SRV && boot_image::initrd_oversize()) {
        return false; // fail closed: initrd exceeds CONFIG_VFS_INITRD_MAX_BYTES
    }
#if CONFIG_BLOCK_SRV
    if (role == PdRole::BLOCK_SRV || role == PdRole::VFS_SRV) {
        (void)ensure_block_shared_backing();
    }
#endif
#if CONFIG_DRIVER_PD_FB
    // SDF mint allocates the single contiguous PMM scanout backing for
    // RAM-backed displays before the FB row is built; degraded/no-SMMU
    // builds leave scanout_phys zero and the row returns channel caps
    // only (console client refuses to bind -> serial-only fallback).
    if (role == PdRole::FB) {
        (void)display_topology::ensure_scanout_backing();
    }
#endif
    const uint64_t count = sdf_row(role, specs);
    if (count > kMaxCapsPerRole) {
        return false;
    }
    // Compose-time demand check (INV-MK-2, F10): refuse the row before a
    // single cap mints when its declared demand exceeds any configured
    // bound. Fail closed, nothing installed. The count > kMaxCapsPerRole
    // guard above stays as the stack-array bound.
    errors::SdfError bound_err = errors::SDF_ERR_OK;
    if (!sdf_check_bounds(role, specs, count, bound_err)) {
        (void)bound_err;
        log::dmesg_push_sev(
            log::ErrorSubsystem::TASK, log::kDmesgBase_TASK + 10,
            log::LogSeverity::ERROR, "sdf: row demand exceeds bound", count);
        return false;
    }
    if (sdf_policy_only(role) && count != 0) {
        // Structural no-double-ownership (issues #47/#51): a policy-only
        // row must never carry DEVICE caps (IRQ/MSIX/MMIO/DMA). Memory
        // caps (FRAME/SHM/DMA_REGION — fresh user frames, no device
        // authority) are allowed: VFS_SRV carries its data window this
        // way (issue #47 step-b3). Fail closed, never compose.
        for (uint64_t i = 0; i < count; ++i) {
            const auto kind = specs[i].kind;
            if (kind == CapKind::IRQ || kind == CapKind::MSIX ||
                kind == CapKind::MMIO || kind == CapKind::DMA) {
                return false;
            }
        }
    }
    // R-FAILSAFE per-row refusal (issue #634, spec §9.3): a row that
    // declares no fail-safe contribution never composes. Mirrors the
    // sdf_check_bounds refusal shape above. The slot clear runs at
    // function start (INV-B, #191/#646), so a refused rebind still drops
    // the dead PD's (slot, gen) pairs; TX-ring/frame cells clear later
    // for rows that proceed.
    // Payload columns attach at M12; the probe stays a pure switch.
    uint32_t failsafe_bit = 0;
    if (!sdf_role_failsafe(role, failsafe_bit)) {
        log::dmesg_push_sev(log::ErrorSubsystem::TASK,
                             log::kDmesgBase_TASK + 24,
                             log::LogSeverity::ERROR,
                             "sdf: no fail-safe contribution",
                             static_cast<uint64_t>(role));
        return false;
    }
    (void)failsafe_bit; // M12: safe-output/quiesce payload columns attach here.
    if (count == 0) {
        // Zero-cap rows compose empty only on the explicit allowlist
        // (planned console PD migration); anything else is a fail-closed
        // compose failure.
        return sdf_zero_caps_allowed(role);
    }
#if NEXIOS_SDF_COMPOSE_ENABLED
    int slots[kMaxCapsPerRole] = {};
    for (uint64_t i = 0; i < kMaxCapsPerRole; ++i) {
        slots[i] = -1;
    }
    uint32_t gens[kMaxCapsPerRole] = {};
    g_last_shm_phys = 0;
    g_last_shm_pages = 0;
    g_last_dma_phys = 0;
    g_last_dma_pages = 0;
    uint64_t dma_phys[kMaxCapsPerRole] = {};
    uint64_t dma_pages[kMaxCapsPerRole] = {};
    uint64_t shm_phys[kMaxCapsPerRole] = {};
    uint64_t shm_pages[kMaxCapsPerRole] = {};
    for (uint64_t i = 0; i < count; ++i) {
        const int slot = mint_one(task, specs[i], &gens[i]);
        if (slot < 0) {
            rollback(task, slots, i);
            return false;
        }
        slots[i] = slot;
        if (specs[i].kind == CapKind::DMA_REGION) {
            dma_phys[i] = g_last_dma_phys;
            dma_pages[i] = g_last_dma_pages;
        } else if (specs[i].kind == CapKind::SHM) {
            shm_phys[i] = g_last_shm_phys;
            shm_pages[i] = g_last_shm_pages;
        }
    }
    // #476 S4: VFSD initrd chunk copy via HHDM at compose.  The row's
    // TAG_VFS_INITRD_CHUNK DMA_REGION caps are fresh user frames; copy
    // each chunk's initrd slice into its HHDM alias (bounded by the
    // CONFIG_VFS_INITRD_MAX_BYTES/CHUNKS budget).  Roll back the whole
    // row on copy failure (fail-closed, nothing published).
    if (role == PdRole::VFS_SRV) {
        uint64_t chunk_index = 0;
        for (uint64_t i = 0; i < count; ++i) {
            if (specs[i].kind != CapKind::DMA_REGION ||
                specs[i].tag != CapTag::VFS_INITRD_CHUNK) {
                continue;
            }
            const uint64_t len = boot_image::initrd_chunk_size(chunk_index);
            const uint64_t off = chunk_index * CONFIG_USER_SHM_REGION_SIZE;
            if (len == 0 || dma_phys[i] == 0 ||
                !boot_image::copy_initrd(
                    off,
                    reinterpret_cast<uint8_t *>(arch::HHDM_OFFSET +
                                                dma_phys[i]),
                    len)) {
                rollback(task, slots, count);
                return false;
            }
            ++chunk_index;
        }
    }
    // Publish the generalized per-cap record set into pd_registry: (slot,
    // gen, tag, kind, addr/phys, size, pages, vector, bdf, msix) per
    // index, written only after the whole row composes (all-or-nothing —
    // a failed row leaves the role records cleared).
    pd_registry::CapRecord recs[kMaxCapsPerRole] = {};
    for (uint64_t i = 0; i < count; ++i) {
        pd_registry::CapRecord &rec = recs[i];
        rec.slot = slots[i];
        rec.gen = gens[i];
        rec.tag = static_cast<uint8_t>(specs[i].tag);
        rec.kind = static_cast<uint8_t>(specs[i].kind);
        rec.vector = specs[i].vector;
        rec.pci_bdf = specs[i].pci_bdf;
        rec.msix_entry = specs[i].msix_entry;
        rec.size = specs[i].size;
        if (specs[i].kind == CapKind::SHM) {
            rec.addr = shm_phys[i];
            rec.pages = shm_pages[i];
        } else if (specs[i].kind == CapKind::DMA_REGION) {
            rec.addr = dma_phys[i];
            rec.pages = dma_pages[i];
        } else if (specs[i].kind == CapKind::FRAME) {
            rec.addr = specs[i].addr;
            rec.pages = (specs[i].size + arch::PAGE_SIZE - 1) /
                        arch::PAGE_SIZE;
        } else {
            rec.addr = specs[i].addr;
        }
    }
    if (!pd_registry::publish_role_caps(role, recs, count)) {
        rollback(task, slots, count);
        return false;
    }
    // Row budget installs on the composed task only after the
    // rollback-committed end of the mint loop (all-or-nothing: a failed
    // row never carries a raised budget).
    task.set_object_budget(sdf_role_bounds(role).object_budget);
    return true;
#else
    // No PD/server knob set in this build: nothing can consume a minted
    // row and the mint machinery is not compiled - a cap-bearing row fails
    // closed, nothing installed, no partial state.
    (void)task;
    return false;
#endif
}
bool sdf_rebind(TaskControlBlock &task, PdRole role) {
    // Restart path: disposal (revoke + drain) is owned by the caller;
    // re-derive only — never inherit a domain, vector, or mapping.
    return sdf_compose(task, role);
}
bool pd_owns_device(PdRole role) {
    switch (role) {
    case PdRole::SERIAL:
        return CONFIG_DRIVER_PD_SERIAL != 0;
    case PdRole::KBD:
        return CONFIG_DRIVER_PD_KBD != 0;
    case PdRole::RTC:
        return CONFIG_DRIVER_PD_RTC != 0;
    case PdRole::FB:
        return CONFIG_DRIVER_PD_FB != 0;
    case PdRole::BLOCK:
        return CONFIG_DRIVER_PD_BLOCK != 0;
    case PdRole::NET:
        return CONFIG_DRIVER_PD_NET != 0;
    case PdRole::VFS_SRV:
        return CONFIG_VFS_SRV != 0;
    case PdRole::BLOCK_SRV:
        return CONFIG_BLOCK_SRV != 0;
    case PdRole::TERM_SRV:
    case PdRole::LOG_SRV:
    case PdRole::CAP_BROKER:
    case PdRole::WDOG_MON:
    case PdRole::PROCFS_SRV:
    case PdRole::PROC_MGR:
    case PdRole::TIMER_SRV:
    case PdRole::SUPERVISOR:
    case PdRole::SYNC_SRV:
    case PdRole::SHM_MGR:
    case PdRole::ENTROPY_SRV:
    case PdRole::SCHED_POLICY_SRV:
        // Policy-only PDs never own devices (structural rule).
        return false;
    }
    return false;
}
RowBounds sdf_role_bounds(PdRole role) {
    // Values-only over the existing rows (F10 mechanism). Unknown roles
    // read zero bounds (fail closed downstream). M5 (#191): the
    // SUPERVISOR row reads the infra object budget (256, Q7) and a
    // 16-watch quota (the watched set is the daemon table, §10 D8
    // spares); declared_* values state the row's own demand.
    RowBounds row{};
    const uint64_t idx = static_cast<uint64_t>(role);
    if (idx >= kPdRoleCount) {
        return row;
    }
    row.max_caps = static_cast<uint32_t>(kMaxCapsPerRole);
    row.object_budget = static_cast<uint32_t>(CONFIG_MAX_PER_TASK_OBJECTS);
    row.untyped_quota = 0;
    row.death_watches = 0;
    row.declared_caps = static_cast<uint32_t>(kMaxCapsPerRole);
    row.declared_channels = 0;
    row.declared_watches = 0;
    row.declared_untyped = 0;
    if (role == PdRole::SUPERVISOR) {
        row.object_budget =
            static_cast<uint32_t>(CONFIG_MAX_PER_TASK_OBJECTS_INFRA);
        row.death_watches = static_cast<uint32_t>(CONFIG_MAX_DAEMONS);
        row.declared_channels = 1;
        row.declared_watches = static_cast<uint32_t>(CONFIG_MAX_DAEMONS);
    }
    return row;
}
bool sdf_check_bounds(PdRole role, const CapSpec *specs, uint64_t count,
                      errors::SdfError &err_out) {
    err_out = errors::SDF_ERR_OK;
    if (count > 0 && specs == nullptr) {
        err_out = errors::SDF_ERR_BOUND_EXCEEDED;
        return false;
    }
    const RowBounds row = sdf_role_bounds(role);
    if (count > row.max_caps) {
        err_out = errors::SDF_ERR_ROW_TOO_WIDE;
        return false;
    }
    if (count + kRowReservedSlots >
        static_cast<uint64_t>(CONFIG_CSLOT_COUNT)) {
        err_out = errors::SDF_ERR_CSPACE_EXCEEDED;
        return false;
    }
    // Issue #191: the old `count > row.object_budget` line compared a cap
    // count against an object budget — removed (that conflation is why
    // INV-MK-2 reads PARTIAL). The row ceiling is checked against the
    // set_object_budget clamp instead (check d below).
    if (row.object_budget >
        static_cast<uint32_t>(CONFIG_MAX_PER_TASK_OBJECTS_INFRA)) {
        err_out = errors::SDF_ERR_OBJECTS_EXCEEDED;
        return false;
    }
    if (row.declared_watches >
        static_cast<uint32_t>(CONFIG_CAP_MAX_DEATH_WATCHES)) {
        err_out = errors::SDF_ERR_BOUND_EXCEEDED;
        return false;
    }
    if (row.declared_untyped >
        static_cast<uint32_t>(CONFIG_CAP_MAX_UNTYPED)) {
        err_out = errors::SDF_ERR_BOUND_EXCEEDED;
        return false;
    }
    if (row.declared_channels > kMaxChannelsPerRole) {
        err_out = errors::SDF_ERR_BOUND_EXCEEDED;
        return false;
    }
    return true;
}
RestartClass sdf_role_restart_class(PdRole role) {
    // §9.3 classes, issue #191. SUPERVISOR is Critical (no restart; the
    // Q12 two-phase lands at M12). Every other composed role is
    // Restartable. Out-of-enum values answer Critical (fail closed).
    switch (role) {
    case PdRole::SUPERVISOR:
        return RestartClass::Critical;
    case PdRole::SERIAL:
    case PdRole::KBD:
    case PdRole::RTC:
    case PdRole::FB:
    case PdRole::BLOCK:
    case PdRole::NET:
    case PdRole::VFS_SRV:
    case PdRole::BLOCK_SRV:
    case PdRole::TERM_SRV:
    case PdRole::LOG_SRV:
    case PdRole::CAP_BROKER:
    case PdRole::WDOG_MON:
    case PdRole::PROCFS_SRV:
    case PdRole::PROC_MGR:
    case PdRole::TIMER_SRV:
        return RestartClass::Restartable;
    case PdRole::SYNC_SRV:
        // Message-only sync PD (issue #565, F12): restartable — the Q12
        // critical set is supervisor + mem-mgr only.
        return RestartClass::Restartable;
    case PdRole::SHM_MGR:
        // Bind-authority PD (issue #567, F14): restartable — the Q12
        // critical set is supervisor + mem-mgr only.
        return RestartClass::Restartable;
    case PdRole::ENTROPY_SRV:
        // Draw-authority PD (issue #566, F13): restartable — the Q12
        // critical set is supervisor + mem-mgr only.
        return RestartClass::Restartable;
    case PdRole::SCHED_POLICY_SRV:
        // Placement-verdict PD (issue #568, F15): restartable — the Q12
        // critical set is supervisor + mem-mgr only (a policy PD must
        // never be Critical; D6-3 keeps SET_AFFINITY alive without it).
        return RestartClass::Restartable;
    }
    return RestartClass::Critical;
}
bool sdf_role_failsafe(PdRole role, uint32_t &bit_out) {
    // Issue #191: declaration probe for §9.3 R-MEM. Every composed role
    // declares a fail-safe contribution at M5 (the safe-output/quiesce
    // payload columns land at M12 — see the M12 marker below).
    // M12: payload columns (safe outputs, quiesce order) hang off this bit.
    // Fail-closed (issue #634): the bit reads 0 unless a declared arm
    // sets it, so an unknown role never inherits a stale declaration.
    bit_out = 0;
    switch (role) {
    case PdRole::SERIAL:
    case PdRole::KBD:
    case PdRole::RTC:
    case PdRole::FB:
    case PdRole::BLOCK:
    case PdRole::NET:
    case PdRole::VFS_SRV:
    case PdRole::BLOCK_SRV:
    case PdRole::TERM_SRV:
    case PdRole::LOG_SRV:
    case PdRole::CAP_BROKER:
    case PdRole::WDOG_MON:
    case PdRole::PROCFS_SRV:
    case PdRole::PROC_MGR:
    case PdRole::TIMER_SRV:
    case PdRole::SUPERVISOR:
    case PdRole::SYNC_SRV:
    case PdRole::SHM_MGR:
    case PdRole::ENTROPY_SRV:
    case PdRole::SCHED_POLICY_SRV:
        bit_out = 1;
        return true;
    }
    return false;
}
uint64_t sdf_role_channels(PdRole role, ChannelSpec *out) {
    // Issue #191: SUPERVISOR declares one DEATH_NOTIFY channel; every
    // other role declares none at M5 (channels mint at M12).
    if (role == PdRole::SUPERVISOR) {
        if (out != nullptr) {
            out[0].kind = ChannelKind::DEATH_NOTIFY;
            out[0].reserved = 0;
        }
        return 1;
    }
    return 0;
}
bool sdf_check_composition(errors::SdfError &err_out) {
    // Issue #191: the exact INV-MK-2 close. Pure, no locks, no state.
    // Sums every role's declared demand against the §7.3 system bounds
    // and requires a restart class per role plus a fail-safe
    // contribution per Critical/Restartable row (§9.3 R-MEM).
    err_out = errors::SDF_ERR_OK;
    uint64_t sum_untyped = 0;
    uint64_t sum_watches = 0;
    for (uint64_t r = 0; r < kPdRoleCount; ++r) {
        const PdRole role = static_cast<PdRole>(r);
        const RowBounds bounds = sdf_role_bounds(role);
        sum_untyped += bounds.declared_untyped;
        sum_watches += bounds.declared_watches;
        if (bounds.declared_caps + kRowReservedSlots >
            static_cast<uint64_t>(CONFIG_CSLOT_COUNT)) {
            err_out = errors::SDF_ERR_CSPACE_EXCEEDED;
            return false;
        }
        if (bounds.object_budget >
            static_cast<uint32_t>(CONFIG_MAX_PER_TASK_OBJECTS_INFRA)) {
            err_out = errors::SDF_ERR_OBJECTS_EXCEEDED;
            return false;
        }
        // Every role has a restart class by construction (the switch is
        // total: known roles map, unknown answer Critical) — the refusal
        // below fires only if a future role is left unmapped.
        const RestartClass cls = sdf_role_restart_class(role);
        if (cls != RestartClass::Critical &&
            cls != RestartClass::Restartable && cls != RestartClass::Client) {
            err_out = errors::SDF_ERR_RESTART_CLASS_MISSING;
            return false;
        }
        if (cls == RestartClass::Critical ||
            cls == RestartClass::Restartable) {
            uint32_t bit = 0;
            if (!sdf_role_failsafe(role, bit)) {
                err_out = errors::SDF_ERR_FAILSAFE_MISSING;
                return false;
            }
        }
    }
    if (sum_untyped > static_cast<uint64_t>(CONFIG_CAP_MAX_UNTYPED)) {
        err_out = errors::SDF_ERR_COMPOSITION_EXCEEDED;
        return false;
    }
    if (sum_watches >
        static_cast<uint64_t>(CONFIG_CAP_MAX_DEATH_WATCHES)) {
        err_out = errors::SDF_ERR_COMPOSITION_EXCEEDED;
        return false;
    }
    return true;
}
} // namespace sdf
} // namespace kernel

