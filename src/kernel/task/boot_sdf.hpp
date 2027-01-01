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

/// @file boot_sdf.hpp
/// @brief Static system architecture (SDF) rows for driver PDs (issue #48).
///        Row metadata and the compose refusal contract are build-invariant
///        (compiled in every configuration, issue #655); only the mint
///        tail is knob-gated.
///        Declares exactly which caps each driver PD receives at boot:
///        IrqCap/MsixCap (own vector only), MmioCap (own BARs), IoMmuDmaCap
///        (DMA domain), FrameCap (fb scanout RAM, not a BAR), SHM channels.
///        compose is all-or-nothing (CNode::install chain with rollback on
///        any failure); rebind re-derives after disposal (never inherits).
///        No test files touched; no runtime `if` on the PD knobs here —
///        callers gate row installation per role.

#include <types.hpp>
#include <kernel/nexios_config.h>
#include <kernel/task/sdf_errors.hpp>
#include <kernel/memory/mem_handover_errors.hpp>
#include <kernel/ipc/ipc_errors.hpp>

namespace kernel {

struct TaskControlBlock;

namespace sdf {

/// @brief Capability kinds an SDF row can mint.
enum class CapKind : uint8_t {
    IRQ = 0,    ///< IrqCap on @p vector (arch IRQ number).
    MSIX = 1,   ///< MsidCap path reserved (PCI MSI-X entry; opt data).
    MMIO = 2,   ///< MmioCap on [@p addr, @p size) (@p io_port selects IO).
    DMA = 3,    ///< IoMmuDmaCap domain grant (no payload).
    FRAME = 4,  ///< FrameCap pin (fb scanout RAM; folio pages).
    SHM = 5,    ///< TX-ring channel endpoint (issue #51 step-c-prime:
                ///< fresh user frames + FrameCap pin, installed in the PD
                ///< CSpace; kernel producer uses the HHDM alias).
    DMA_REGION = 6, ///< Shared data window (issue #47 step-b1).
    CNODE = 7,      ///< Borrowed client CNode cap (GRANT right).
    ENDPOINT = 8,   ///< Notify endpoint cap (mem-mgr doorbell/pressure).
};

/// @brief Role-cap semantic tags (#476 S0 vocabulary).  The tag identifies
///        the purpose of a row slot independently of its CapKind, so clients
///        parse BIND_CAP descriptors by tag rather than fixed index padding.
///        Mirrored byte-for-byte in userspace/driver_pd.h as
///        DRV_CAP_TAG_* constants (keep in sync).
enum class CapTag : uint8_t {
    NONE = 0,
    SERIAL_UART = 1,      ///< SERIAL row: UART port/MMIO hardware cap
    SERIAL_TX = 2,        ///< SERIAL row: TX SHM ring
    SERIAL_RX = 3,        ///< SERIAL row: RX SHM ring
    KBD_IRQ = 4,          ///< KBD row: keyboard IRQ
    KBD_MMIO = 5,         ///< KBD row: keyboard controller port/MMIO
    KBD_INPUT = 6,        ///< KBD row: input ring SHM
    RTC_MMIO = 7,         ///< RTC row: RTC device MMIO/port
    RTC_IRQ = 8,          ///< RTC row: RTC IRQ (when present)
    CONSOLE_RING = 9,     ///< FB row: console text SHM ring
    CONSOLE_STATUS = 10,  ///< FB row: console status DMA_REGION
    SCANOUT = 11,         ///< FB row: scanout MMIO/FRAME chunk
    VIRTIO_MMIO = 12,     ///< FB/NET row: virtio-mmio transport window
    VIRTIO_IRQ = 13,      ///< FB/NET row: virtio device IRQ
    FWCFG_MMIO = 14,      ///< FB row: ramfb fw_cfg MMIO window
    DMA_REGION = 15,      ///< Generic DMA window (queue/command/console)
    VFS_CONTROL = 16,     ///< VFS_SRV row: 4-page control staging window
    VFS_INITRD_CHUNK = 17,///< VFS_SRV row: chunked initrd copy window
    BLOCK_SHARED = 18,    ///< BLOCK_SRV row: shared block data window
    BLOCK_MMIO = 19,      ///< BLOCK_SRV row: controller MMIO/port caps
    BLOCK_IRQ = 20,       ///< BLOCK_SRV row: block IRQ/MSI-X cap
    NET_MMIO = 21,        ///< NET row: virtio-net MMIO window
    NET_IRQ = 22,         ///< NET row: net IRQ/MSI-X cap
    NET_DMA = 23,         ///< NET row: DMA domain/queue region
    NET_RX_RING = 24,     ///< NET row: RX ring SHM/DMA region
    NET_TX_RING = 25,     ///< NET row: TX ring SHM/DMA region
    NET_SHARED_WINDOW = 26,///< NET row: shared packet window
    VFS_BLOCK_SHARED = 27, ///< VFS_SRV row: 1-page FRAME alias to the
                           ///< boot-lifetime block shared data page
    MEM_DOORBELL = 28,     ///< MEM_MGR row: region-return doorbell endpoint
    MEM_PRESSURE_EP = 29,  ///< MEM_MGR row: supervisor pressure endpoint
    MEM_MAP_PAGE = 30,     ///< MEM_MGR row: 1-page MemMapPage DMA_REGION
    MEM_CLIENT_CNODE = 31, ///< MEM_MGR row: client CNode GRANT cap
};

/// @brief Per-role cap order/tag contract (#476 S0; implemented per slice):
///        SERIAL: [SERIAL_UART, SERIAL_TX, SERIAL_RX] (3 caps);
///        KBD (x86_64 only): [KBD_IRQ, KBD_MMIO, KBD_INPUT] (3 caps);
///        RTC: [RTC_MMIO, RTC_IRQ?]; FB (S2): [CONSOLE_RING,
///        CONSOLE_STATUS, SCANOUT x1..4, transport caps: none on x86_64
///        LFB; off-x86 virtio-gpu (VIRTIO_MMIO 0x200, DMA_REGION 2
///        pages) or ramfb (FWCFG_MMIO 4KiB, DMA_REGION 2 pages),
///        discovery-gated off-x86 (#774; polled, no VIRTIO_IRQ)];
///        VFS_SRV: [VFS_CONTROL, VFS_INITRD_CHUNK x1..3,
///                  VFS_BLOCK_SHARED?] (the trailing FRAME alias is
///                  emitted only when CONFIG_BLOCK_SRV=1 and the shared
///                  backing exists);
///        BLOCK_SRV: [BLOCK_SHARED (FRAME pinned 4-page boot-lifetime
///                   backing), BLOCK_MMIO?, BLOCK_IRQ?];
///        NET (S3): [NET_MMIO, NET_IRQ, NET_DMA, NET_RX_RING, NET_TX_RING,
///        NET_SHARED_WINDOW] on x86_64 when a NIC topology was captured;
///        zero caps (explicit degraded allowlist) when no device or no
///        DMA gate (aarch64 SMMU #168 / riscv IOMMU #577 pending).  Tags
///        are conveyed by BIND_CAP descriptors; rows with fewer caps
///        return their actual count.

/// @brief One mint instruction inside a role row.
struct CapSpec {
    CapKind kind;
    uint64_t addr;   ///< MMIO exact window phys (mapping aligns the base
                     ///< down internally; the PD applies the intra-page
                     ///< offset) / FRAME phys (page-aligned) / 0 if n/a.
    uint64_t size;   ///< MMIO/FAME exact byte size (mapping rounds the
                     ///< span up to whole pages) / 0 if n/a.
    uint32_t vector; ///< IRQ vector / MSI-X entry (0 if n/a).
    uint32_t io_port;///< 1 = IO-port MmioCap, 0 = memory MmioCap.
    uint32_t pci_bdf = 0; ///< Packed PCI BDF for MSIX caps (issue #47
                     ///< step-b2): bus<<16 | device<<8 | function.
    uint32_t msix_entry = 0; ///< MSI-X table entry index for MSIX caps.
    CapTag tag = CapTag::NONE; ///< #476 semantic purpose tag (S0 vocabulary;
                           ///< S1-S4 populate per-role tags).
};

/// @brief Driver PD roles (one SDF row each; VFS_SRV/BLOCK_SRV are
/// issue #47, TERM_SRV/LOG_SRV are issue #51, CAP_BROKER is issue #240,
/// WDOG_MON is issue #390, PROCFS_SRV is issue #54 and PROC_MGR is issue
/// #564; all share this table + compose path).
enum class PdRole : uint8_t {
    SERIAL = 0,
    KBD = 1,
    RTC = 2,
    FB = 3,
    BLOCK = 4,
    NET = 5,
    VFS_SRV = 6,
    BLOCK_SRV = 7,
    TERM_SRV = 8,
    LOG_SRV = 9,
    CAP_BROKER = 10,
    WDOG_MON = 11,
    PROCFS_SRV = 12,
    PROC_MGR = 13,
    TIMER_SRV = 14, ///< Timer/Event externalization PD (issue #194).
    SUPERVISOR = 15, ///< In-kernel M5 supervisor skeleton (issue #191).
    SYNC_SRV = 16, ///< Sync-server PD (issue #565, F12; EVENT_SET/EVENT_WAIT).
    SHM_MGR = 17,  ///< SHM-manager PD (issue #567, F14; BUF_* authority).
    ENTROPY_SRV = 18, ///< Entropy-server PD (issue #566, F13; GETRANDOM).
    SCHED_POLICY_SRV = 19, ///< Placement-policy PD (issue #568, F15).
    MEM_MGR = 20,          ///< Userspace frame/region manager (WP2 Stage A).
};

/// @brief Maximum CapSpecs per role row (== CONFIG_DRIVER_PD_MAX_CAPS).
inline constexpr uint64_t kMaxCapsPerRole = CONFIG_DRIVER_PD_MAX_CAPS;
/// @brief Compose storage bound: MEM_MGR row + 1 (over-count SDF_ERR_ROW_TOO_WIDE).
#if CONFIG_MEM_MGR_SRV
inline constexpr uint64_t kMaxStoredCapsPerRole = 20;
#else
inline constexpr uint64_t kMaxStoredCapsPerRole = kMaxCapsPerRole;
#endif
inline constexpr uint64_t kMemMgrFixedCaps = 3;
inline constexpr uint64_t kMemMgrClientCapBudget = 16;
inline constexpr uint64_t kMemMgrRowMaxCaps =
    kMemMgrFixedCaps + kMemMgrClientCapBudget;
inline constexpr uint64_t kMemMgrRegionRemainderSlots = 32;
inline constexpr uint64_t kMemMgrHoleRemainderSlots = CONFIG_MEM_MGR_MAX_HOLES;
inline constexpr uint64_t kMemMgrClientReturnSlots = CONFIG_MEM_MGR_RETURN_SLOTS;
inline constexpr uint64_t kMemMgrDeathReturnSlots = 1;
inline constexpr uint64_t kMemMgrBindEndpointSlots = 1;
inline constexpr uint64_t kMemMgrTransientSlots = 3;
inline constexpr uint64_t kMemMgrReservedSlots =
    kMemMgrRegionRemainderSlots + kMemMgrHoleRemainderSlots +
    kMemMgrClientReturnSlots + kMemMgrDeathReturnSlots +
    kMemMgrBindEndpointSlots + kMemMgrTransientSlots;
static_assert(kMemMgrRowMaxCaps + kMemMgrReservedSlots == CONFIG_CSLOT_COUNT,
              "mem-mgr §6.1 symbolic 64-CSlot identity");
static_assert(CONFIG_MEM_MGR_DONATION_RING <= 8,
              "mem-mgr §7.4 donation ring cap 8 (INV-811-10)");
static_assert(CONFIG_MEM_MGR_MAX_RUNS <= 32 &&
                  CONFIG_MEM_MGR_MAX_CLIENT_CNODES <= kMemMgrClientCapBudget,
              "mem-mgr §6.1 config bounds");
inline constexpr uint32_t kMemMgrDoorbellBadge = 0x4D01u;
inline constexpr uint32_t kMemMgrPressureBadge = 0x4D02u;
inline constexpr uint64_t kMemMgrDoorbellPulse = 0x4D454D4442ULL;

/// @brief MemRpc op codes (48 B wire, design §4.1).
enum class MemRpcOp : uint8_t {
    BIND = 0, ALLOC = 1, FREE = 2, RETYPE_REQUEST = 3, GRANT = 4,
    STATS = 5, BUDGET_SET = 6, BREAK = 7, UNPIN = 8, PURGE_EPOCH = 9,
};
inline constexpr uint8_t kMemRpcFlagZero = 1u << 0;
inline constexpr uint8_t kMemRpcFlagPinned = 1u << 1;
inline constexpr uint8_t kMemRpcFlagLowFirst = 1u << 2;
inline constexpr uint8_t kMemRpcFlagExact = 1u << 3;
inline constexpr uint16_t kMemRpcMaxPages = 16;

/// @brief Typed mem-mgr errors (design §4.3; Stage-A FREE arm deleted later).
enum MemMgrError : int16_t {
    MEM_ERR_OK = 0, MEM_ERR_EXHAUSTED = 1, MEM_ERR_BUDGET = 2,
    MEM_ERR_FRAGMENTED = 3, MEM_ERR_GRANTS_FULL = 4, MEM_ERR_CSLOT = 5,
    MEM_ERR_UNTYPED_FULL = 6, MEM_ERR_QUOTA = 7, MEM_ERR_PINNED = 8,
    MEM_ERR_NOT_YOURS = 9, MEM_ERR_NO_TARGET = 10, MEM_ERR_BUSY = 11,
    MEM_ERR_POLICY = 12, MEM_ERR_FAILSAFE = 13, MEM_ERR_UNSUPPORTED = 14,
    MEM_ERR_NO_RECEIPT = 15, MEM_ERR_STALE_RECEIPT = 16,
    MEM_ERR_IDENTITY = 17, MEM_ERR_STALE_EPOCH = 18,
    MEM_ERR_TARGET_UNSUPPORTED = 19, MEM_ERR_SIZE_MISMATCH = 20,
    MEM_ERR_RANGE_EXCEEDED = 21, MEM_ERR_DEPTH_EXCEEDED = 22,
    MEM_ERR_TIMEOUT = 23, MEM_ERR_PEER_DIED = 24,
};

/// @brief 48 B client RPC wire struct (static_assert pinned below).
struct MemRpc {
    uint8_t op = 0;
    uint8_t flags = 0;
    uint16_t pages = 0;
    uint32_t epoch = 0;
    uint32_t owner_id = 0;
    uint32_t owner_gen = 0;
    uint64_t handle = 0;
    uint64_t phys = 0;
    uint64_t arg = 0;
    int16_t status = 0;
    uint16_t obj_kind = 0;
    uint32_t rsvd = 0;
};
static_assert(sizeof(MemRpc) == 48, "MemRpc wire must be 48 B");
static_assert(__builtin_offsetof(MemRpc, epoch) == 4 &&
                  __builtin_offsetof(MemRpc, handle) == 16 &&
                  __builtin_offsetof(MemRpc, arg) == 32 &&
                  __builtin_offsetof(MemRpc, status) == 40,
              "MemRpc offsets are ABI");

/// @brief Map-page fixed layout (32 B entry, one page, read-only to PD).
struct MemMapEntry {
    uint64_t phys = 0;
    uint64_t pages = 0;
    uint64_t handle = 0;
    uint32_t slot = 0;
    uint32_t gen = 0;
};
static_assert(sizeof(MemMapEntry) == 32, "MemMapEntry must be 32 B");
/// @brief Q-4=B kernel-origin gift descriptor in the v2 map-page tail.
struct MemGiftDesc {
    uint64_t receipt = 0;   ///< packed slot:8 | seq:40 | gen:16 (§3.3)
    uint64_t handle = 0;    ///< manager's returned Untyped handle
    uint32_t origin = 0;    ///< 0 = client return, 1 = death donation
    uint32_t client_id = 0; ///< originating client PID (0 for death)
};
static_assert(sizeof(MemGiftDesc) == 24, "MemGiftDesc must be 24 B");
inline constexpr uint32_t kMemMapPageGiftCap =
    CONFIG_MEM_MGR_RETURN_SLOTS + CONFIG_MEM_MGR_DONATION_RING;
struct MemMapPage {
    uint32_t magic = 0;
    uint32_t runs_total = 0;
    uint32_t runs_capped = 0;
    uint64_t pages_handed = 0;
    uint64_t pages_retained = 0;
    uint64_t reserved_pages = 0;
    int32_t handover_result = 0;
    uint32_t return_doorbell_slot = 0;
    uint32_t entry_stride = 0;
    MemMapEntry entries[CONFIG_MEM_HANDOVER_MAX_RUNS] = {};
    uint32_t gift_head = 0;
    uint32_t gift_tail = 0;
    uint32_t gift_count = 0;
    MemGiftDesc gifts[kMemMapPageGiftCap] = {};
};
inline constexpr uint32_t kMemMapMagic = 0x4D454D52u; ///< 'MEMP' | v2
static_assert(sizeof(MemMapPage) <= CONFIG_PAGE_SIZE,
              "MemMapPage must fit one page");

/// @brief Boot handover seam (transfer + map-page publication, IRQ-off).
namespace mem_mgr_boot {
bool handover_to_mem_mgr();
bool publish_map(TaskControlBlock &mem_mgr, errors::MemHandoverError result,
                 bool transfer_ok);
} // namespace mem_mgr_boot

/// @brief Kernel-side mem-mgr proxy (bounded Call, kernel-origin identity).
namespace mem_mgr_srv {
uint64_t get_pid();
bool alive();
uint32_t epoch();
void on_restart(uint64_t pid);
bool ensure_bound();
errors::IpcError call(const MemRpc &req, MemRpc &reply);
int64_t probe_bind();
void snapshot_reset();
} // namespace mem_mgr_srv

/// @brief Console PD scanout chunking (issue #51): a full scanout
///        (pitch*height, e.g. 3 MiB at 1024x768x32) rides as several
///        consecutive caps because one user mapping slot holds 2 MiB.
///        MMIO chunks (true device memory) size to the MMIO window,
///        FRAME chunks (RAM-backed scanouts) to the frame window.
///        Mirrors userspace/driver_pd.h CONSOLE_MMIO_CHUNK /
///        CONSOLE_FRAME_CHUNK.
inline constexpr uint64_t kConsoleMmioChunk = CONFIG_USER_MMIO_REGION_SIZE;
inline constexpr uint64_t kConsoleFrameChunk = CONFIG_USER_SHM_REGION_SIZE;
/// @brief Max scanout chunks a row can carry (issue #47 step-b2: pinned
///        at 4 — the row grew to 8 slots for IRQ caps, but the console
///        scanout layout stays at indices 2..5 to match userspace).
inline constexpr uint64_t kConsoleMaxScanoutChunks = 4;
static_assert(kConsoleMmioChunk == 0x200000ULL,
              "userspace/driver_pd.h CONSOLE_MMIO_CHUNK mirrors this value");
static_assert(kConsoleFrameChunk == 0x200000ULL,
              "userspace/driver_pd.h CONSOLE_FRAME_CHUNK mirrors this "
              "value");
static_assert(kConsoleMaxScanoutChunks == 4,
              "userspace/driver_pd.h CONSOLE_MAX_SCANOUT_CHUNKS mirrors "
              "this");

/// @brief Number of PdRole entries: role tables are
/// sized by this, not by a hardcoded 6 (roles ≥ 6 share the compose
/// path but previously skipped slot persistence). F11 (#564) adds
/// PROC_MGR as the 14th row; #194 appends TIMER_SRV as the 15th; #191
/// appends SUPERVISOR as the 16th (M5 skeleton, in-kernel task); F12
/// (#565) appends SYNC_SRV as the 17th (message-only sync PD); F14
/// (#567) appends SHM_MGR as the 18th (SHM-manager PD); F13 (#566)
/// appends ENTROPY_SRV as the 19th (entropy PD); F15 (#568) appends
/// SCHED_POLICY_SRV as the 20th (placement-policy PD).
inline constexpr uint64_t kPdRoleCount =
    static_cast<uint64_t>(PdRole::MEM_MGR) + 1;
static_assert(kPdRoleCount == 21, "PdRole grew — revisit role tables");

/// @brief Restart class per SDF row (§9.3, issue #191): who restarts a
enum class RestartClass : uint8_t {
    Critical = 0,   ///< No restart (supervisor/mem-mgr: Q12 two-phase at M12)
    Restartable = 1,///< Interim restart (dispose own slots + sdf_rebind)
    Client = 2,     ///< Unused in composition (applications are not rows)
};

/// @brief Channel kinds a row may declare (issue #191): the row declares
enum class ChannelKind : uint8_t {
    DEATH_NOTIFY = 0, ///< Death/record observation channel
};

/// @brief One declared channel (issue #191).
struct ChannelSpec {
    ChannelKind kind = ChannelKind::DEATH_NOTIFY; ///< Channel kind
    uint32_t reserved = 0;                        ///< Must be zero
};

/// @brief Max declared channels per role (issue #191, M5: one).
inline constexpr uint64_t kMaxChannelsPerRole = 1;

/// @brief TX-ring element size in bytes (issue #51 step-c-prime).
inline constexpr uint64_t kSerialTxRingElemSize = 8;

/// @brief TX-ring backing pages (issue #51 step-c-prime): page 0 holds the
inline constexpr uint64_t kSerialTxRingPages = 4;

/// @brief RX-ring backing pages (#476 S1): serial-pd produces raw UART RX
inline constexpr uint64_t kSerialRxRingPages = 4;

/// @brief KBD input-ring backing pages (#476 S1): kbd-pd produces decoded
inline constexpr uint64_t kKbdInputRingPages = 2;

/// @brief Console PD text-ring pages (issue #51 console flip). Same wire
inline constexpr uint64_t kConsoleRingPages = 4;
/// @brief Console PD status page count (render counters the kernel test
inline constexpr uint64_t kConsoleStatusPages = 1;

/// @brief NET PD packet-ring page counts (#476 S3): RX/TX SHM rings each
inline constexpr uint64_t kNetRxRingPages = 2;
inline constexpr uint64_t kNetTxRingPages = 2;
/// @brief NET PD shared packet window pages (#476 S3): header + 8 RX DMA
inline constexpr uint64_t kNetSharedWindowPages = 27;
static_assert(kNetSharedWindowPages == 27,
              "userspace/driver_lib.h NET_WINDOW_PAGES mirrors this value");

/// @brief Static row: exactly-declared cap set for @p role.
uint64_t sdf_row(PdRole role, CapSpec *out,
                 uint64_t capacity = kMaxCapsPerRole);

#if CONFIG_BLOCK_SRV
/// @brief Single boot-lifetime owner of the 4-page block shared window
bool ensure_block_shared_backing() noexcept;
#endif

/// @brief Per-row compose-time demand bounds (F10, #563; INV-MK-2).
struct RowBounds {
    uint32_t max_caps = 0;      ///< cap demand ceiling (stack-array bound)
    uint32_t object_budget = 0; ///< TCB object budget for the composed task
    uint32_t untyped_quota = 0; ///< Untyped live-object quota for the row
    uint32_t death_watches = 0; ///< death-watch quota for the row
    // --- Declared demand (issue #191, INV-MK-2 close): what §7.1 requires
    uint32_t declared_caps = 0;     ///< caps the row declares (== max_caps)
    uint32_t declared_channels = 0; ///< declared ChannelSpec count
    uint32_t declared_watches = 0;  ///< declared death-watch demand
    uint32_t declared_untyped = 0;  ///< declared Untyped live-object demand
};

/// @brief Reserved CSlots per SDF row beyond the composed caps (handover
inline constexpr uint32_t kRowReservedSlots = 0;

/// @brief Demand bounds for @p role (values-only over the existing
RowBounds sdf_role_bounds(PdRole role);

/// @brief Restart class for @p role (§9.3, issue #191): SUPERVISOR is
RestartClass sdf_role_restart_class(PdRole role);
/// @brief Fail-safe declaration probe (issue #191): whether the row
bool sdf_role_failsafe(PdRole role, uint32_t &bit_out);
/// @brief Declared channels for @p role (issue #191): SUPERVISOR returns
uint64_t sdf_role_channels(PdRole role, ChannelSpec *out);
/// @brief Composition-wide demand check (issue #191, the exact INV-MK-2
bool sdf_check_composition(errors::SdfError &err_out);
/// @brief Compose-time demand check (INV-MK-2): the row's declared demand
bool sdf_check_bounds(PdRole role, const CapSpec *specs, uint64_t count,
                      errors::SdfError &err_out);
/// @brief Compose a PD's caps: mint every CapSpec of @p role and install
bool sdf_compose(TaskControlBlock &task, PdRole role);
/// @brief Read back the SDF-composed TX-ring backing store for @p role
bool sdf_shm_tx_phys(PdRole role, uint64_t &phys_out, uint64_t &pages_out);
/// @brief Read back the SDF-composed DMA_REGION window for @p role
bool sdf_role_frame(PdRole role, uint64_t idx, uint64_t &phys_out,
                    uint64_t &pages_out);
/// @brief Re-derive a PD's caps after disposal (restart path): dispose is
bool sdf_rebind(TaskControlBlock &task, PdRole role);
/// @brief Composed cap handle lookup (issue #51 step-c): the (slot,
bool sdf_role_cap(PdRole role, uint64_t idx, int &slot, uint32_t &gen);
/// @brief Single device owner (issue #48 S1): exactly one of {kernel, PD}
bool pd_owns_device(PdRole role);
/// @brief Structural policy-only predicate (issues #47/#51): true only
bool sdf_policy_only(PdRole role);
/// @brief Capture block topology for the BLOCK_SRV row (issue #47 S2):
bool capture_block_topology();
/// @brief Capture NET topology for the NET row (#476 S3): HAL-only
bool capture_net_topology();
/// @brief True when @p role may compose with zero caps (explicit
bool sdf_zero_caps_allowed(PdRole role);
} // namespace sdf
} // namespace kernel
