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
    DMA_REGION = 6, ///< Shared data window (issue #47 step-b1): fresh
                ///< user frames + FrameCap pin in the PD CSpace; the
                ///< kernel side uses the HHDM alias. Unlike SHM, no
                ///< ring header is initialised (raw sector window).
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
};

/// @brief Per-role cap order/tag contract (#476 S0; implemented per slice):
///        SERIAL: [SERIAL_UART, SERIAL_TX, SERIAL_RX] (3 caps);
///        KBD (x86_64 only): [KBD_IRQ, KBD_MMIO, KBD_INPUT] (3 caps);
///        RTC: [RTC_MMIO, RTC_IRQ?]; FB (S2): [CONSOLE_RING,
///        CONSOLE_STATUS, SCANOUT x1..4, transport caps: none on x86_64
///        LFB; off-x86 virtio-gpu (VIRTIO_MMIO 4KiB, VIRTIO_IRQ,
///        DMA_REGION 2 pages) or ramfb (FWCFG_MMIO 4KiB, DMA_REGION
///        2 pages), only when the DMA/IOMMU gate allows device caps];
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
    SCHED_POLICY_SRV = 19, ///< Placement-policy PD (issue #568, F15; verdict
                          ///< only - §3.5 keeps the mechanism in the kernel).
};

/// @brief Maximum CapSpecs per role row (== CONFIG_DRIVER_PD_MAX_CAPS).
inline constexpr uint64_t kMaxCapsPerRole = CONFIG_DRIVER_PD_MAX_CAPS;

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
/// Appending last keeps kPdRoleCount = SCHED_POLICY_SRV + 1 a
/// truncation-safe single point of change (S2-6: unknown roles fail
/// closed downstream).
inline constexpr uint64_t kPdRoleCount =
    static_cast<uint64_t>(PdRole::SCHED_POLICY_SRV) + 1;
static_assert(kPdRoleCount == 20, "PdRole grew — revisit role tables");

/// @brief Restart class per SDF row (§9.3, issue #191): who restarts a
/// dead member and how. Client is declared for completeness; applications
/// are not composed so no role maps to it here.
enum class RestartClass : uint8_t {
    Critical = 0,   ///< No restart (supervisor/mem-mgr: Q12 two-phase at M12)
    Restartable = 1,///< Interim restart (dispose own slots + sdf_rebind)
    Client = 2,     ///< Unused in composition (applications are not rows)
};

/// @brief Channel kinds a row may declare (issue #191): the row declares
/// the channel, M12 mints it; at M5 the only channel is carried on the
/// task's embedded notify.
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
/// Fixed 8: {uint8 len, char data[7]}. Multiple of 8 per the SPSC
/// protocol (shm_ring_init requires element_size % 8 == 0). Shared with
/// userspace (userspace/driver_pd.h SERIAL_TX_RING_ESZ — keep in sync).
inline constexpr uint64_t kSerialTxRingElemSize = 8;

/// @brief TX-ring backing pages (issue #51 step-c-prime): page 0 holds the
/// SharedRingHeader, pages 1..N-1 hold the payload. 4 pages = 12 KiB =
/// 1536 elements ≈ 10 KiB of console text per drain — deep enough for a
/// boot flood, small enough to waste nothing when idle.
inline constexpr uint64_t kSerialTxRingPages = 4;

/// @brief RX-ring backing pages (#476 S1): serial-pd produces raw UART RX
/// bytes into this ring (word-for-word sibling of the TX ring wire).
inline constexpr uint64_t kSerialRxRingPages = 4;

/// @brief KBD input-ring backing pages (#476 S1): kbd-pd produces decoded
/// input bytes into this ring (consumed by input_clients).
inline constexpr uint64_t kKbdInputRingPages = 2;

/// @brief Console PD text-ring pages (issue #51 console flip). Same wire
/// and element shape as the serial TX ring; 4 pages keeps the same
/// flooded-boot budget for the framebuffer console path.
inline constexpr uint64_t kConsoleRingPages = 4;
/// @brief Console PD status page count (render counters the kernel test
/// reads directly through the HHDM alias; raw window, no header).
inline constexpr uint64_t kConsoleStatusPages = 1;

/// @brief NET PD packet-ring page counts (#476 S3): RX/TX SHM rings each
/// 2 pages (header + 4 KiB data area, 8 B descriptor elements).  Mirrors
/// userspace/driver_lib.h NET_RING_ELEM_SIZE / ring layout.
inline constexpr uint64_t kNetRxRingPages = 2;
inline constexpr uint64_t kNetTxRingPages = 2;
/// @brief NET PD shared packet window pages (#476 S3): header + 8 RX DMA
/// slots + 8 RX delivery slots + 8 TX slots (4 KiB each) + 2 queue pages
/// = 27 pages.  Mirrors userspace/driver_lib.h NET_WINDOW_PAGES.
inline constexpr uint64_t kNetSharedWindowPages = 27;
static_assert(kNetSharedWindowPages == 27,
              "userspace/driver_lib.h NET_WINDOW_PAGES mirrors this value");

/// @brief Static row: exactly-declared cap set for @p role.
/// @param out Filled with the row (untouched on unknown role).
/// @return Number of CapSpecs, 0 for unknown role (fail-closed).
/// Compiled in every build (issue #655): pure / state-read only, never
/// mints.
uint64_t sdf_row(PdRole role, CapSpec *out);

#if CONFIG_BLOCK_SRV
/// @brief Single boot-lifetime owner of the 4-page block shared window
///        (#476 S5-A): idempotent, allocates zeroed user pages once via
///        PMM::alloc_user_contiguous, never frees them.  Failure leaves
///        phys/pages 0 and returns false (degraded capless block row).
///        Guarded #if CONFIG_BLOCK_SRV: no symbol exists when off.
bool ensure_block_shared_backing() noexcept;
#endif

/// @brief Per-row compose-time demand bounds (F10, #563; INV-MK-2).
///        All members initialized (§10.3); the compose demand check
///        refuses a row whose declared demand exceeds any of these before
///        a single cap mints (fail closed, no partial install).
struct RowBounds {
    uint32_t max_caps = 0;      ///< cap demand ceiling (stack-array bound)
    uint32_t object_budget = 0; ///< TCB object budget for the composed task
    uint32_t untyped_quota = 0; ///< Untyped live-object quota for the row
    uint32_t death_watches = 0; ///< death-watch quota for the row
    // --- Declared demand (issue #191, INV-MK-2 close): what §7.1 requires
    // the row to state. Bounds above are ceilings; these are the row's own
    // demand, checked by sdf_check_composition().
    uint32_t declared_caps = 0;     ///< caps the row declares (== max_caps)
    uint32_t declared_channels = 0; ///< declared ChannelSpec count
    uint32_t declared_watches = 0;  ///< declared death-watch demand
    uint32_t declared_untyped = 0;  ///< declared Untyped live-object demand
};

/// @brief Reserved CSlots per SDF row beyond the composed caps (handover
///        headroom for future M5 rows; 0 today — the mechanism, not the
///        reservation, is what F10 owes).
inline constexpr uint32_t kRowReservedSlots = 0;

/// @brief Demand bounds for @p role (values-only over the existing
///        rows: max_caps = kMaxCapsPerRole, object_budget =
///        CONFIG_MAX_PER_TASK_OBJECTS, quotas 0; the mem-mgr 256 /
///        Untyped-quota tuning lands with the M5/M12 rows that need
///        them). F11 (#564): PROC_MGR reads the same defaults (hold
///        releases run from the death funnel, never a death watch).
///        M5 (#191): SUPERVISOR reads object_budget =
///        CONFIG_MAX_PER_TASK_OBJECTS_INFRA (256, Q7), watches = 16.
///        Unknown roles read zero bounds. Pure: no locks, no state.
RowBounds sdf_role_bounds(PdRole role);

/// @brief Restart class for @p role (§9.3, issue #191): SUPERVISOR is
///        Critical (no restart; Q12 two-phase at M12); every other
///        composed role is Restartable; out-of-enum values answer
///        Critical (fail closed, never Restartable). Pure.
RestartClass sdf_role_restart_class(PdRole role);
/// @brief Fail-safe declaration probe (issue #191): whether the row
///        declares a fail-safe contribution for §9.3 R-MEM.
/// @param[out] bit_out 1 when declared, 0 when not — written on every
///        return (fail-closed, issue #634).
/// @return True when declared; false otherwise.
bool sdf_role_failsafe(PdRole role, uint32_t &bit_out);
/// @brief Declared channels for @p role (issue #191): SUPERVISOR returns
///        one DEATH_NOTIFY entry, every other role zero.
/// @param[out] out Caller-provided buffer (≥ kMaxChannelsPerRole).
/// @return Declared channel count.
uint64_t sdf_role_channels(PdRole role, ChannelSpec *out);
/// @brief Composition-wide demand check (issue #191, the exact INV-MK-2
///        close): sums every role's declared demand against the §7.3
///        system bounds and requires a restart class per role plus a
///        fail-safe contribution per Critical/Restartable row.
///        Pure, no locks, no state.
/// @param[out] err_out Specific SdfError on refusal (untouched on success).
/// @return True when the composed description fits; false otherwise.
bool sdf_check_composition(errors::SdfError &err_out);
/// @brief Compose-time demand check (INV-MK-2): the row's declared demand
///        (cap count, object budget, slot footprint, Untyped quota, death
///        watches) against its configured bound. Pure, no side effects.
/// @return true when the row fits; false with @p err_out set to the
///         specific SdfError otherwise (nothing minted, nothing installed).
bool sdf_check_bounds(PdRole role, const CapSpec *specs, uint64_t count,
                      errors::SdfError &err_out);
/// @brief Compose a PD's caps: mint every CapSpec of @p role and install
/// into the task's CSpace (all-or-nothing; rollback on any failure).
/// Refuses a row whose demand exceeds its configured bound (INV-MK-2), a
/// device-cap row for a policy-only role, a row with no fail-safe
/// contribution (§9.3 R-FAILSAFE, issue #634), or a non-allowlisted
/// zero-cap row — every refusal clears the persisted (slot, gen) cells
/// first and mints nothing (#191/#646 ordering).
/// @return true when every cap minted+installed, false otherwise (nothing
/// installed on failure — partial installs are unwound first).
/// The refusal contract (INV-B clear, row demand, policy-only, R-FAILSAFE,
/// zero-cap allowlist) is compiled in every build; the mint tail is
/// knob-gated and a knob-off build fails a cap-bearing row closed — the
/// same contract as a failed mint (nothing installed, issue #655).
bool sdf_compose(TaskControlBlock &task, PdRole role);
/// @brief Read back the SDF-composed TX-ring backing store for @p role
/// (issue #51 step-c-prime): the SHM mint's (phys, pages), written only
/// after the whole row composes; cleared on any (re)compose start.
/// @return true with *phys_out/*pages_out filled on a live ring record,
/// false when the role carries no SHM spec (knob off / compose failed).
bool sdf_shm_tx_phys(PdRole role, uint64_t &phys_out, uint64_t &pages_out);
/// @brief Read back the SDF-composed DMA_REGION window for @p role
/// (issue #47 step-b1): the DMA_REGION mint's (phys, pages), written
/// only after the whole row composes; cleared on any (re)compose start.
/// @return true with *phys_out/*pages_out filled on a live record,
/// false when the role carries no DMA_REGION spec.
bool sdf_role_frame(PdRole role, uint64_t idx, uint64_t &phys_out,
                    uint64_t &pages_out);
/// @brief Re-derive a PD's caps after disposal (restart path): dispose is
/// owned by the caller (cap revoke/drain first); this re-mints the row.
/// Never inherits a domain, vector, or mapping — always fresh mints.
/// @return Same contract as sdf_compose.
bool sdf_rebind(TaskControlBlock &task, PdRole role);
/// @brief Composed cap handle lookup (issue #51 step-c): the (slot,
///        generation) pair sdf_compose minted for @p role at boot/rebind.
///        Kernel→PD BIND conveys the PD's own handles back to it through
///        this table (the PD cannot scan its CSpace).
/// @return True with @p slot/@p gen filled; false when the role never
///         composed, when its last compose attempt was refused, or when
///         @p idx is out of range (fail-closed, PD keeps its BIND-only
///         behavior and the kernel keeps the raw path).
/// Compiled in every build (issue #655): state-read only, never mints.
bool sdf_role_cap(PdRole role, uint64_t idx, int &slot, uint32_t &gen);
/// @brief Single device owner (issue #48 S1): exactly one of {kernel, PD}
/// may own a device. Compile-time selected by the PD knobs.
/// @return true when @p role owns the device (its OFF knob compiled out
/// the kernel bring-up), false when the kernel keeps it.
bool pd_owns_device(PdRole role);
/// @brief Structural policy-only predicate (issues #47/#51): true only
/// for roles whose SDF row MUST NOT carry device caps (IRQ/MSIX/MMIO/
/// DMA) — VFS_SRV by design, TERM_SRV/LOG_SRV/CAP_BROKER/WDOG_MON/
/// PROCFS_SRV/PROC_MGR/TIMER_SRV/SUPERVISOR policy PDs. Memory caps
/// (FRAME/SHM/DMA_REGION — fresh user frames, no device authority) are
/// allowed: VFS_SRV carries its step-b3 data window this way. Used by
/// compose to reject device-cap rows for these roles, and by #48's SDF
/// boundary test to prove the emulation side holds no device caps.
/// @return True for VFS_SRV, TERM_SRV, LOG_SRV, CAP_BROKER, WDOG_MON,
/// PROCFS_SRV, PROC_MGR, TIMER_SRV, SUPERVISOR; false otherwise.
/// Compiled in every build (issue #655): pure predicate, never mints.
bool sdf_policy_only(PdRole role);
/// @brief Capture block topology for the BLOCK_SRV row (issue #47 S2):
/// AHCI ABAR (PCI-discovered, x86) or virtio-blk transport ranges.
/// Idempotent; keeps at most kMaxCapsPerRole page-aligned MMIO specs.
/// @return true when capture ran (row may still be empty on unknown hw).
bool capture_block_topology();
/// @brief Capture NET topology for the NET row (#476 S3): HAL-only
///        discovery of a virtio-net transport (x86_64 PCI metadata /
///        off-x86 DTB/board slots).  Discovery only — never maps MMIO,
///        resets the device, negotiates features or programs a queue.
///        Idempotent; clears the captured cells first.  Off-x86 the row
///        still returns zero caps until the SMMU/IOMMU gate lands.
/// @return true when a NIC topology was discovered.
bool capture_net_topology();
/// @brief True when @p role may compose with zero caps (explicit
/// allowlist): VFS_SRV always (no ambient authority — the row is its
/// memory-only data window; a zero-cap compose still starts the PD
/// endpoint-only); degraded BLOCK_SRV when no controller/IOMMU was captured
/// (logged at the call site; never a silent start); degraded NET when no
/// NIC was discovered or the DMA gate is absent off-x86 (explicit
/// no-device row); the policy-only PDs (TERM_SRV/LOG_SRV/CAP_BROKER/
/// WDOG_MON/PROCFS_SRV/PROC_MGR, empty sets by structural rule).
/// Compiled in every build (issue #655): pure allowlist, never mints.
bool sdf_zero_caps_allowed(PdRole role);
} // namespace sdf
} // namespace kernel
