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

/// @file test_isolate.cpp
/// @brief Test isolation snapshot/restore implementation.

#include <kernel/test/test_isolate.hpp>
#include <kernel/core/global_state.hpp>
#include <test.hpp>
#include <assert.hpp>
#include <kernel/memory/pmm.hpp>
#include <kernel/memory/mempool.hpp>
#include <kernel/arch/timer.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/sched_context.hpp>
#include <kernel/daemon/daemon_mgr.hpp>
#include <kernel/ipc/buffer_pool.hpp>
#include <kernel/ipc/vfs_types.hpp>
#include <kernel/ipc/vfs_channel_client.hpp>
#include <kernel/ipc/vfs_client.hpp>
#include <kernel/ipc/net_client.hpp>
#include <kernel/log/console_client.hpp>
#include <kernel/ipc/serial_client.hpp>
#include <kernel/ipc/pd_registry.hpp>
#include <kernel/task/boot_sdf.hpp>
#include <kernel/log/dmesg.hpp>
#include <kernel/ipc/vfs_types.hpp>
#include <kernel/ipc/iocd_client.hpp>
#include <kernel/irq_thread.hpp>
#include <kernel/memory/vmm.hpp>
#include <kernel/debug/crash_dump.hpp>
#include <kernel/arch/page_table.hpp>
#include <kernel/arch/io.hpp>
#include <kernel/arch/irq_guard.hpp>
#if defined(CONFIG_ARCH_X86_64)
#include <kernel/arch/apic.hpp>
#include <kernel/arch/x86_64/hal/percpu.hpp>
#endif
#if defined(CONFIG_ARCH_X86_64) && CONFIG_PCID
#include <kernel/arch/x86_64/hal/pcid.hpp>
#endif
// Issue #158: shootdown queue/quarantine reset (clears lists only;
// PMM rewind owns any held pages, so no freeing here).
#include <kernel/memory/tlb_shootdown.hpp>
#include <kernel/time/timer_wheel.hpp>
#include <kernel/time/posix_time.hpp>
#include <kernel/time/timer_srv.hpp>
#include <kernel/gcov/gcov_handler.hpp>
#include <kernel/arch/gdt.hpp>
#include <kernel/arch/hal/iopb.hpp>
#include <kernel/cap/mmio.hpp>
#include <kernel/cap/derivation.hpp>
#include <kernel/cap/vspace_map.hpp>
#include <kernel/cap/carve_binding.hpp>
#include <kernel/cap/frame_foreign_map.hpp>
#include <kernel/proc/proc_tcb_caps.hpp>
#include <kernel/memory/mem_mgr_return.hpp>
#include <kernel/cap/frame_map.hpp>
#include <kernel/ipc/death_notify.hpp>
#include <kernel/memory/mem_pressure.hpp>
#include <kernel/memory/mem_pressure_notify.hpp>
#include <kernel/debug/debug_stop.hpp>
#include <kernel/debug/debug_bind.hpp>
#if CONFIG_BLOCK_SRV
#include <kernel/ipc/block_client.hpp>
#endif
#include <kernel/ipc/pager_registry.hpp>
#include <kernel/cap/msix.hpp>
#include <kernel/cap/wdog.hpp>
#include <kernel/watchdog/watchdogd.hpp>
#include <logger.hpp>
#include <test_registry.gen.hpp>

extern "C" void debug_write(const char *s);
extern "C" void debug_write_hex(uint64_t value);

namespace kernel {
extern "C" {
extern char _stack_start[];
extern char _stack_end[];
}
}

namespace kernel::test {

/// @brief Read the current stack pointer (portable across arches).
/// @return Current SP (kernel stack pointer for the running context).
static inline uint64_t current_sp() {
#if defined(__x86_64__)
    uint64_t sp{};
    asm volatile("mov %%rsp, %0" : "=r"(sp));
    return sp;
#elif defined(__aarch64__)
    uint64_t sp{};
    asm volatile("mov %0, sp" : "=r"(sp));
    return sp;
#elif defined(__riscv)
    uint64_t sp{};
    asm volatile("mv %0, sp" : "=r"(sp));
    return sp;
#else
    return 0;
#endif
}

#ifdef __x86_64__
#define TASK_STACK_PTR(t) ((t)->context.rsp)
#elif defined(__aarch64__)
#define TASK_STACK_PTR(t) ((t)->context.sp_el0)
#else
#define TASK_STACK_PTR(t) ((t)->context.sp)
#endif

static uint8_t *g_snapshot = nullptr;
static size_t g_snapshot_size = 0;
static uint64_t g_snapshot_guard_phys = 0;
static size_t g_snapshot_guard_pages = 0;
// Expected physical frame backing the snapshot buffer (set in snapshot_create).
// Used by the [CANARY-POOL] PTE-walk discriminator: if the live PTE frame for
// the canary VA differs from this, the PTE was remapped (mechanism 1).
static uint64_t g_snapshot_buf_frame = 0;

/// @brief Issue #321: number of tasks whose inbox was NON-EMPTY at the last
///        snapshot_create().  The suite boot path settles every inbox before
///        the snapshot (IPC-quiescence), so this is expected to be 0; a
///        non-zero value means an in-flight message was captured and will be
///        replayed on every snapshot_restore (duplicate IPC delivery).
static uint64_t g_baseline_nonempty_inbox_count = 0;

/// @brief Issue #321 test accessor: inboxes non-empty at the last snapshot.
uint64_t snapshot_baseline_nonempty_inbox_count() {
    return g_baseline_nonempty_inbox_count;
}

void mark_vfs_touched() {
    kernel::gs::mark_vfs_touched(true);
}

bool snapshot_is_active() {
    return g_snapshot != nullptr;
}

// Maximum kernel stack entries (one per task, conservatively bounded)
static constexpr uint64_t KSTACK_ENTRY_SIZE =
    sizeof(uint64_t) * 2 // kernel_stack ptr + size
    + TaskControlBlock::STACK_SIZE;

// --- buffer layout helpers (all offsets relative to g_snapshot) ---
static size_t off_pmm_bitmap() {
    return 0;
}
static size_t off_pmm_owner() {
    return off_pmm_bitmap() + PMM::bitmap_bytes();
}
static size_t off_pmm_free() {
    return off_pmm_owner() + PMM::bitmap_bytes();
}

static size_t off_mempool_meta() {
    return off_pmm_free() + sizeof(uint64_t);
}
static size_t off_mempool_data() {
    return off_mempool_meta() +
           MemPool::pool_count() * sizeof(MemPool::PoolMeta);
}

static size_t off_sched_tasks() {
    return off_mempool_data() + MemPool::pool_data_bytes();
}
static size_t off_sched_task_fields() {
    return off_sched_tasks() +
           Scheduler::snapshot_max_tasks() * sizeof(TaskControlBlock *);
}
static size_t off_sched_idtable() {
    return off_sched_task_fields() + Scheduler::snapshot_task_fields_size();
}
static size_t off_sched_misc() {
    return off_sched_idtable() +
           Scheduler::snapshot_id_size() * sizeof(TaskControlBlock *);
}

static size_t off_sched_misc_size() {
    // misc[0]=task_count, misc[1]=cur_idx, misc[2]=next_id
    // misc[3]=idle_ptr (bits), bool preempt @ offset 32
    // misc[5]=shell_ptr, misc[8]=sporadic_task_count
    // misc[9]=timer_ticks
    size_t raw = sizeof(uint64_t) * 10 + sizeof(bool);
    return (raw + 7) & ~7ULL;
}

static size_t off_sched_rqpod() {
    return off_sched_misc() + off_sched_misc_size();
}
static size_t off_sched_percpu() {
    return off_sched_rqpod() +
           CONFIG_MAX_CPUS * sizeof(ReadyQueuePOD);
}
// Issue #26: per-CPU TPR shadows (one u64 per CPU, own-CPU semantics).
static size_t off_tpr_shadows() {
    return off_sched_percpu() + sizeof(SchedPerCpuPod);
}
static size_t off_daemon_entries() {
    return off_tpr_shadows() +
           CONFIG_MAX_CPUS * sizeof(uint64_t);
}
static size_t off_daemon_num() {
    return off_daemon_entries() +
           daemon::MAX_DAEMONS * sizeof(daemon::DaemonEntry);
}

static size_t off_vfsd_pid() {
    return off_daemon_num() + sizeof(uint64_t);
}
static size_t off_iocd_pid() {
    return off_vfsd_pid() + sizeof(uint64_t);
}

static size_t off_watchdogd_pid() {
    return off_iocd_pid() + sizeof(uint64_t);
}

// Issue #340 P1: keyboard-ownership routing flag (1 byte payload in a
// uint64 slot to keep the offset chain aligned).
static size_t off_kbd_owned() {
    return off_watchdogd_pid() + sizeof(uint64_t);
}

static size_t off_bufpool() {
    return off_kbd_owned() + sizeof(uint64_t);
}

static constexpr uint64_t CANARY_BEFORE  = 0xCAFEBABE00000001ULL;
static constexpr uint64_t CANARY_AFTER   = 0xCAFEBABE00000002ULL;
static constexpr uint64_t CANARY_PD      = 0xCAFEBABE00000003ULL;
static constexpr uint64_t CANARY_PD_END  = 0xCAFEBABE00000004ULL;

static size_t off_rsrc_counts() {
    return off_bufpool() + BufferPool::state_bytes();
}
static size_t off_canary_before() {
    return off_rsrc_counts() + sizeof(ResourceCounters);
}
static size_t off_user_page_count() {
    return off_canary_before() + sizeof(uint64_t);
}
static size_t off_user_page_count_copy() {
    return off_user_page_count() + sizeof(uint64_t);
}
static size_t off_canary_after() {
    return off_user_page_count_copy() + sizeof(uint64_t);
}
static size_t off_user_page_data() {
    return off_canary_after() + sizeof(uint64_t);
}

static constexpr size_t PML4_USER_BYTES = 256 * sizeof(uint64_t); // 2048
// Issue #524: aarch64 HHDM restore needs the L1 table plus the child L2
// tables it can rewind (slots 0/1/256: MMIO alias, RAM window, upper
// HHDM): 4 pages. x86_64/riscv64 keep the single-table layout.
#if defined(CONFIG_ARCH_AARCH64)
static constexpr size_t HHDM_PD_BYTES = 4 * 512 * sizeof(uint64_t);
#else
static constexpr size_t HHDM_PD_BYTES = 512 * sizeof(uint64_t); // 4096
#endif
static constexpr size_t IDENTITY_PD_BYTES = 512 * sizeof(uint64_t); // 4096

#if defined(CONFIG_ARCH_RISCV64)
// Issue #152: Sv39 L0 slot covered by the snapshot backend. The HHDM RAM
// window (boot.S: 128 × 2MB leaves for PA 0x80000000-0x8FFFFFFF) lives
// under L0[258] — not the HHDM base's own L0[256] (that 1GB maps phys
// below RAM and has no block leaves to split). There is deliberately no
// identity slot: the boot identity map (L0[2]) is dead at runtime (L0[2]
// reads zero; the kernel runs via HHDM), so there is no live low map to
// save or restore.
constexpr size_t kRiscvHhdmL0 =
    (static_cast<size_t>(CONFIG_HHDM_OFFSET + 0x80000000ULL) >> 30) & 0x1FF;
static_assert(kRiscvHhdmL0 == 258, "HHDM RAM L0 moved");
#endif

static size_t off_kstack_header(size_t user_page_count) {
    return off_user_page_data() +
           user_page_count * (sizeof(uint64_t) + arch::PAGE_SIZE) +
           PML4_USER_BYTES;
}

static size_t off_hhdm_pd(size_t user_page_count, uint64_t num_kstacks) {
    size_t kstack_area = sizeof(uint64_t) + num_kstacks * KSTACK_ENTRY_SIZE;
    return off_kstack_header(user_page_count) + kstack_area;
}

static size_t off_ident_pd(size_t user_page_count, uint64_t num_kstacks) {
    return off_hhdm_pd(user_page_count, num_kstacks) + HHDM_PD_BYTES;
}

static size_t off_pt_pool(size_t user_page_count, uint64_t num_kstacks) {
    return off_ident_pd(user_page_count, num_kstacks) + IDENTITY_PD_BYTES;
}

// v0.4.0 MP-6.3: kernel-stack window snapshot (8 PT page contents + slot
// bookkeeping) — see kslot_snapshot_capture/restore in task.cpp.
static size_t off_kslot_snapshot(size_t user_page_count, uint64_t num_kstacks) {
    return off_pt_pool(user_page_count, num_kstacks) + sizeof(PtPoolSnapshot);
}

static size_t total_size(size_t user_page_count, uint64_t num_kstacks) {
    return off_kslot_snapshot(user_page_count, num_kstacks) +
           kernel::kslot_snapshot_bytes();
}

// ---------------------------------------------------------------------------
// Page-table walk (DEBUG discriminator for the snapshot-canary corruption)
// ---------------------------------------------------------------------------
// Dumps the PML4/PDPT/PD/PT chain and the final PTE frame for a virtual
// address, using the current CR3.  Called from the [CANARY-POOL] handler to
// decide whether the corrupt canary region is a PTE remap to a .text page
// (frame != expected buffer frame) or a data write into the buffer's own pages
// (frame == expected buffer frame).
static void dump_pte_walk(uint64_t va) {
    uint64_t cr3 = arch::read_cr3();
    auto *pml4 = reinterpret_cast<uint64_t *>(
        arch::HHDM_OFFSET + (cr3 & ~0xFFFULL));
    uint64_t pml4e = (va >> 39) & 0x1FF;
    uint64_t pdpte_idx = (va >> 30) & 0x1FF;
    uint64_t pde_idx = (va >> 21) & 0x1FF;
    uint64_t pte_idx = (va >> 12) & 0x1FF;

    Logger::raw_write("[PTE-WALK] va=0x");
    Logger::print_hex(va);
    Logger::raw_write(" cr3=0x");
    Logger::print_hex(cr3 & ~0xFFFULL);
    Logger::raw_write("\n");
    Logger::raw_write("  pml4[");
    Logger::print_dec(pml4e);
    Logger::raw_write("]=");
    Logger::print_hex(pml4[pml4e]);
    Logger::raw_write("\n");
    if (!(pml4[pml4e] & 1)) {
        Logger::raw_write("  (PML4 not present)\n");
        return;
    }
    auto *pdpt = reinterpret_cast<uint64_t *>(
        arch::HHDM_OFFSET + (pml4[pml4e] & ~0xFFFULL));
    Logger::raw_write("  pdpt[");
    Logger::print_dec(pdpte_idx);
    Logger::raw_write("]=");
    Logger::print_hex(pdpt[pdpte_idx]);
    Logger::raw_write("\n");
    if (!(pdpt[pdpte_idx] & 1)) {
        Logger::raw_write("  (PDPT not present)\n");
        return;
    }
    auto *pd = reinterpret_cast<uint64_t *>(
        arch::HHDM_OFFSET + (pdpt[pdpte_idx] & ~0xFFFULL));
    Logger::raw_write("  pd[");
    Logger::print_dec(pde_idx);
    Logger::raw_write("]=");
    Logger::print_hex(pd[pde_idx]);
    Logger::raw_write("\n");
    if (pd[pde_idx] & (1ULL << 7)) {
        Logger::raw_write("  (2MB huge page)\n");
        return;
    }
    if (!(pd[pde_idx] & 1)) {
        Logger::raw_write("  (PD not present)\n");
        return;
    }
    auto *pt = reinterpret_cast<uint64_t *>(
        arch::HHDM_OFFSET + (pd[pde_idx] & ~0xFFFULL));
    Logger::raw_write("  pt[");
    Logger::print_dec(pte_idx);
    Logger::raw_write("]=");
    Logger::print_hex(pt[pte_idx]);
    Logger::raw_write("\n");
    if (pt[pte_idx] & 1) {
        Logger::raw_write("  frame=0x");
        Logger::print_hex(pt[pte_idx] & ~0xFFFULL);
        Logger::raw_write(" flags=0x");
        Logger::print_hex(pt[pte_idx] & 0xFFF);
        Logger::raw_write("\n");
    } else {
        Logger::raw_write("  (PTE not present)\n");
    }
}

// =====================================================================
// Boundary quarantine of a foreign live task (issue #704,
// audits/plan-704.md).  A snapshot restore may rewind bytes, free-list
// entries, PTEs or physical frames ONLY for tasks in the captured snapshot
// task set (INV-Q-1).  A task that is alive outside that set but executing
// on some CPU (a test dispatched it to the AP) is quarantined instead: its
// TCB block, kstack slot, stack frames and private page tables are kept,
// and it is re-admitted to the restored registry.
//
// The exemption never persists: it is re-derived per restore, rolls back on
// the first cycle the task is no longer live-foreign, and is never captured
// (INV-Q-5/6).  All of it runs inside the BSP IF=0 quiesce window.
// =====================================================================
struct ExemptEntry {
    uint64_t cpu;
    TaskControlBlock *t;
    void *block;
    uint64_t stack_phys;
    uint64_t stack_pages;
    uint64_t pml4;
    uint64_t slot_va;
    uint64_t slot_size;
    uint64_t table_frames;
};
static ExemptEntry g_exempt[CONFIG_MAX_TASKS];
static uint64_t g_exempt_count = 0;
struct ExemptPrev {
    void *block;
    TaskControlBlock *t;
};
static ExemptPrev g_exempt_prev[CONFIG_MAX_TASKS];
static uint64_t g_exempt_prev_count = 0;
static MemPool::SnapshotSkipList g_skip;

// Issue #705: frames the captured user-page restore must never write.
// Sampled at restore ENTRY (INV-705-1): the PMM owner bitmap is itself
// rewound later in the restore, so a frame reused after the snapshot reads
// USER-owned again at the copy site - ownership must be captured first.
// The bitmap is indexed by PHYSICAL page index, so it must span the address
// range, not the RAM size: RAM starts at 0x40000000 (aarch64 virt) or
// 0x80000000 (riscv virt), so a 256 MiB guest already reaches index ~327680
// (aarch64) / ~524288 (riscv64).  1<<20 bits covers 4 GiB of address space
// (128 KiB .bss); an index beyond it fails closed.
static constexpr uint64_t kUserPageSkipBits = 1ULL << 20;
static uint8_t g_user_page_skip[kUserPageSkipBits / 8];

static constexpr uint64_t kUserPageSkipListMax = 4096;
static uint64_t g_user_page_skip_list[kUserPageSkipListMax];
static uint64_t g_user_page_skip_list_count = 0;
static bool g_user_page_skip_overflow = false;

static bool user_page_skip(uint64_t page_index) noexcept {
    if (page_index >= kUserPageSkipBits)
        return false;
    return ((g_user_page_skip[page_index / 8] >> (page_index % 8)) & 1U) != 0;
}

/// @brief Fill g_user_page_skip from the LIVE PMM ownership.
///        Runs after the zombie drain and BEFORE the PMM rewind (the owner
///        bitmap is itself rewound there).  The lock-free bitmap reads are
///        valid under the spec SMP assumption (AP non-allocating at the
///        boundary, join discipline) - same basis as every other PMM read in
///        this window.
static void sample_user_page_skips() noexcept {
    __builtin_memset(g_user_page_skip, 0, sizeof(g_user_page_skip));
    g_user_page_skip_list_count = 0;
    g_user_page_skip_overflow = false;
    // Fail closed on a corrupted captured list: the SAME validation the
    // pool-restore block performs later (which zeroes nu on corruption).  A
    // corrupted nu would make this loop walk off the snapshot buffer and
    // derive write targets from OOB bytes.
    const uint64_t saved_count =
        *reinterpret_cast<uint64_t *>(g_snapshot + off_user_page_count());
    const uint64_t saved_count_copy = *reinterpret_cast<uint64_t *>(
        g_snapshot + off_user_page_count_copy());
    const uint64_t canary_before =
        *reinterpret_cast<uint64_t *>(g_snapshot + off_canary_before());
    const uint64_t canary_after =
        *reinterpret_cast<uint64_t *>(g_snapshot + off_canary_after());
    const uint64_t max_entries =
        (g_snapshot_size - off_user_page_data()) /
        (sizeof(uint64_t) + arch::PAGE_SIZE);
    if (canary_before != CANARY_BEFORE || canary_after != CANARY_AFTER ||
        saved_count != saved_count_copy || saved_count > max_entries) {
        return; // no sampling: the later block owns the nu=0 disposition
    }
    const uint8_t *in = g_snapshot + off_user_page_data();
    for (uint64_t p = 0; p < saved_count; ++p) {
        const uint64_t page_index =
            *reinterpret_cast<const uint64_t *>(in);
        if (page_index >= kUserPageSkipBits) {
            panic("snapshot_restore: user page index beyond skip bitmap");
        }
        const uint64_t phys = page_index * arch::PAGE_SIZE;
        if (!PMM::is_allocated(phys) || !PMM::is_user_page(phys)) {
            g_user_page_skip[page_index / 8] |=
                static_cast<uint8_t>(1U << (page_index % 8));
            if (g_user_page_skip_list_count < kUserPageSkipListMax) {
                g_user_page_skip_list[g_user_page_skip_list_count++] =
                    page_index;
            } else {
                g_user_page_skip_overflow = true;
            }
        }
        in += sizeof(uint64_t) + arch::PAGE_SIZE;
    }
}

// ---- #705 INV-705-3: taken-over-frame entry sweep (all arches) ----
// Decode rules mirror each arch's own table implementation
// (src/kernel/arch/<arch>/hal/page_table_impl.hpp); the walk only reads
// tables and clears entries - it never allocates and never descends into a
// page that is itself taken over (it may hold stack bytes, not PTEs).
static constexpr uint64_t kSweepVisitBudget = 1ULL << 21;

#if defined(CONFIG_ARCH_X86_64)
static constexpr uint64_t kSweepLevels = 4;
static constexpr uint64_t kSweepPhysMask = 0x000FFFFFFFFFF000ULL;
static constexpr uint64_t kSweepHugeBit = 1ULL << 7;
static bool sweep_entry_present(uint64_t entry, uint64_t) noexcept {
    return (entry & 1ULL) != 0;
}
static bool sweep_entry_is_leaf(uint64_t entry, uint64_t level) noexcept {
    return level == kSweepLevels - 1 || (entry & kSweepHugeBit) != 0;
}
static uint64_t sweep_entry_child(uint64_t entry) noexcept {
    return entry & kSweepPhysMask;
}
static uint64_t sweep_entry_base(uint64_t entry) noexcept {
    return entry & kSweepPhysMask;
}
// Only user-accessible entries can hold a restored user page.  The low
// identity subtree under PML4[0] is kernel-only (U=0); clearing it when a
// taken-over frame falls inside a huge kernel leaf broke the identity map.
static bool sweep_entry_is_user(uint64_t entry) noexcept {
    return (entry & (1ULL << 2)) != 0; // U/S bit
}
#elif defined(CONFIG_ARCH_AARCH64)
static constexpr uint64_t kSweepLevels = 4;
// Physical address field is bits [47:12]; UXN/PXN sit above it.
static constexpr uint64_t kSweepPhysMask = ((1ULL << 48) - 1) & ~0xFFFULL;
static bool sweep_entry_present(uint64_t entry, uint64_t) noexcept {
    return (entry & 1ULL) != 0;
}
static bool sweep_entry_is_leaf(uint64_t entry, uint64_t level) noexcept {
    // L0-L2: 0b11 = table, 0b01 = block.  L3: 0b11 = page.
    if (level == kSweepLevels - 1)
        return (entry & 3ULL) == 3ULL;
    return (entry & 3ULL) == 1ULL;
}
static uint64_t sweep_entry_child(uint64_t entry) noexcept {
    return entry & kSweepPhysMask;
}
static uint64_t sweep_entry_base(uint64_t entry) noexcept {
    return entry & kSweepPhysMask;
}
// Only user-accessible entries can hold a restored user page (see x86 note).
static bool sweep_entry_is_user(uint64_t entry) noexcept {
    return (entry & (1ULL << 6)) != 0; // AP[1]: EL0 access
}
#elif defined(CONFIG_ARCH_RISCV64)
static constexpr uint64_t kSweepLevels = 3; // Sv39: root = L2, leaf = L0
static constexpr uint64_t kSweepLeafBits = (1ULL << 1) | (1ULL << 3); // R | X
static bool sweep_entry_present(uint64_t entry, uint64_t) noexcept {
    return (entry & 1ULL) != 0;
}
static bool sweep_entry_is_leaf(uint64_t entry, uint64_t level) noexcept {
    return level == kSweepLevels - 1 || (entry & kSweepLeafBits) != 0;
}
static uint64_t sweep_entry_child(uint64_t entry) noexcept {
    return (entry >> 10) << 12; // PPN -> 4 KiB-aligned physical
}
static uint64_t sweep_entry_base(uint64_t entry) noexcept {
    return (entry >> 10) << 12;
}
// Only user-accessible entries can hold a restored user page (see x86 note).
static bool sweep_entry_is_user(uint64_t entry) noexcept {
    return (entry & (1ULL << 4)) != 0; // U bit
}
#endif

/// @brief Size covered by a leaf entry at @p level (9 bits per level).
static uint64_t sweep_leaf_size(uint64_t level) noexcept {
    return 1ULL << (12 + 9 * (kSweepLevels - 1 - level));
}

/// @brief True when any taken-over frame lies in [base, base + size).
static bool sweep_range_has_skip(uint64_t base, uint64_t size) noexcept {
    for (uint64_t si = 0; si < g_user_page_skip_list_count; ++si) {
        const uint64_t phys = g_user_page_skip_list[si] * arch::PAGE_SIZE;
        if (phys >= base && phys < base + size)
            return true;
    }
    return false;
}

static uint64_t sweep_table(uint64_t *table, uint64_t level,
                            uint64_t &visits) noexcept {
    // Issue #718: a page table handed in by a task is not trusted to be a
    // table.  Never descend past the architectural depth, and only read a
    // child page the PMM still owns as allocated - a stale/freed entry can
    // otherwise point at MMIO or unmapped memory, and a read there never
    // returns (silent zero-serial wedge inside snapshot_restore, IF=0).
    if (level >= kSweepLevels)
        return 0;
    uint64_t cleared = 0;
    // Root: user half only (VA[63:48] == 0 on every supported arch).
    const uint64_t entries = (level == 0) ? 256 : 512;
    for (uint64_t i = 0; i < entries; ++i) {
        const uint64_t entry = table[i];
        if (!sweep_entry_present(entry, level))
            continue;
        if (++visits > kSweepVisitBudget)
            panic("snapshot_restore: entry sweep budget exceeded");
        if (!sweep_entry_is_user(entry))
            continue; // kernel-only entry: never a restored user page
        if (sweep_entry_is_leaf(entry, level)) {
            if (level != kSweepLevels - 1 && g_user_page_skip_overflow)
                panic("snapshot_restore: huge leaf, skip list overflow");
            if (sweep_range_has_skip(sweep_entry_base(entry),
                                    sweep_leaf_size(level))) {
                table[i] = 0;
                ++cleared;
            }
            continue;
        }
        const uint64_t child = sweep_entry_child(entry);
        if (user_page_skip(child / arch::PAGE_SIZE)) {
            table[i] = 0;
            ++cleared;
            continue;
        }
        if (child == 0 || !PMM::is_allocated(child))
            continue;
        auto *child_table =
            reinterpret_cast<uint64_t *>(arch::HHDM_OFFSET + child);
        cleared += sweep_table(child_table, level + 1, visits);
    }
    return cleared;
}

/// @brief True when @p t is quarantined this cycle (INV-Q-1 membership).
static bool quarantined_is(const TaskControlBlock *t) noexcept {
    for (uint64_t i = 0; i < g_exempt_count; ++i) {
        if (g_exempt[i].t == t)
            return true;
    }
    return false;
}

/// @brief True when @p va lies inside a quarantined task's kstack slot
///        (INV-Q-10: an HHDM frame-reuse of the slot VA must not be rewound).
static bool quarantined_kstack_covers(uint64_t va) noexcept {
    for (uint64_t i = 0; i < g_exempt_count; ++i) {
        if (g_exempt[i].slot_va == 0)
            continue;
        if (va >= g_exempt[i].slot_va &&
            va < g_exempt[i].slot_va + g_exempt[i].slot_size)
            return true;
    }
    return false;
}

// Issue #704 test hooks (declared in test_isolate.hpp): let a test assert
// quarantine at one boundary and roll-back at the next.
bool snapshot_foreign_admissible(const TaskControlBlock *t) {
    return quarantined_is(t);
}

uint64_t snapshot_foreign_quarantined_count() {
    return g_exempt_count;
}

void snapshot_mark_taken_over_for_test(uint64_t page_index) {
    // Start from an empty set: the sampler resets the skip state at every
    // boundary (sample_user_page_skips), so a hook that appended to the
    // previous boundary's entries would let the sweep clear frames it never
    // marked - seen on KVM as the shared page table itself matching a stale
    // entry (smp_705_sweep_clears_taken_over_user_entry, #705).
    __builtin_memset(g_user_page_skip, 0, sizeof(g_user_page_skip));
    g_user_page_skip_list_count = 0;
    g_user_page_skip_overflow = false;
    if (page_index >= kUserPageSkipBits)
        return;
    g_user_page_skip[page_index / 8] |= static_cast<uint8_t>(1U << (page_index % 8));
    if (g_user_page_skip_list_count < kUserPageSkipListMax) {
        g_user_page_skip_list[g_user_page_skip_list_count++] = page_index;
    } else {
        g_user_page_skip_overflow = true;
    }
}

uint64_t snapshot_sweep_user_entries_for_test(uint64_t pml4_phys) {
    if (pml4_phys == 0)
        return 0;
    auto *root = reinterpret_cast<uint64_t *>(arch::HHDM_OFFSET +
                                              (pml4_phys & ~0xFFFULL));
    uint64_t visits = 0;
    return sweep_table(root, 0, visits);
}

// =====================================================================
// SMP-ready restore containment (issue #678, audits/plan-678-smp-restore.md).
//
// snapshot_restore() rewinds kernel stacks and TCB scheduling fields from
// the snapshot.  That is only safe for tasks that are NOT executing
// somewhere: a task that is a CPU's live `current` is running on that CPU
// (always: the per-CPU idle task; sometimes: a daemon or test task
// dispatched to the AP), and rewinding its stack replaces live interrupt
// frames / return addresses with snapshot-time bytes -> `ret` pops 0 ->
// RIP=0 -> nested #PF in the timer ISR -> first-chance halt without EOI ->
// APIC ISR latched -> the AP timer wedge.
//
// The set of live remote currents is frozen ONCE, inside the quiesce
// window and immediately after the cancel-all (INV-SMP-RESTORE-1: the
// adjacency of quiesce_enter() and freeze_remote_currents() IS the
// invariant).  Every later skip / repair / republish reads the frozen set,
// never the registry - restore_percpu() has already overwritten the
// per-CPU currents with snapshot values by then.
// =====================================================================
struct FrozenEntry {
    uint64_t cpu;
    uint8_t cls; // A = registry current, B = live/idle superset, C = late
    TaskControlBlock *t;
    TaskContext ctx;
    uint16_t isr_depth_save;
};
enum : uint8_t { FROZEN_A = 0, FROZEN_B = 1, FROZEN_C = 2 };
static constexpr uint64_t FROZEN_CAPACITY = CONFIG_MAX_TASKS + CONFIG_MAX_CPUS;
static FrozenEntry g_frozen[FROZEN_CAPACITY];
static uint64_t g_frozen_count = 0;

/// @brief True when @p t is in the frozen set (A union B union C).
///        Single-CPU boots: the set is empty, one loop check, no-op.
static bool frozen_remote_is(const TaskControlBlock *t) noexcept {
    for (uint64_t i = 0; i < g_frozen_count; ++i) {
        if (g_frozen[i].t == t)
            return true;
    }
    return false;
}

/// @brief One-shot capacity diagnostic (R27): the accounting proves this
///        cannot bind (A <= 7, B <= 64 - duplicates, C <= 7 => <= 71 < 72),
///        so a firing means a future membership change broke the bound and
///        must fail loudly instead of overrunning .bss.
static void frozen_capacity_reached(uint8_t cls) noexcept {
    static bool logged[3] = {false, false, false};
    if (cls > FROZEN_C || logged[cls])
        return;
    logged[cls] = true;
    Logger::raw_write("[SMP-RESTORE] frozen capacity reached (class ");
    Logger::raw_write(cls == FROZEN_A ? "A" : cls == FROZEN_B ? "B" : "C");
    Logger::raw_write(")\n");
}

/// @brief Fail-closed terminator for the one shape no test-only containment
///        can handle: a CPU's live current that is absent from the restored
///        snapshot task set.  The pool rewind (MemPool::restore_pool_data)
///        unconditionally rewrites every block, so the live TCB is destroyed
///        before any post-rewind hook could run, and pinning a block that was
///        free at capture trips ENSURE(!is_block_freed) - a panic anyway.
///        Declaring it a fatal harness-contract violation is the honest
///        choice; keeping such a task alive needs a production rewind
///        exemption (tracked follow-up issue).
[[noreturn]] static void
frozen_contract_violation(const TaskControlBlock *t, uint64_t cpu,
                          const char *reason) noexcept {
    Logger::raw_write("[SMP-RESTORE] live AP task id=");
    Logger::print_dec(t ? t->id : 0);
    Logger::raw_write(" on cpu ");
    Logger::print_dec(cpu);
    Logger::raw_write(" absent from the restored snapshot set - harness "
                      "contract violation: AP-affine tasks must join/drain "
                      "before the test returns reason=");
    Logger::raw_write(reason ? reason : "?");
    Logger::raw_write("\n");
    panic("snapshot_restore: live AP task absent from restored snapshot set");
    for (;;) {
        arch::pause(); // panic() halts; this only satisfies [[noreturn]]
    }
}

// ---------------------------------------------------------------------
// Issue #720: one side-effect-free classifier shared by the Pass-F gate
// and the read-only admission-reason hooks, so the reason a test observes
// can never drift from the reason the gate panics with.  Nothing below
// mutates g_skip, g_exempt, TCB bytes or pool/PMM state.
// ---------------------------------------------------------------------

/// @brief Pass-F row of a task outside the captured set (classification
///        only; the gate keeps the disposal, this keeps the decision).
enum class ForeignRow : uint8_t {
    Z_REAPED,
    Z_TERMINATED,
    ROW_P,
    ROW_S,
    ROW_Q,
};

/// @brief Row-P label (exact gate string, shared with the hooks).
static constexpr const char kRowPReason[] =
    "quarantined task left the RUNNING class";

/// @brief Snapshot task-set size, the same read freeze_remote_currents()
///        uses (0 when no snapshot exists).
static uint64_t snapshot_captured_task_count() noexcept {
    if (g_snapshot == nullptr)
        return 0;
    return *reinterpret_cast<const uint64_t *>(g_snapshot + off_sched_misc());
}

/// @brief Pure Pass-F row classification, exact gate order/shape.
///        Z (reaped) -> Z (terminated, not current) -> P (pinned, not
///        RUNNING) -> S (not RUNNING, not current) -> Q (everything else,
///        including a non-RUNNING task a CPU still publishes as current).
static ForeignRow classify_foreign_row(const TaskControlBlock *t) noexcept {
    if (t->state == TaskState::REAPED)
        return ForeignRow::Z_REAPED;
    if (t->state == TaskState::TERMINATED &&
        !Scheduler::is_current_on_any_cpu(t))
        return ForeignRow::Z_TERMINATED;
    if (t->state != TaskState::RUNNING) {
        // Row P: quarantined in an earlier cycle and no longer running.
        if (MemPool::is_block_pinned(t))
            return ForeignRow::ROW_P;
        // Row S: provably safe to reclaim.
        if (!Scheduler::is_current_on_any_cpu(t))
            return ForeignRow::ROW_S;
    }
    return ForeignRow::ROW_Q;
}

/// @brief True when the g_skip prefix plus @p t passes the pool's skip-list
///        validation.  Validates a stack-local copy - g_skip is untouched.
static bool skip_list_accepts(const TaskControlBlock *t) noexcept {
    if (g_skip.count >= MemPool::kSnapshotSkipMax)
        return false;
    MemPool::SnapshotSkipList probe = g_skip;
    probe.block[g_skip.count] = t;
    probe.count = g_skip.count + 1;
    size_t bad_index = 0;
    return MemPool::snapshot_skip_validate(probe, bad_index) ==
           errors::MEMPOOL_ERR_OK;
}

/// @brief Pure G1..G12 evaluation in gate order.  Returns nullptr when the
///        shape is admissible (and fills the out-params), else the exact
///        gate label.  G11 validates a stack-local probe; no real mutation.
static const char *
foreign_gate_reason(const TaskControlBlock *t, uint64_t captured_count,
                    uint64_t exempt_count, uint64_t *out_pages,
                    size_t *out_table_frames) noexcept {
    if (t->id == UINT64_MAX)
        return "G1 id";
    if (t->is_user_)
        return "G2 user task";
    const uint64_t base = reinterpret_cast<uint64_t>(t->kernel_stack);
    const uint64_t top = t->kernel_stack_top;
    if (t->stack_phys_ == 0 || base % arch::PAGE_SIZE != 0 ||
        top % arch::PAGE_SIZE != 0 || base < arch::HHDM_OFFSET || top <= base)
        return "G3 stack layout";
    const uint64_t pages = (top - base) / arch::PAGE_SIZE;
    if (pages == 0 || pages > 64)
        return "G3 stack size";
    if (PMM::quarantine_frames_validate(t->stack_phys_, pages) !=
        errors::PMM_ERR_OK)
        return "G4 stack frames";
    if (t->get_page_table() == 0)
        return "G5 no page table";
    const size_t table_frames =
        VMM::quarantine_private_tables_validate(t->get_page_table());
    if (table_frames == 0)
        return "G5 private tables";
    if (t->kstack_slot_va_ != 0) {
        const uint64_t rounded =
            ((pages * arch::PAGE_SIZE) + arch::PAGE_SIZE - 1) &
            ~(arch::PAGE_SIZE - 1);
        if (t->kstack_slot_va_ % arch::PAGE_SIZE != 0 ||
            t->kstack_slot_va_ < CONFIG_KSTACK_WINDOW_BASE ||
            t->kstack_slot_va_ + t->kstack_slot_size_ >
                CONFIG_KSTACK_WINDOW_BASE + CONFIG_KSTACK_WINDOW_SIZE ||
            t->kstack_slot_size_ != rounded + arch::PAGE_SIZE)
            return "G6 kstack slot";
    }
    if (t->task_obj_head_ != nullptr || t->task_obj_tail_ != nullptr)
        return "G7 pool-backed object attached";
    if (t->buf_list_head != -1)
        return "G8 buffer handle held";
    if (t->blocked_on_queue != nullptr || t->blocked_next != nullptr ||
        t->blocked_prev != nullptr)
        return "G9 IPC sender-chain linked";
    if (t->reply_wait)
        return "G10 reply-wait outstanding";
    if (g_skip.count >= MemPool::kSnapshotSkipMax)
        return "G11 skip capacity";
    if (!skip_list_accepts(t))
        return "G11 skip validate";
    // Issue #720 INV-720-6: overflow-safe equivalent of
    // `captured_count + exempt_count + 1 > CONFIG_MAX_TASKS` for every
    // reachable gate input (both counts bounded by CONFIG_MAX_TASKS), and
    // wrap-proof for the test-only capacity seam.
    if (captured_count > CONFIG_MAX_TASKS || exempt_count > CONFIG_MAX_TASKS ||
        captured_count + exempt_count >= CONFIG_MAX_TASKS)
        return "G12 task capacity";
    if (out_pages)
        *out_pages = pages;
    if (out_table_frames)
        *out_table_frames = table_frames;
    return nullptr;
}

/// @brief Shared body of the two reference hooks: would the Pass-F gate
///        admit @p t, and if not, which row/gate rejects it first.
static bool foreign_admissible_with_counts(const TaskControlBlock &t,
                                           const char **reason,
                                           uint64_t captured_count,
                                           uint64_t exempt_count) {
    if (reason)
        *reason = nullptr;
    if (g_snapshot == nullptr) {
        if (reason)
            *reason = "no snapshot";
        return false;
    }
    switch (classify_foreign_row(&t)) {
    case ForeignRow::Z_REAPED:
        if (reason)
            *reason = "row Z reaped";
        return false;
    case ForeignRow::Z_TERMINATED:
        if (reason)
            *reason = "row Z terminated";
        return false;
    case ForeignRow::ROW_P:
        if (reason)
            *reason = kRowPReason;
        return false;
    case ForeignRow::ROW_S:
        if (reason)
            *reason = "row S not executing";
        return false;
    case ForeignRow::ROW_Q:
        break;
    }
    const char *reject =
        foreign_gate_reason(&t, captured_count, exempt_count, nullptr, nullptr);
    if (reject != nullptr) {
        if (reason)
            *reason = reject;
        return false;
    }
    return true;
}

bool snapshot_foreign_admissible(const TaskControlBlock &t,
                                 const char **reason) {
    return foreign_admissible_with_counts(
        t, reason, snapshot_captured_task_count(), g_exempt_count);
}

bool snapshot_foreign_admissible_for_capacity_test(const TaskControlBlock &t,
                                                   const char **reason,
                                                   uint64_t captured_count,
                                                   uint64_t exempt_count) {
    return foreign_admissible_with_counts(t, reason, captured_count,
                                          exempt_count);
}

/// @brief Pass F of the freeze (issue #704): sweep the live task set for
///        tasks that are NOT in the captured snapshot array ("foreign") and
///        quarantine the ones that may be executing.
///        MUST run before Pass A: A consults quarantined_is(), which this
///        pass populates (load-bearing order, INV-Q-1).
///        Classification (plan §M2): Z (terminated/reaped) -> the zombie
///        drain owns it; P (alive, not RUNNING, pinned = quarantined in an
///        earlier cycle) -> fail closed; S (alive, not RUNNING, not pinned)
///        -> skip and reclaim; Q (RUNNING) -> full gate G1-G12, then admit.
static void freeze_foreign_tasks(uint64_t captured_count,
                                 TaskControlBlock *const *captured) noexcept {
    for (uint64_t i = 0; i < Scheduler::task_count(); ++i) {
        TaskControlBlock *t = Scheduler::task_at(i);
        if (!t || t->magic != TaskControlBlock::TCB_MAGIC)
            continue;
        bool member = false;
        for (uint64_t j = 0; j < captured_count; ++j) {
            if (captured[j] == t) {
                member = true;
                break;
            }
        }
        if (member)
            continue;
        // Row Z: the drain (which now runs after the stale unpin) owns it.
        // #706: EXCEPT a TERMINATED task a CPU still publishes as current -
        // the drain spares it (never frees a published stack), so skipping it
        // would only reach Pass A's fail-closed panic.  It falls through to
        // the Row Q admission gate (a TERMINATED live task is admissible) and
        // is quarantined.  REAPED stays skipped: teardown owns it and it is
        // never admitted.
        // #720: rows come from the shared classifier (same order as the
        // hooks); the disposal below stays here.
        switch (classify_foreign_row(t)) {
        case ForeignRow::Z_REAPED:
        case ForeignRow::Z_TERMINATED:
            continue;
        case ForeignRow::ROW_P:
            frozen_contract_violation(t, 0, kRowPReason);
        case ForeignRow::ROW_S: {
            // Row S: skip and reclaim (provably safe: the restored id table
            // gates every re-enqueue path through find_task()).
            // #706: a task a CPU still publishes as current is executing
            // there whatever its state label says (BLOCKED/TERMINATED is the
            // label, not the physical truth) - reclaiming would rewind the
            // stack the AP runs on. Those fall through to the Row Q gate
            // (quarantine) instead.
            static bool reclaimed_logged = false;
            if (!reclaimed_logged) {
                reclaimed_logged = true;
                Logger::raw_write("[SMP-RESTORE] foreign task id=");
                Logger::print_dec(t->id);
                Logger::raw_write(" not executing - reclaimed\n");
            }
            continue;
        }
        case ForeignRow::ROW_Q:
            break;
        }
        // ---- Row Q: the full admission gate, fail closed in order ----
        // #720: the gate itself is the shared classifier's pure predicate;
        // this site owns the disposal (panic on the first reason, then the
        // skip-list push the pool rewind consults).
        uint64_t pages = 0;
        size_t table_frames = 0;
        const char *reject = foreign_gate_reason(t, captured_count,
                                                g_exempt_count, &pages,
                                                &table_frames);
        if (reject != nullptr)
            frozen_contract_violation(t, 0, reject);
        g_skip.block[g_skip.count++] = t;
        ExemptEntry &entry = g_exempt[g_exempt_count];
        entry.cpu = 0;
        entry.t = t;
        entry.block = t;
        entry.stack_phys = t->stack_phys_;
        entry.stack_pages = pages;
        entry.pml4 = t->get_page_table();
        entry.slot_va = t->kstack_slot_va_;
        entry.slot_size = t->kstack_slot_size_;
        entry.table_frames = table_frames;
        ++g_exempt_count;
        static bool quarantine_logged = false;
        if (!quarantine_logged) {
            quarantine_logged = true;
            Logger::raw_write("[SMP-RESTORE] quarantined foreign task id=");
            Logger::print_dec(t->id);
            Logger::raw_write(" block=0x");
            Logger::print_hex(reinterpret_cast<uint64_t>(t));
            Logger::raw_write(" stack=0x");
            Logger::print_hex(t->stack_phys_);
            Logger::raw_write(" pages=");
            Logger::print_dec(pages);
            Logger::raw_write(" pml4=0x");
            Logger::print_hex(t->get_page_table());
            Logger::raw_write(" tables=");
            Logger::print_dec(table_frames);
            Logger::raw_write(" slot=0x");
            Logger::print_hex(t->kstack_slot_va_);
            Logger::raw_write("\n");
        }
    }
}

/// @brief Freeze the superset of tasks that may be executing somewhere
///        (INV-SMP-RESTORE-1/8).  Read-only; must be the statement directly
///        after Scheduler::quiesce_enter() in snapshot_restore().
///        Order F -> A -> B is binding (INV-Q-1): Pass F populates the
///        quarantine set Pass A consults.
static void freeze_remote_currents() noexcept {
    g_frozen_count = 0;
    g_exempt_count = 0;
    g_skip.clear();
    const uint64_t captured_count = snapshot_captured_task_count();
    auto *const captured = reinterpret_cast<TaskControlBlock *const *>(
        g_snapshot + off_sched_tasks());
    // ---- Pass F: foreign sweep (must be first) ----
    freeze_foreign_tasks(captured_count, captured);
    // ---- Pass A: registry currents ----
    for (uint64_t c = 1; c < CONFIG_MAX_CPUS; ++c) {
        TaskControlBlock *t = Scheduler::current_on_cpu(c);
        if (!t || t == Scheduler::current_task() ||
            t->magic != TaskControlBlock::TCB_MAGIC)
            continue;
        // Membership is verified read-only against the captured task array
        // (the id table/registry are about to be restored; the snapshot is
        // the world this restore will install).
        bool member = false;
        for (uint64_t i = 0; i < captured_count; ++i) {
            if (captured[i] == t) {
                member = true;
                break;
            }
        }
        if (!member) {
            if (!quarantined_is(t))
                frozen_contract_violation(t, c,
                                          "current not in snapshot set");
            // Record the owning CPU on the entry: a quarantined task is
            // never context/scheduling-repaired (nothing rewound it).
            bool recorded = false;
            for (uint64_t i = 0; i < g_exempt_count; ++i) {
                if (g_exempt[i].t == t) {
                    g_exempt[i].cpu = c;
                    recorded = true;
                    break;
                }
            }
            if (!recorded) {
                static bool no_entry_logged = false;
                if (!no_entry_logged) {
                    no_entry_logged = true;
                    Logger::raw_write(
                        "[SMP-RESTORE] quarantined current without entry "
                        "ptr=0x");
                    Logger::print_hex(reinterpret_cast<uint64_t>(t));
                    Logger::raw_write("\n");
                }
            }
            continue;
        }
        if (g_frozen_count >= FROZEN_CAPACITY) {
            frozen_capacity_reached(FROZEN_A);
            break;
        }
        g_frozen[g_frozen_count++] = {c, FROZEN_A, t, t->context,
                                      t->isr_depth_save};
    }
    // ---- Pass B: live / idle / AP-dispatchable superset ----
    // No membership check and no panic: a non-baseline RUNNING/queued task is
    // a test leftover; freezing it is harmless and aborting the suite for it
    // would turn a benign shape into an outage.
    for (uint64_t i = 0; i < Scheduler::task_count(); ++i) {
        TaskControlBlock *t = Scheduler::task_at(i);
        if (!t || t->magic != TaskControlBlock::TCB_MAGIC ||
            frozen_remote_is(t) || quarantined_is(t))
            continue;
        bool live = t->state == TaskState::RUNNING ||
                    Scheduler::is_idle_task(t);
        if (!live) {
            for (uint64_t c = 1; c < CONFIG_MAX_CPUS; ++c) {
                if (Scheduler::is_queued_on(*t, c)) {
                    live = true;
                    break;
                }
            }
        }
        if (!live)
            continue;
        if (g_frozen_count >= FROZEN_CAPACITY) {
            frozen_capacity_reached(FROZEN_B);
            break;
        }
        g_frozen[g_frozen_count++] = {0, FROZEN_B, t, t->context,
                                      t->isr_depth_save};
    }
}

/// @brief Undo restore_task_fields()'s unconditional write of TaskContext
///        (incl. context.rsp), isr_depth_save and scheduling state for
///        frozen tasks.
///        (1) context repair for EVERY entry (INV-3c): a stack-only skip
///        would leave the mixed live-stack / snapshot-rsp pair;
///        (2) scheduling repair for class A only (INV-3): leave it RUNNING
///        and unqueued so rebuild_ready_queue() cannot re-enqueue a task the
///        AP is physically running (spec 7 "RQ: a current task must never be
///        queued").  Class B keeps the restored scheduling state so it stays
///        normally dispatchable (INV-3b).
///        INV-SMP-RESTORE-7: every mutation is gated on
///        magic + find_task(id) == t; on failure NOTHING is written.
static void repair_frozen_entries() noexcept {
    for (uint64_t i = 0; i < g_frozen_count; ++i) {
        FrozenEntry &entry = g_frozen[i];
        if (!entry.t || entry.t->magic != TaskControlBlock::TCB_MAGIC ||
            Scheduler::find_task(entry.t->id) != entry.t) {
            static bool repair_skip_logged = false;
            if (!repair_skip_logged) {
                repair_skip_logged = true;
                Logger::raw_write(
                    "[SMP-RESTORE] repair skipped: frozen index=");
                Logger::print_dec(i);
                Logger::raw_write(" not in restored task set\n");
            }
            continue;
        }
        entry.t->context = entry.ctx;
        entry.t->isr_depth_save = entry.isr_depth_save;
        if (entry.cls != FROZEN_A)
            continue;
        entry.t->state = TaskState::RUNNING;
        entry.t->in_ready_queue_ = false;
        entry.t->in_edf_queue_ = false;
        entry.t->runq_next_ = nullptr;
        entry.t->runq_prev_ = nullptr;
        entry.t->edf_next_ = nullptr;
        entry.t->edf_prev_ = nullptr;
    }
}

/// @brief Single publish of the per-CPU pod (INV-4): the pod is built from the
///        snapshot copy, but every AP `current` is overwritten with the LIVE
///        registry value read before the write - the snapshot's and the
///        freeze-time currents are never installed (W4 gone, no re-stale of a
///        post-freeze completion).  A divergence from the freeze-time value
///        is the class-C detector: log it, append it to the frozen set (stack
///        skip) and run the validated class-A scheduling repair on it.
static void publish_carry_live(const SchedPerCpuPod &snapshot_pod) noexcept {
    static SchedPerCpuPod s_pod;
    s_pod = snapshot_pod;
    for (uint64_t c = 1; c < CONFIG_MAX_CPUS; ++c) {
        TaskControlBlock *live = Scheduler::current_on_cpu(c);
        s_pod.current[c] = live;
        TaskControlBlock *at_freeze = nullptr;
        for (uint64_t i = 0; i < g_frozen_count; ++i) {
            if (g_frozen[i].cls == FROZEN_A && g_frozen[i].cpu == c) {
                at_freeze = g_frozen[i].t;
                break;
            }
        }
        // A quarantined AP current is the expected steady state, not a
        // post-freeze completion: never misread it as class C.
        for (uint64_t i = 0; i < g_exempt_count; ++i) {
            if (g_exempt[i].cpu == c) {
                at_freeze = g_exempt[i].t;
                break;
            }
        }
        if (live == at_freeze)
            continue;
        static bool switch_logged = false;
        if (!switch_logged) {
            switch_logged = true;
            Logger::raw_write("[SMP-RESTORE] post-freeze switch cpu=");
            Logger::print_dec(c);
            Logger::raw_write(" old=");
            Logger::print_dec(at_freeze ? at_freeze->id : 0);
            Logger::raw_write(" new=");
            Logger::print_dec(live ? live->id : 0);
            Logger::raw_write("\n");
        }
        if (!live)
            continue; // nothing to skip; restore_percpu falls back to idle
        if (g_frozen_count >= FROZEN_CAPACITY) {
            frozen_capacity_reached(FROZEN_C);
        } else {
            // ctx is unused for class C (the context repair already ran).
            g_frozen[g_frozen_count++] = {c, FROZEN_C, live, TaskContext{},
                                          0};
        }
        if (live->magic != TaskControlBlock::TCB_MAGIC ||
            Scheduler::find_task(live->id) != live) {
            static bool target_logged = false;
            if (!target_logged) {
                target_logged = true;
                Logger::raw_write("[SMP-RESTORE] post-freeze switch target "
                                  "not in restored set ptr=0x");
                Logger::print_hex(reinterpret_cast<uint64_t>(live));
                Logger::raw_write("\n");
            }
            continue;
        }
        live->state = TaskState::RUNNING;
        if (live->in_ready_queue_ || live->in_edf_queue_)
            Scheduler::dequeue_ready(*live);
    }
    Scheduler::restore_percpu(s_pod);
}

/// @brief Issue #704 (M5.3): roll back the previous cycle's exemptions that
///        are no longer admitted THIS cycle.  MUST run before
///        drain_zombie_list(): the drain rotates past pinned corpses forever
///        and MemPool::free() warn-keeps a pinned block, so without this a
///        joined task's block would be stranded for the rest of the boot.
///        Latches are per boot (a fresh boot per qemu_test.py run).
static void unpin_stale_exemptions() noexcept {
    uint64_t reclaimed = 0;
    for (uint64_t i = 0; i < g_exempt_prev_count; ++i) {
        ExemptPrev &prev = g_exempt_prev[i];
        bool still_admitted = false;
        for (uint64_t j = 0; j < g_exempt_count; ++j) {
            if (g_exempt[j].block == prev.block) {
                still_admitted = true;
                break;
            }
        }
        if (still_admitted)
            continue;
        if (!prev.t || prev.t->magic != TaskControlBlock::TCB_MAGIC) {
            MemPool::unpin_block(prev.block);
            ++reclaimed;
            continue;
        }
        if (Scheduler::is_current_on_any_cpu(prev.t)) {
            static bool still_current_logged = false;
            if (!still_current_logged) {
                still_current_logged = true;
                Logger::raw_write(
                    "[SMP-RESTORE] stale exemption still current: kept\n");
            }
            continue;
        }
        if (prev.t->state == TaskState::TERMINATED ||
            prev.t->state == TaskState::REAPED ||
            Scheduler::find_task(prev.t->id) != prev.t) {
            MemPool::unpin_block(prev.block);
            ++reclaimed;
        } else {
            static bool alive_logged = false;
            if (!alive_logged) {
                alive_logged = true;
                Logger::raw_write(
                    "[SMP-RESTORE] stale exemption alive: kept\n");
            }
        }
    }
    if (reclaimed != 0) {
        static bool reclaimed_logged = false;
        if (!reclaimed_logged) {
            reclaimed_logged = true;
            Logger::raw_write("[SMP-RESTORE] reclaimed n=");
            Logger::print_dec(reclaimed);
            Logger::raw_write("\n");
        }
    }
}

#if defined(CONFIG_DEBUG)
/// @brief One-shot bounded census of the frozen set (INV-8 observability,
///        R20/R22): the attribution table compares panic-dump ids against
///        frozen membership, so the ids must be in the log.  At most 16 ids
///        per class, no allocation, no unbounded serial.  Per-boot latch
///        (R29b): a fresh boot per qemu_test.py run reads the first fire.
static void frozen_census_log_once() noexcept {
    static bool logged = false;
    if (logged)
        return;
    logged = true;
    uint64_t count_a = 0;
    uint64_t count_b = 0;
    for (uint64_t i = 0; i < g_frozen_count; ++i) {
        if (g_frozen[i].cls == FROZEN_A)
            ++count_a;
        else if (g_frozen[i].cls == FROZEN_B)
            ++count_b;
    }
    Logger::raw_write("[SMP-RESTORE] frozen A=");
    Logger::print_dec(count_a);
    Logger::raw_write(" B=");
    Logger::print_dec(count_b);
    Logger::raw_write("\n");
    const uint8_t classes[2] = {FROZEN_A, FROZEN_B};
    const char *const names[2] = {"A", "B"};
    for (int k = 0; k < 2; ++k) {
        Logger::raw_write("[SMP-RESTORE] frozen ");
        Logger::raw_write(names[k]);
        Logger::raw_write(" ids=[");
        uint64_t shown = 0;
        uint64_t total = 0;
        for (uint64_t i = 0; i < g_frozen_count; ++i) {
            if (g_frozen[i].cls != classes[k])
                continue;
            ++total;
            if (shown < 16) {
                if (shown)
                    Logger::raw_write(",");
                Logger::print_dec(g_frozen[i].t ? g_frozen[i].t->id : 0);
                ++shown;
            }
        }
        Logger::raw_write("]");
        if (total > shown) {
            Logger::raw_write(" +");
            Logger::print_dec(total - shown);
            Logger::raw_write(" more");
        }
        Logger::raw_write("\n");
    }
}
#endif

bool snapshot_create() {
    arch::IrqGuard guard;
#if defined(CONFIG_DEBUG)
    // gs-base-swapgs-audit corrective #3 (issue #6): the snapshot window must
    // run with IF=0 — no maskable interrupt may re-arm a deferred switch or
    // touch GS mid-window.  The IrqGuard above guarantees it; ENSURE so a
    // nested guard that silently re-enabled IRQs panics at the source.
    ENSURE(!arch::interrupts_enabled());
#endif
    // #190 M13: zero the SchedContext sidecar counters before capturing the
    // baseline so per-test assertions never see a previous test's overrun or
    // fault tally; snapshot_restore calls sched_context_snapshot_reset().
    sched_context_snapshot_drain();
    // ---- Harness CSpace pre-creation (issue #360) ----
    // The harness (PID 1 test runner) installs caps during tests.  Its
    // root CNode must pre-date EVERY snapshot capture (MemPool bitmap
    // AND counters) — otherwise the first ensure_cspace() after a
    // restore mints it mid-test and reads as a +1 CNode residual.
    // Paired with the restore-time keep in restore_task_fields(): the
    // pointer persists across cycles while the pool rewind resets slot
    // content to this baseline-empty state.  MemPool-backed only (no
    // PMM/PT-pool interaction), so all captures below stay exact.
    if (auto *harness = Scheduler::get_harness_task())
        harness->ensure_cspace();
    // #476 S5-A: pre-create the FrameUserMap leaf tables for the VFSD and
    // block-srv SHM windows before the snapshot baseline.  Both PDs bind
    // lazily on the first test op; without this preallocation the first
    // SYS_FRAME_MAP allocates a leaf page inside a per-test ResourceTracker
    // window (PMM +1 residual, then skipped by user-page restore).
    {
        const uint64_t roles[3] = {
            vfs_client::get_pid(),
#if CONFIG_BLOCK_SRV
            block_srv::get_block_srv_pid(),
#else
            0,
#endif
#if CONFIG_MEM_MGR_SRV
            // #803: mem-mgr binds lazily too; its map-page FRAME_MAP
            // allocates the same leaf on BURST_FIRST_OP otherwise.
            sdf::mem_mgr_srv::get_pid(),
#else
            0,
#endif
        };
        for (uint64_t pid : roles) {
            if (pid == 0)
                continue;
            auto *t = Scheduler::find_task(pid);
            if (t == nullptr || t->magic != TaskControlBlock::TCB_MAGIC ||
                !t->is_user_ || t->get_page_table() == 0)
                continue;
            (void)VMM::preallocate_user_window(
                t->get_page_table(), CONFIG_USER_SHM_VA_BASE, 8,
                CONFIG_USER_SHM_REGION_SIZE);
        }
    }
    // Issue #25 C1: the AP is quiesced across the whole snapshot window
    // (flag + cancel all arms per the spec order).  The window opens right
    // after the snapshot-buffer allocation below (an alloc-failure early
    // return must not leak a parked AP) and is closed by the quiesce_exit()
    // at the end of this function.  No outer global take (non-recursive lock
    // + nested takers inside): safety comes from restore-time healing -
    // rebuild_ready_queue re-derives queues from task states, RSP-match
    // re-identifies current, magic checks drop stale entries, mailbox is
    // cleared (never restored), and the AP's try-gated paths cannot
    // interleave destructively (quiesced + cancelled).

    // Count user-owned pages from the owner bitmap
    size_t user_page_count = 0;
    size_t total_pages_sys = PMM::total_memory() / arch::PAGE_SIZE;
    {
        uint8_t *owner_bmp = PMM::owner_bitmap_ptr();
        for (size_t i = 0; i < total_pages_sys; ++i) {
            if ((owner_bmp[i / 8] >> (i % 8)) & 1)
                ++user_page_count;
        }
    }

    uint64_t task_count = Scheduler::task_count();
    size_t total = total_size(user_page_count, task_count);
    size_t pages = (total + arch::PAGE_SIZE - 1) / arch::PAGE_SIZE;
    // Allocate 2 extra pages for guard pages (before and after buffer)
    size_t guard_pages = pages + 2;
    uint64_t phys = PMM::alloc_contiguous(guard_pages);
    if (!phys) {
        return false;
    }
    // Guard page before (phys), then buffer pages, then guard page after
    uint64_t guard_before_phys = phys;
    uint64_t buf_phys = phys + arch::PAGE_SIZE;
    uint64_t guard_after_phys = phys + (guard_pages - 1) * arch::PAGE_SIZE;
#if defined(CONFIG_ARCH_RISCV64)
    // Issue #29: guard pages are skipped on riscv64 (map/unmap uses the
    // x86-shaped VMM backend) — silence -Werror for the then-unused vars.
    (void)guard_before_phys;
    (void)guard_after_phys;
#endif
    g_snapshot = reinterpret_cast<uint8_t *>(buf_phys + arch::HHDM_OFFSET);
    g_snapshot_size = total;
    g_snapshot_guard_phys = phys;
    g_snapshot_guard_pages = guard_pages;
    g_snapshot_buf_frame = buf_phys;

    // Open the quiesce window here: it must also cover the PMM / MemPool /
    // PD / kstack captures below (an AP allocation during the MemPool byte
    // capture tears the captured pool -> a phantom allocation replayed by
    // every restore).
    Scheduler::quiesce_enter();

    // ---- PMM ----
    {
        __builtin_memcpy(g_snapshot + off_pmm_bitmap(), PMM::bitmap_ptr(),
                         PMM::bitmap_bytes());
        __builtin_memcpy(g_snapshot + off_pmm_owner(), PMM::owner_bitmap_ptr(),
                         PMM::bitmap_bytes());
        *reinterpret_cast<uint64_t *>(g_snapshot + off_pmm_free()) =
            PMM::free_pages_ref();
    }

    // ---- Pin baseline TCB memory ----
    // The scheduler snapshot stores raw TCB pointers.  Pin every baseline
    // task's MemPool block so it can never be recycled onto a test-allocated
    // task; otherwise the captured pointer would alias a foreign TCB, the live
    // task set and ResourceTracker baseline would silently drift (the "Tasks
    // -5" corruption), and the run could hard-crash on a use-after-free.
    // Done BEFORE the MemPool meta capture so the snapshot's pinned_bitmap
    // includes these baseline pins (restore_pool_meta restores them, rolling
    // back only test-added pins).
    // Dead tasks (TERMINATED/REAPED zombies such as the boot user-app
    // placeholder) are NEVER pinned: pinning them makes drain_zombie_list
    // skip them forever (pinned rotate-skip), so the zombie section never
    // empties and their block — recycled after the reap — would keep a
    // stale pin on an unrelated future task. A dead task needs no
    // pointer stability (nothing references it after the reap).
    for (auto *t = Scheduler::all_tasks().first_ptr(); t;
         t = Scheduler::all_tasks().next_ptr(t)) {
        if (t->magic == TaskControlBlock::TCB_MAGIC &&
            t->state != TaskState::TERMINATED &&
            t->state != TaskState::REAPED)
            MemPool::pin_block(t);
    }

#if defined(CONFIG_DEBUG)
    // Issue #321 diagnostic: report any task whose message inbox is NON-EMPTY
    // at snapshot time.  Sampled immediately BEFORE the MemPool byte-capture
    // below; the whole of snapshot_create() runs under the top-level
    // arch::IrqGuard, so the scan and the capture are atomic on the BSP (no
    // task can push/consume between them).  A queued message is captured
    // inside the task's TCB block and byte-restored on every snapshot_restore,
    // so it would be resurrected on each test boundary (duplicate IPC
    // delivery).  The suite boot path settles all inboxes before the snapshot
    // (kernel.cpp init_task_main), so this MUST stay 0; a non-zero value means
    // a message is in flight at the baseline and will be replayed.  Log-only
    // here; the invariant is asserted by ipc_snapshot_baseline_inbox_quiescent.
    g_baseline_nonempty_inbox_count = 0;
    for (auto *t = Scheduler::all_tasks().first_ptr(); t;
         t = Scheduler::all_tasks().next_ptr(t)) {
        if (t->magic != TaskControlBlock::TCB_MAGIC)
            continue;
        if (t->msg_queue.count != 0) {
            ++g_baseline_nonempty_inbox_count;
            Logger::raw_write("[SNAP:IPC] non-empty inbox at snapshot id=");
            Logger::print_dec(t->id);
            Logger::raw_write(" count=");
            Logger::print_dec(t->msg_queue.count);
            Logger::raw_write(" head=");
            Logger::print_dec(t->msg_queue.head);
            Logger::raw_write(" tail=");
            Logger::print_dec(t->msg_queue.tail);
            Logger::raw_write("\n");
        }
    }
#endif

    // Issue #640: the R-MEM supervisor slot is never captured, so clear
    // it before the first test as well — a wipe here makes a
    // first-position registering test valid.
    kernel::mem_pressure::supervisor_snapshot_reset();

    // ---- MemPool ----
    {
        auto *meta = reinterpret_cast<MemPool::PoolMeta *>(g_snapshot +
                                                           off_mempool_meta());
        for (size_t i = 0; i < MemPool::pool_count(); ++i)
            MemPool::capture_pool_meta(i, meta[i], MemPool::SnapshotSkipList{});
        MemPool::capture_pool_data(g_snapshot + off_mempool_data(),
                                   MemPool::SnapshotSkipList{});
    }

    // ---- Scheduler ----
    // (the quiesce window is already open - see the top of this function)
    {
        auto *tasks = reinterpret_cast<TaskControlBlock **>(g_snapshot +
                                                             off_sched_tasks());
        auto *idtable = reinterpret_cast<TaskControlBlock **>(
            g_snapshot + off_sched_idtable());
        auto *misc =
            reinterpret_cast<uint64_t *>(g_snapshot + off_sched_misc());
        bool &preempt = *reinterpret_cast<bool *>(
            g_snapshot + off_sched_misc() + sizeof(uint64_t) * 4);
        TaskControlBlock *idle_dummy = nullptr;
        Scheduler::capture_state(tasks, idtable, misc[0], misc[1], misc[2],
                                 idle_dummy, preempt, &misc[6], &misc[7],
                                 &misc[8]);
        __builtin_memcpy(&misc[3], &idle_dummy, sizeof(idle_dummy));
        auto *shell_ptr = Scheduler::get_shell_task();
        __builtin_memcpy(&misc[5], &shell_ptr, sizeof(shell_ptr));

        // Save PIT/Timer tick count so pit_init_sets_divisor passes after
        // snapshot_restore — the hardware keeps running but the software
        // counter starts at 0 at boot and is not part of any saved region.
        misc[9] = arch::Timer::ticks();

        // Save per-task plain fields for deep-copy restoration
        auto *task_fields = reinterpret_cast<Scheduler::TaskFields *>(
            g_snapshot + off_sched_task_fields());
        Scheduler::capture_task_fields(task_fields);

        // Save full ReadyQueueManager PODs, one per CPU (issue #25 C1).
        // Runs under quiesce + global lock (see snapshot entry): the AP
        // cannot mutate queues mid-capture.
        auto *rqpod = reinterpret_cast<ReadyQueuePOD *>(g_snapshot +
                                                        off_sched_rqpod());
        for (uint64_t c = 0; c < CONFIG_MAX_CPUS; ++c)
            Scheduler::capture_rqpod(rqpod[c], c);

        // Save per-CPU scheduler runtime (currents, switch atoms,
        // mailbox).  Same quiesce+lock window as the queues above.
        auto *percpu = reinterpret_cast<SchedPerCpuPod *>(
            g_snapshot + off_sched_percpu());
        Scheduler::capture_percpu(*percpu);

#if defined(CONFIG_ARCH_X86_64)
        // Save per-CPU TPR shadows (issue #26).  Same quiesce+lock window
        // as the queues above; shadows are own-CPU-only by design.
        auto *shadows = reinterpret_cast<uint64_t *>(g_snapshot +
                                                     off_tpr_shadows());
        for (uint64_t c = 0; c < CONFIG_MAX_CPUS; ++c)
            shadows[c] = arch::per_cpu[c].tpr_shadow;
#endif
    }

    // ---- Daemon ----
    {
        auto *entries = reinterpret_cast<daemon::DaemonEntry *>(
            g_snapshot + off_daemon_entries());
        uint64_t &num =
            *reinterpret_cast<uint64_t *>(g_snapshot + off_daemon_num());
        daemon::capture_state(entries, num);
    }

    // ---- VFSD / IOCD PIDs ----
    *reinterpret_cast<uint64_t *>(g_snapshot + off_vfsd_pid()) =
        vfs_client::get_pid();
    *reinterpret_cast<uint64_t *>(g_snapshot + off_iocd_pid()) =
        iocd::get_iocd_pid();
    *reinterpret_cast<uint64_t *>(g_snapshot + off_watchdogd_pid()) =
        watchdogd::get_watchdogd_pid();
    // Issue #340 P1: snapshot the keyboard-ownership routing flag.
    *reinterpret_cast<uint64_t *>(g_snapshot + off_kbd_owned()) =
        iocd::is_keyboard_owned() ? 1ULL : 0ULL;
    Logger::info("[SNAP:SAVE] vfsd_pid=%u iocd_pid=%u watchdogd_pid=%u",
                 vfs_client::get_pid(), iocd::get_iocd_pid(),
                 watchdogd::get_watchdogd_pid());

    // ---- BufferPool ----
    BufferPool::capture_state(
        kernel::Span<uint8_t>(g_snapshot + off_bufpool(),
                              BufferPool::state_bytes()));

    // ---- User page content + canary guards ----
    {
        // Set canaries before and after nu to detect stray writes
        *reinterpret_cast<uint64_t *>(g_snapshot + off_canary_before()) =
            CANARY_BEFORE;
        *reinterpret_cast<uint64_t *>(g_snapshot + off_user_page_count()) =
            user_page_count;
        *reinterpret_cast<uint64_t *>(g_snapshot + off_user_page_count_copy()) =
            user_page_count;
        *reinterpret_cast<uint64_t *>(g_snapshot + off_canary_after()) =
            CANARY_AFTER;
        uint8_t *out = g_snapshot + off_user_page_data();
        uint8_t *owner_bmp = PMM::owner_bitmap_ptr();
        for (size_t i = 0; i < total_pages_sys; ++i) {
            if ((owner_bmp[i / 8] >> (i % 8)) & 1) {
                *reinterpret_cast<uint64_t *>(out) = i;
                __builtin_memcpy(out + sizeof(uint64_t),
                                 reinterpret_cast<void *>(i * arch::PAGE_SIZE +
                                                          arch::HHDM_OFFSET),
                                 arch::PAGE_SIZE);
                out += sizeof(uint64_t) + arch::PAGE_SIZE;
            }
        }
    }

    // ---- Kernel PML4 user entries save ----
    // Preserve PML4[0..255] across test cycles so user-space mappings
    // set up by the ELF loader survive snapshot_restore.  Without this,
    // is_user_string and copy_from_user would crash on unmapped pages.
    {
        uint64_t pml4_phys = VMM::get_kernel_pml4();
        if (pml4_phys) {
            auto *pml4 = reinterpret_cast<uint64_t *>(
                arch::HHDM_OFFSET + (pml4_phys & ~0xFFFULL));
            __builtin_memcpy(
                g_snapshot + off_kstack_header(user_page_count) -
                    PML4_USER_BYTES,
                pml4, PML4_USER_BYTES);
        }
    }

    // ---- Kernel stacks (save all tasks) ----
    {
        uint64_t num_kstacks = Scheduler::task_count();
        *reinterpret_cast<uint64_t *>(
            g_snapshot + off_kstack_header(user_page_count)) = num_kstacks;
        uint8_t *out =
            g_snapshot + off_kstack_header(user_page_count) + sizeof(uint64_t);
        for (uint64_t i = 0; i < num_kstacks; ++i) {
            auto *t = Scheduler::task_at(i);
            if (!t || !t->kernel_stack) {
                // Write a sentinel entry so we can skip at restore
                *reinterpret_cast<uint64_t *>(out) = 0;
                *reinterpret_cast<uint64_t *>(out + sizeof(uint64_t)) = 0;
                out += KSTACK_ENTRY_SIZE;
                continue;
            }
            // Save kernel_stack virtual address for matching at restore
            *reinterpret_cast<uint64_t *>(out) =
                reinterpret_cast<uint64_t>(t->kernel_stack);
            uint64_t kstack_size = t->kernel_stack_top -
                                   reinterpret_cast<uint64_t>(t->kernel_stack);
            *reinterpret_cast<uint64_t *>(out + sizeof(uint64_t)) = kstack_size;
            __builtin_memcpy(out + sizeof(uint64_t) * 2, t->kernel_stack,
                             kstack_size);
            out += KSTACK_ENTRY_SIZE;
        }
    }

    // ---- Kernel-stack window snapshot (v0.4.0 MP-6.3) ----
    kernel::kslot_snapshot_capture(
        g_snapshot + off_kslot_snapshot(user_page_count, task_count));

    // ---- Kernel-stack window snapshot (v0.4.0 MP-6.3) ----
    kernel::kslot_snapshot_capture(
        g_snapshot + off_kslot_snapshot(user_page_count, task_count));

    // ---- HHDM PD save ----
    // Save the HHDM tables so snapshot_restore can undo huge-page splits
    // performed by kernel-space VMM tests.
    // x86_64: save PDPT[0]→PD (512 entries, PD[256] block shape).
    // aarch64 (issue #524): save the L0[256]→L1 table plus the child L2
    // tables for slots 0/1/256 (MMIO alias, RAM window, upper HHDM) — the
    // old x86-shaped walk saved L1[0] (the MMIO L2), missing every RAM
    // split, and the restore gate below skipped it all as CORRUPTED.
    // Issue #29: 4-level-MMU-shaped only (PML4[256] walk, ~0xFFF PTE
    // decode).  Sv39 has 3 levels and (pte>>10)<<12 decode — this walk
    // misdecodes L0 entries into unmapped HHDM (load fault).  Skipped on
    // riscv64: its Sv39 map_page branch never sets the hhdm/identity-
    // modified flags, so the flag-gated restores below stay unfired
    // regardless; the real Sv39 save/restore backend is #152 follow-up.
#if defined(CONFIG_ARCH_X86_64)
    {
        uint64_t pml4_phys = VMM::get_kernel_pml4();
        if (pml4_phys) {
            auto *pml4 = reinterpret_cast<uint64_t *>(
                arch::HHDM_OFFSET + (pml4_phys & ~0xFFFULL));
            if (pml4[256] & 1) {
                auto *pdpt = reinterpret_cast<uint64_t *>(
                    arch::HHDM_OFFSET + (pml4[256] & ~0xFFFULL));
                if (pdpt[0] & 1) {
                    auto *pd = reinterpret_cast<uint64_t *>(
                        arch::HHDM_OFFSET + (pdpt[0] & ~0xFFFULL));
                    __builtin_memcpy(
                        g_snapshot + off_hhdm_pd(user_page_count, task_count),
                        pd, HHDM_PD_BYTES);
                }
            }
        }
    }
#endif
#if defined(CONFIG_ARCH_AARCH64)
    {
        constexpr uint64_t kSlots[] = {0, 1, 256};
        uint64_t pml4_phys = VMM::get_kernel_pml4();
        if (pml4_phys) {
            auto *l0 = reinterpret_cast<uint64_t *>(
                arch::HHDM_OFFSET + (pml4_phys & ~0xFFFULL));
            if ((l0[256] & 3ULL) == 3ULL) {
                auto *l1 = reinterpret_cast<uint64_t *>(
                    arch::HHDM_OFFSET + (l0[256] & ~0xFFFULL));
                uint8_t *dst =
                    g_snapshot + off_hhdm_pd(user_page_count, task_count);
                __builtin_memcpy(dst, l1, 512 * sizeof(uint64_t));
                for (size_t si = 0; si < 3; ++si) {
                    uint64_t e = l1[kSlots[si]];
                    uint8_t *slot_dst =
                        dst + (1 + si) * 512 * sizeof(uint64_t);
                    if ((e & 3ULL) == 3ULL) {
                        auto *l2 = reinterpret_cast<uint64_t *>(
                            arch::HHDM_OFFSET + (e & ~0xFFFULL));
                        __builtin_memcpy(slot_dst, l2,
                                         512 * sizeof(uint64_t));
                    } else {
                        __builtin_memset(slot_dst, 0,
                                         512 * sizeof(uint64_t));
                    }
                }
            }
        }
    }
#endif

    // ---- Identity PD save ----
    // Save PML4[0]→PDPT[0]→PD (PD_IDENTITY phys 0x3000, 512 entries) so
    // snapshot_restore can undo huge-page splits in the LOW identity map.
    // Always captured (pristine boot state at class start); the restore is
    // gated on identity_was_modified().
    // Issue #29: same 4-level gate as above (misdecodes Sv39 L0[0]).
#if defined(CONFIG_ARCH_X86_64) || defined(CONFIG_ARCH_AARCH64)
    {
        uint64_t pml4_phys = VMM::get_kernel_pml4();
        if (pml4_phys) {
            auto *pml4 = reinterpret_cast<uint64_t *>(
                arch::HHDM_OFFSET + (pml4_phys & ~0xFFFULL));
            if (pml4[0] & 1) {
                auto *pdpt = reinterpret_cast<uint64_t *>(
                    arch::HHDM_OFFSET + (pml4[0] & ~0xFFFULL));
                if (pdpt[0] & 1) {
                    auto *pd = reinterpret_cast<uint64_t *>(
                        arch::HHDM_OFFSET + (pdpt[0] & ~0xFFFULL));
                    __builtin_memcpy(
                        g_snapshot + off_ident_pd(user_page_count, task_count),
                        pd, IDENTITY_PD_BYTES);
                }
            }
        }
    }
#endif
#if defined(CONFIG_ARCH_RISCV64)
    // Issue #152: Sv39 save backend. The kernel table layout comes from
    // boot.S: L0[258]→L1 covers the HHDM RAM window (128 × 2MB leaves).
    // Save the L1 table whole (512 entries = HHDM_PD_BYTES, buffer size
    // unchanged) so the flag-gated restore below can undo test splits.
    // Codec mirrors BlockGuard (test_riscv64.cpp): V=bit0, leaf=R|W|X,
    // child phys = ((entry >> 10) << 12).
    {
        constexpr size_t kHhdmL0 = kRiscvHhdmL0;
        uint64_t pml4_phys = VMM::get_kernel_pml4();
        if (pml4_phys) {
            auto *l0 = reinterpret_cast<uint64_t *>(
                arch::HHDM_OFFSET + (pml4_phys & ~0xFFFULL));
            uint64_t e = l0[kHhdmL0];
            if ((e & 1ULL) && (e & 0xEU) == 0) {
                uint64_t l1_phys = ((e >> 10) << 12) & 0xFFFFFFFFFFF000ULL;
                auto *l1 = reinterpret_cast<uint64_t *>(arch::HHDM_OFFSET +
                                                        l1_phys);
                __builtin_memcpy(
                    g_snapshot + off_hhdm_pd(user_page_count, task_count),
                    l1, 512 * sizeof(uint64_t));
            }
        }
    }
#endif

    // ---- Map-then-unmap guard pages (after PD save, so saved PD is clean) ----
    // Guard pages must be within HHDM window (phys < 128MB) and above reserved
    // kernel area (phys > 11MB).  If they're at the window edge, skip them.
    // Issue #29: skipped on riscv64 — VMM::map_page uses the same x86-shaped
    // backend (#152), and mapping would set the modified flags, arming the
    // (also x86-shaped) restore path.
#if defined(CONFIG_ARCH_X86_64) || defined(CONFIG_ARCH_AARCH64)
    {
        uint64_t gb_end = guard_before_phys + arch::PAGE_SIZE;
        uint64_t ga_end = guard_after_phys + arch::PAGE_SIZE;
        uint64_t hhdm_limit = 128ULL * 1024 * 1024;
        if (guard_before_phys >= 0xB00000ULL && gb_end <= hhdm_limit) {
            uint64_t gb_va = arch::HHDM_OFFSET + guard_before_phys;
            VMM::map_page(gb_va, guard_before_phys, false);
            VMM::unmap_page(gb_va);
        }
        if (guard_after_phys >= 0xB00000ULL && ga_end <= hhdm_limit) {
            uint64_t ga_va = arch::HHDM_OFFSET + guard_after_phys;
            VMM::map_page(ga_va, guard_after_phys, false);
            VMM::unmap_page(ga_va);
        }
    }
#endif

    // ---- Resource Counters + page-table pool snapshot ----
    // Captured AFTER the guard-page map/unmap block above.  The guard block
    // splits a PD_HIGHER huge entry (allocating a pool PT page) when the
    // snapshot buffer tail crosses a 2 MiB boundary — capturing the counters
    // and pool bitmap BEFORE that block would (a) attribute the guard PT page
    // as a +1 leak to the first test, and (b) leave PD_HIGHER dangling to a
    // pool page the restore marks free (the pml4_clone CR3-corruption cascade,
    // BUGS.md).  Capturing after makes the guard PT part of the baseline AND
    // of the pool snapshot, so the restore keeps it allocated.
    {
        ResourceTracker::instance().capture(
            *reinterpret_cast<ResourceCounters *>(g_snapshot +
                                                  off_rsrc_counts()));
        auto *pool = reinterpret_cast<PtPoolSnapshot *>(
            g_snapshot + off_pt_pool(user_page_count, task_count));
        // Issue #197: zero the post-snapshot pool overlay BEFORE
        // capturing (no pool alloc may intervene on this path).
        PMM::post_snapshot_overlay_clear();
        PMM::capture_pool_snapshot(*pool);
    }

    Scheduler::quiesce_exit();
    return true;
}

// ---------------------------------------------------------------------------
// Per-tick / per-context-switch snapshot-canary watchdog (DEBUG only)
// ---------------------------------------------------------------------------
// The snapshot buffer's canaries normally guard against corruption detected at
// the NEXT snapshot_restore (test boundary).  A stray write that overwrites the
// canary region is only seen much later, hiding the exact tick/test in which it
// happened.  This function is polled by on_tick() and the context-switch
// epilogue (under CONFIG_DEBUG) to flag corruption within one tick of occurring.
// It only reads memory; it never mutates snapshot state.

bool snapshot_canary_corrupted() {
    if (!g_snapshot)
        return false;
    uint64_t cb = *reinterpret_cast<uint64_t *>(
        g_snapshot + off_canary_before());
    uint64_t nu = *reinterpret_cast<uint64_t *>(
        g_snapshot + off_user_page_count());
    uint64_t nu_copy = *reinterpret_cast<uint64_t *>(
        g_snapshot + off_user_page_count_copy());
    uint64_t ca = *reinterpret_cast<uint64_t *>(
        g_snapshot + off_canary_after());
    return (cb != CANARY_BEFORE || ca != CANARY_AFTER || nu != nu_copy);
}

bool snapshot_restore(const char *test_name) {
    if (!g_snapshot)
        return true;
    bool rsrc_ok = true;
    arch::IrqGuard guard;
#if defined(CONFIG_DEBUG)
    // Invariant (SIL3 audit F-5): snapshot_restore must run with IF=0 so no
    // maskable interrupt can re-arm a deferred switch mid-restore.  The
    // IrqGuard above guarantees it; this is a detection net for a nested
    // guard that silently re-enabled IRQs.  Log-only (no `return`) — a
    // mid-restore abort would leave the kernel half-restored.
    if (arch::interrupts_enabled()) {
        Logger::raw_write("[IRQ-INV] snapshot_restore running with IF=1 at \"");
        Logger::raw_write(test_name ? test_name : "?");
        Logger::raw_write("\"\n");
    }
    // Issue #578: the park-test seam must never cross a test boundary. An
    // armed flag here means a ParkSeamScope leaked past run_one (its dtor
    // disarms + the scope asserts post-conditions). Log-only, same shape
    // as the IF=0 invariant above — restore rewinds the flag storage
    // regardless, so this is detection, not enforcement.
    if (kernel::gs::get_park_test_ctx()) {
        Logger::raw_write("[IRQ-INV] snapshot_restore with park seam armed at \"");
        Logger::raw_write(test_name ? test_name : "?");
        Logger::raw_write("\"\n");
    }
    // Issue #556: same boundary rule for the direct-switch seam.
    if (kernel::gs::get_direct_test_ctx()) {
        Logger::raw_write("[IRQ-INV] snapshot_restore with direct-switch seam armed at \"");
        Logger::raw_write(test_name ? test_name : "?");
        Logger::raw_write("\"\n");
    }
#endif

    // Check canaries around nu field — corruption means a stray write
    // to the snapshot buffer occurred during the previous test.
    if (g_snapshot) {
        uint64_t cb = *reinterpret_cast<uint64_t *>(g_snapshot + off_canary_before());
        uint64_t nu1 = *reinterpret_cast<uint64_t *>(g_snapshot + off_user_page_count());
        uint64_t nu2 = *reinterpret_cast<uint64_t *>(g_snapshot + off_user_page_count_copy());
        uint64_t ca = *reinterpret_cast<uint64_t *>(g_snapshot + off_canary_after());
        bool nu_mismatch = (nu1 != nu2);
        if (cb != CANARY_BEFORE || ca != CANARY_AFTER || nu_mismatch) {
            Logger::raw_write("[CANARY] corruption detected in test \"");
            Logger::raw_write(test_name ? test_name : "?");
            Logger::raw_write("\"\n");
            if (cb != CANARY_BEFORE) {
                Logger::raw_write("  canary_before: expected 0x");
                Logger::print_hex(CANARY_BEFORE);
                Logger::raw_write(" actual 0x");
                Logger::print_hex(cb);
                Logger::raw_write("\n");
            }
            if (nu_mismatch) {
                Logger::raw_write("  nu[0]=0x");
                Logger::print_hex(nu1);
                Logger::raw_write(" nu[1]=0x");
                Logger::print_hex(nu2);
                Logger::raw_write(" MISMATCH\n");
            }
            if (ca != CANARY_AFTER) {
                Logger::raw_write("  canary_after: expected 0x");
                Logger::print_hex(CANARY_AFTER);
                Logger::raw_write(" actual 0x");
                Logger::print_hex(ca);
                Logger::raw_write("\n");
            }
            // Dump surrounding memory
            for (int di = -4; di <= 4; ++di) {
                uint64_t *dp = reinterpret_cast<uint64_t *>(
                    g_snapshot + off_canary_before() + di * 8);
                Logger::raw_write("  offset ");
                Logger::print_dec(off_canary_before() + di * 8);
                Logger::raw_write(" = 0x");
                Logger::print_hex(*dp);
                if (di == 0) Logger::raw_write(" <-- canary_before");
                if (di == 1) Logger::raw_write(" <-- nu[0]");
                if (di == 2) Logger::raw_write(" <-- nu[1]");
                if (di == 3) Logger::raw_write(" <-- canary_after");
                Logger::raw_write("\n");
            }
        }
    }

    // INV-SMP-RESTORE-1: the adjacency of these two calls IS the invariant.
    // quiesce_enter() is the first scheduler-touching statement (flag +
    // cancel-all); the freeze must sample after the cancel-all and before any
    // other scheduler call.  cancel_pending_switch_cpu() never touches
    // cpu_ctx(c).current, so the sampled values are unchanged but are now
    // taken inside the enforced window.
    Scheduler::quiesce_enter();
    freeze_remote_currents();
    // Issue #704 (M5.3): roll back the previous cycle's exemptions BEFORE the
    // zombie drain below - the drain rotates past pinned corpses forever.
    unpin_stale_exemptions();

    // Clear any pending context-switch state
    __atomic_store_n(&::kernel::Scheduler::SwSlots::load_rsp_from(), (uint64_t)0, __ATOMIC_RELEASE);
    __atomic_store_n(&::kernel::Scheduler::SwSlots::load_cr3_from(), (uint64_t)0, __ATOMIC_RELEASE);
    __atomic_store_n(&::kernel::Scheduler::SwSlots::next_task_id(), UINT64_MAX, __ATOMIC_RELEASE);
    __atomic_store_n(&::kernel::Scheduler::SwSlots::save_rsp_to(), (uint64_t *)nullptr,
                     __ATOMIC_RELEASE);

    // Drain zombie list before ResourceTracker check and MemPool restore.
    // Zombies from termininate()->release_zombie() during the test are freed
    // here so ResourceTracker does not see leaked resources.
    Scheduler::drain_zombie_list();
    // Issue #151: FPU ownership is per-CPU — clear every slot so no owner
    // leaks across tests (single-core archs: the plain global).
#if defined(CONFIG_ARCH_X86_64)
    for (uint64_t cpu = 0; cpu < CONFIG_MAX_CPUS; ++cpu)
        __atomic_store_n(&arch::per_cpu[cpu].fpu_owner,
                         (TaskControlBlock *)nullptr, __ATOMIC_RELEASE);
#else
    __atomic_store_n(&fpu_owner, (TaskControlBlock *)nullptr,
                     __ATOMIC_RELEASE);
#endif
    __atomic_store_n(&fpu_nm_depth_max, 0, __ATOMIC_RELEASE);
    if (auto *tctx = Scheduler::get_test_context())
        tctx->dummy_save_rsp = 0;

    uint64_t corr = __atomic_exchange_n(&scheduler_corruption_count,
                                        (uint64_t)0, __ATOMIC_ACQ_REL);
    // Issue #61: balancer migration counters are per-CPU runtime state —
    // reset for test isolation (same pattern as corruption_count above).
    Scheduler::reset_migration_counts();
    Scheduler::lockpark_reset_for_test();
    // Issue #155: drain PID 1's reaper notify value so a poke from a
    // previous test never spuriously satisfies a later try_wait.  The
    // waiter itself is never parked in-suite (the harness never sleeps
    // in Notify::wait), so no waiter reset is needed.
    if (auto *reaper = Scheduler::find_task(1)) {
        uint64_t stale_wake = 0;
        while (reaper->notify.try_wait(&stale_wake)) {
        }
    }
#if defined(CONFIG_ARCH_X86_64) && CONFIG_PCID
    // Issue #156 D2: restore hardware PCID truth in case a forced-logic
    // test aborted mid-scope (normal exits reset explicitly).
    arch::pcid_test_reset();
#endif
    TlbShootdown::reset();
    // Reset the event-timer wheel (issue #17) so a test that armed timers
    // can never leak a live entry or a reusable handle into the next cycle.
    kernel::time::TimerWheel::snapshot_reset();
    // Reset the VMM table-alloc fault injector (issue #361) so an armed
    // injector can never leak into the next cycle (single-shot fire and
    // RAII-guard teardown already disarm; this is the abort backstop).
    // Unconditional call — release def is a no-op.
    VMM::test_table_alloc_fail_snapshot_reset();
#if CONFIG_DEBUG
    // Reset the first-chance halt seam (issue #308) so an armed seam can
    // never leak into the next cycle.
    kernel::debug::test_reset_crash_halt();
#endif
    // Reset the POSIX timer/timerfd registries + clock anchor (issue #76)
    // so timer slots, waiter registrations, and the REALTIME latch never
    // leak across snapshot cycles (wheel reset above already disarmed all
    // wheel entries; this rewinds the registry side fail-closed).
    kernel::time::PosixTime::snapshot_reset();
#if CONFIG_TIMER_SRV
    // Issue #194 (INV-T6): epoch bump + tombstone clear so a pre-restore
    // timer-srv slot/token can never fire into the restored suite. The
    // hook lives here (QE-owned call site); the server side is
    // timer_srv::snapshot_reset().
    kernel::time::timer_srv::snapshot_reset();
#endif
    // Reset the gcov instrument mask/capture/status (issue #717): a test that
    // fails while a capture is armed must never leave the stale buffer
    // pointer armed for the next dump (S1 in the #717 plan).
    kernel::GcovHandler::instance().snapshot_reset();
    // #190 M13: rewind the SchedContext sidecar (bindings, donation chains,
    // birth metadata, counters) so no carved-object or chain state leaks.
    sched_context_snapshot_reset();
    if (corr > 0) {
        Logger::raw_write("[SCHED] corruption_count=");
        Logger::print_dec(corr);
        Logger::raw_write(" during test \"");
        Logger::raw_write(test_name ? test_name : "?");
        Logger::raw_write("\"\n");
        kernel::test::Registry::record_failure(__FILE__, __LINE__,
                                               "scheduler corruption detected");
    }

    {
        ResourceCounters baseline;
        __builtin_memcpy(&baseline, g_snapshot + off_rsrc_counts(),
                         sizeof(baseline));
        // #775: these registries are intentionally reset_for_test() during
        // restore, so their tracked counts can legitimately fall below the
        // snapshot baseline. Align only those fields to the live count before
        // the strict zero-delta check so intentional resets are not reported
        // as under-release leaks.
        ResourceCounters live{};
        ResourceTracker::instance().capture(live);
        baseline.death_watches = live.death_watches;
        baseline.pager_registrations = live.pager_registrations;
        baseline.posix_timers = live.posix_timers;
        baseline.posix_timerfds = live.posix_timerfds;
        bool ok = ResourceTracker::instance().check(
            baseline, test_name ? test_name : "snapshot");
        // Reset tracker counters to match the PMM/MemPool state about
        // to be restored, so the next test's delta is accurate (#1689).
        ResourceTracker::instance().restore(baseline);
        rsrc_ok = ok;
    }

    // ---- HHDM PD restore (before PMM restore) ----
    // Only runs when a test actually modified HHDM page tables.
    // x86_64: PD[1..511] are restored (PD[0] maps the PD page itself).
    // aarch64 (issue #524): per-slot rewind of L1{0,1,256} child L2s
    // (see the save side for the buffer layout). A live L2 entry that
    // went block/absent→table is freed (split page reclaim, mirroring
    // the x86 predicate) before the saved L2 is copied back; slots
    // whose live L1 descriptor no longer matches the saved one are
    // genuine corruption — logged and skipped, never memcpy'd blind.
    // Issue #60: atomic take (not check-then-clear) — a set landing
    // after the exchange stays set, so the next restore over-restores
    // (safe) instead of skipping (stale mappings leak).
    // Issue #152: x86 shape is pml4[256]/pdpt[0]/0x5000.  On riscv64
    // these decodes misread Sv39 tables, so this block is arch-gated
    // and Sv39 has its own restore below.
#if defined(CONFIG_ARCH_X86_64)
    if (VMM::take_hhdm_modified()) {
        uint64_t pml4_phys = VMM::get_kernel_pml4();
        if (pml4_phys) {
            auto *nu_p = reinterpret_cast<uint64_t *>(
                g_snapshot + off_user_page_count());
            uint64_t nu = *nu_p;
            // Read nk from kstack header (stable)
            uint64_t nk = *reinterpret_cast<uint64_t *>(
                g_snapshot + off_kstack_header(nu));
            auto *saved_pd = reinterpret_cast<const uint64_t *>(
                g_snapshot + off_hhdm_pd(nu, nk));
            auto *pml4 = reinterpret_cast<uint64_t *>(
                arch::HHDM_OFFSET + (pml4_phys & ~0xFFFULL));
            if ((pml4[256] & 1)) {
                auto *pdpt = reinterpret_cast<uint64_t *>(
                    arch::HHDM_OFFSET + (pml4[256] & ~0xFFFULL));
                if ((pdpt[0] & 1)) {
                    uint64_t pd_phys = pdpt[0] & ~0xFFFULL;
                    // Sanity check: PDPT[0] must point to the boot PD page
                    // (physical 0x5000).  Any other address means the PDPT
                    // was corrupted — skip the restore to prevent memcpy
                    // from writing to kernel data or snapshot buffer.
                    if (pd_phys == 0x5000ULL) {
                        auto *pd = reinterpret_cast<uint64_t *>(
                            arch::HHDM_OFFSET + pd_phys);
                        for (size_t i = 1; i < 512; ++i) {
                            uint64_t s = saved_pd[i];
                            uint64_t c = pd[i];
                            if ((s & (1ULL << 7)) && (c & 1ULL) && !(c & (1ULL << 7)))
                                PMM::free_page(c & ~0xFFFULL);
                        }
                        __builtin_memcpy(pd + 1, saved_pd + 1,
                                         (512 - 1) * sizeof(uint64_t));
                        arch::write_cr3(pml4_phys);
                    } else {
                        Logger::raw_write("[PD-RESTORE] CORRUPTED pdpt[0]=");
                        Logger::print_hex(pdpt[0]);
                        Logger::raw_write(" phys=");
                        Logger::print_hex(pd_phys);
                        Logger::raw_write(" in test=\"");
                        Logger::raw_write(test_name ? test_name : "?");
                        Logger::raw_write("\"\n");
                    }
                }
            }
        }
    }
#endif
#if defined(CONFIG_ARCH_AARCH64)
    // Issue #524: aarch64 HHDM L2 rewind. Saved layout (see the save
    // side) is [L1 copy][L2 slot0][L2 slot1][L2 slot256]. The L1 copy
    // is the stability check: a live slot that no longer decodes to
    // the saved child means genuine corruption (skip + log, same
    // fail-closed direction as the x86 0x5000 gate).
    if (VMM::take_hhdm_modified()) {
        constexpr uint64_t kSlots[] = {0, 1, 256};
        uint64_t pml4_phys = VMM::get_kernel_pml4();
        if (pml4_phys) {
            auto *nu_p = reinterpret_cast<uint64_t *>(
                g_snapshot + off_user_page_count());
            uint64_t nu = *nu_p;
            // Read nk from kstack header (stable)
            uint64_t nk = *reinterpret_cast<uint64_t *>(
                g_snapshot + off_kstack_header(nu));
            const uint8_t *saved_base = g_snapshot + off_hhdm_pd(nu, nk);
            auto *saved_l1 = reinterpret_cast<const uint64_t *>(saved_base);
            auto *l0 = reinterpret_cast<uint64_t *>(
                arch::HHDM_OFFSET + (pml4_phys & ~0xFFFULL));
            if ((l0[256] & 3ULL) == 3ULL) {
                auto *l1 = reinterpret_cast<uint64_t *>(
                    arch::HHDM_OFFSET + (l0[256] & ~0xFFFULL));
                for (size_t si = 0; si < 3; ++si) {
                    uint64_t saved_slot = saved_l1[kSlots[si]];
                    uint64_t live_slot = l1[kSlots[si]];
                    if (saved_slot != live_slot) {
                        Logger::raw_write("[PD-RESTORE] aarch64 L1 slot ");
                        Logger::print_dec(kSlots[si]);
                        Logger::raw_write(" mismatch in test=\"");
                        Logger::raw_write(test_name ? test_name : "?");
                        Logger::raw_write("\"\n");
                        continue;
                    }
                    if ((saved_slot & 3ULL) != 3ULL)
                        continue;
                    auto *saved_l2 =
                        reinterpret_cast<const uint64_t *>(saved_base +
                            (1 + si) * 512 * sizeof(uint64_t));
                    auto *l2 = reinterpret_cast<uint64_t *>(
                        arch::HHDM_OFFSET + (live_slot & ~0xFFFULL));
                    for (size_t i = 0; i < 512; ++i) {
                        uint64_t s = saved_l2[i];
                        uint64_t c = l2[i];
                        // Saved block/absent, live table: free the split
                        // page the test allocated (mirrors the x86
                        // saved-huge/live-split reclaim above).
                        if ((s == 0 || (s & 3ULL) == 1ULL) &&
                            (c & 3ULL) == 3ULL)
                            PMM::free_page(c & 0xFFFFFFFFF000ULL);
                    }
                    __builtin_memcpy(l2, saved_l2,
                                     512 * sizeof(uint64_t));
                }
                arch::ArchPageTable::tlb_flush_all();
                arch::isb();
            } else {
                Logger::raw_write("[PD-RESTORE] CORRUPTED l0[256]=");
                Logger::print_hex(l0[256]);
                Logger::raw_write(" in test=\"");
                Logger::raw_write(test_name ? test_name : "?");
                Logger::raw_write("\"\n");
            }
        }
    }
#endif

    // ---- Identity PD restore (before PMM restore) ----
    // Undo huge-page splits in the LOW identity map (PML4[0]→PDPT[0]→PD,
    // PD_IDENTITY phys 0x3000).  Gated on the atomic take: low-VA
    // map_page/unmap_page (pml4_idx < PML4_USER_COUNT) never sets
    // hhdm_modified_, so the HHDM-PD gate above cannot cover these splits.
    // Split PT pages are reclaimed by the page-table pool restore that runs
    // later (off_pt_pool), so this block only restores the PD entries.
    // (Issue #60: same take-instead-of-check-then-clear as above.)
    // Issue #152: same 4-level gate as the HHDM block above.
#if defined(CONFIG_ARCH_X86_64) || defined(CONFIG_ARCH_AARCH64)
    if (VMM::take_identity_modified()) {
        uint64_t pml4_phys = VMM::get_kernel_pml4();
        if (pml4_phys) {
            uint64_t nu_ident = *reinterpret_cast<uint64_t *>(
                g_snapshot + off_user_page_count());
            uint64_t nk_ident = *reinterpret_cast<uint64_t *>(
                g_snapshot + off_kstack_header(nu_ident));
            auto *saved_pd = reinterpret_cast<const uint64_t *>(
                g_snapshot + off_ident_pd(nu_ident, nk_ident));
            auto *pml4 = reinterpret_cast<uint64_t *>(
                arch::HHDM_OFFSET + (pml4_phys & ~0xFFFULL));
            if (pml4[0] & 1) {
                auto *pdpt = reinterpret_cast<uint64_t *>(
                    arch::HHDM_OFFSET + (pml4[0] & ~0xFFFULL));
                if (pdpt[0] & 1) {
                    uint64_t pd_phys = pdpt[0] & ~0xFFFULL;
                    // Sanity check: PDPT[0] must point to the boot identity
                    // PD (phys 0x3000).  Any other address means corruption —
                    // skip the restore rather than write to kernel data.
                    if (pd_phys == 0x3000ULL) {
                        auto *pd = reinterpret_cast<uint64_t *>(
                            arch::HHDM_OFFSET + pd_phys);
                        // Saved not a table (huge block or absent) but live
                        // is a table: a test split this entry after the
                        // snapshot and the memcpy below drops the only
                        // reference to the split PT.  Free it FIRST (this
                        // also clears its post-snapshot pool overlay bit,
                        // see PMM::free_page) - otherwise the PMM restore
                        // re-marks it allocated and ResourceTracker reports
                        // a permanent PMM +1 leak (#731).
                        for (size_t i = 0; i < 512; ++i) {
                            uint64_t s = saved_pd[i];
                            uint64_t c = pd[i];
#if defined(CONFIG_ARCH_X86_64)
                            bool saved_table = (s & 1ULL) && !(s & (1ULL << 7));
                            bool live_table = (c & 1ULL) && !(c & (1ULL << 7));
#else
                            bool saved_table = (s & 3ULL) == 3ULL;
                            bool live_table = (c & 3ULL) == 3ULL;
#endif
                            if (!saved_table && live_table)
                                PMM::free_page(c & ~0xFFFULL);
                        }
                        __builtin_memcpy(pd, saved_pd,
                                         512 * sizeof(uint64_t));
                    }
                }
            }
        }
    }
#endif // CONFIG_ARCH_X86_64 || CONFIG_ARCH_AARCH64 (4-level PD restores)
#if defined(CONFIG_ARCH_RISCV64)
    // ---- Sv39 HHDM L1 restore (before PMM restore, issue #152) ----
    // Undoes 2MB-block splits in the HHDM RAM window (L0[258]→L1, saved
    // whole at snapshot).  Gated on the atomic take (same take-instead-
    // of-check-then-clear as the x86 blocks: over-restore is safe).
    // Entries that went block-leaf→table get their split L2 freed first
    // (mirrors the x86 split-PT reclaim; the PMM bitmap restore below
    // then stays consistent), then the saved L1 is copied back whole
    // and the TLB flushed (Sv39 has no CR3-reload flush here).
    // NOTE: run_one captures the after-test resource counters BEFORE
    // this restore runs, so tests that leave an HHDM split in place
    // must reclaim the split table in-test (see riscv64_hhdm_split_
    // restored) — this block is the last-line defense for state, not
    // for per-test accounting.
    if (VMM::take_hhdm_modified()) {
        constexpr size_t kHhdmL0 = kRiscvHhdmL0;
        uint64_t pml4_phys = VMM::get_kernel_pml4();
        if (pml4_phys) {
            uint64_t nu = *reinterpret_cast<uint64_t *>(
                g_snapshot + off_user_page_count());
            uint64_t nk = *reinterpret_cast<uint64_t *>(
                g_snapshot + off_kstack_header(nu));
            auto *saved_l1 = reinterpret_cast<const uint64_t *>(
                g_snapshot + off_hhdm_pd(nu, nk));
            auto *l0 = reinterpret_cast<uint64_t *>(
                arch::HHDM_OFFSET + (pml4_phys & ~0xFFFULL));
            uint64_t e = l0[kHhdmL0];
            // Sanity: L0 slot must be a present table (V=1, no R|W|X).
            // Anything else means corruption — skip rather than write
            // to kernel data (mirrors the x86 0x5000/0x3000 checks).
            if ((e & 1ULL) && (e & 0xEU) == 0) {
                uint64_t l1_phys = ((e >> 10) << 12) & 0xFFFFFFFFFFF000ULL;
                auto *l1 = reinterpret_cast<uint64_t *>(arch::HHDM_OFFSET +
                                                        l1_phys);
                for (size_t i = 0; i < 512; ++i) {
                    uint64_t s = saved_l1[i];
                    uint64_t c = l1[i];
                    bool saved_leaf = (s & 1ULL) && (s & 0xEU);
                    bool live_table = (c & 1ULL) && (c & 0xEU) == 0;
                    if (saved_leaf && live_table)
                        PMM::free_page((((c >> 10) << 12) &
                                        0xFFFFFFFFFFF000ULL));
                }
                __builtin_memcpy(l1, saved_l1, 512 * sizeof(uint64_t));
                arch::ArchPageTable::tlb_flush_all();
            } else {
                Logger::raw_write("[L1-RESTORE] CORRUPTED l0=");
                Logger::print_hex(e);
                Logger::raw_write(" in test=\"");
                Logger::raw_write(test_name ? test_name : "?");
                Logger::raw_write("\"\n");
            }
        }
    }
#endif // CONFIG_ARCH_RISCV64 (Sv39 HHDM L1 restore)    // ---- Pin-holding capability registries (issue #320) ----
    // These registries hold acquire() pins on KernelObject capabilities whose
    // ref_count_ lives INSIDE the MemPool block.  Release the pins HERE, BEFORE
    // the PMM/MemPool restore below byte-rewinds block data: releasing a pin
    // AFTER the rewind drops the still-live pin (L) onto the baseline value
    // (B=1) -> 0 and fires dispose() on a cap whose CSpace slot (restored from
    // B) still points at it — the #320 free-list/0xDD-poison signature
    // (cap::lookup finds the slot occupied/gen-matched, then acquire() fails).
    // Live-first order: L -> L-1 here, then the restore re-applies B.
    // Arch-neutral: these registries are arch-neutral (MmioUserMap/FrameUserMap
    // were previously reset inside the x86-only block below only by grouping;
    // PagerRegistry likewise).  Each snapshot_reset() releases its pins OUTSIDE
    // its own lock, so a dispose -> invalidate_cap re-entry is safe.
    cap::FrameUserMap::snapshot_reset();
    cap::MmioUserMap::snapshot_reset();
    kernel::ipc::PagerRegistry::snapshot_reset();
    // F2 (#555): the derivation table holds value-only edges keyed by CNode
    // serial. The rewind below restores slots/MemPool from baseline, so any
    // edge recorded after the snapshot would name a recycled slot or a stale
    // live edge — clear them HERE, before the rewind (same live-first order
    // as the pin registries above).
    cap::derivation_snapshot_reset();
    // F5 (#558): the VSpace link registry holds phys-only slots (no pins,
    // INV-VS-8). Fixture pages belong to the snapshot and are rewound by it;
    // drop the slots HERE so a recycled page is never mistaken for a live
    // link after the rewind.
    cap::VSpaceMap::snapshot_reset();
    // F11 (#564 Stage C): the carve-binding registry pins every cap keeping
    // a carved child alive (TCB/VSpace/frames/tables, INV-CARVE-4), and the
    // foreign-frame registry pins one FrameCap per (vspace, va) mapping.
    // Both hold phys-keyed slots outside the snapshot, so drop them HERE,
    // before the MemPool rewind below (same live-first order as #320).
    cap::CarveBinding::snapshot_reset();
    cap::ForeignFrameMap::snapshot_reset();
    // F11 (#564 Stage A): the proc-mgr hold table (INV-PROC-4/8) is a
    // static (pid, gen) index outside the snapshot.  Holder CNodes are
    // MemPool objects rewound below, so drop the index HERE with the
    // other registries (contract: wrappers already gone at rewind).
    kernel::proc::proc_tcb_caps::snapshot_reset();
    // #811 B1: drain the Q-4=B v2 gift ring, release strong refs and clear
    // claim cells before the MemPool refcount rewind (same pin-release
    // ordering as the cap registries above).
    kernel::mem_mgr_return::snapshot_reset();
    // Issue #640: the R-MEM supervisor slot is a stored claim outside
    // the snapshot; the M5 boot supervisor registers once, so an un-reset
    // slot fail-closes every later register_supervisor() while the
    // occupant stays live. Arch-neutral (mem_handover runs on all three
    // arches).

    kernel::mem_pressure::supervisor_snapshot_reset();

    // ---- Post-snapshot daemon replacement reconcile (issue #515) ----
    // A daemon restarted inside the test is a task that did not exist at
    // snapshot time.  The daemon table still names it at this point (it is
    // restored to the snapshot values further below), so every pool/frame
    // rewind from here on would free its memory underneath it: the next
    // RPC then has no server and the tracker reports its resources as
    // leaked.  Kill and drain it NOW, while its TCB is still valid; the
    // table restore below puts back the snapshot-era pid and the proxy
    // cells are re-synced from it.
    {
        const auto *snap_entries =
            reinterpret_cast<const daemon::DaemonEntry *>(g_snapshot +
                                                          off_daemon_entries());
        const uint64_t snap_num =
            *reinterpret_cast<uint64_t *>(g_snapshot + off_daemon_num());
        uint64_t replaced = 0;
        arch::IrqGuard guard;
        for (uint64_t i = 0; i < daemon::MAX_DAEMONS; ++i) {
            const uint64_t pid = daemon::get_entry(i).pid;
            if (pid == 0) {
                continue;
            }
            bool in_snapshot = false;
            for (uint64_t j = 0; j < snap_num; ++j) {
                if (snap_entries[j].pid == pid) {
                    in_snapshot = true;
                    break;
                }
            }
            if (in_snapshot) {
                continue;
            }
            auto *task = Scheduler::find_task(pid);
            if (task == nullptr ||
                task->magic != TaskControlBlock::TCB_MAGIC) {
                continue;
            }
            Logger::info("[SNAP:DAEMON] killing post-snapshot daemon pid=%u",
                         static_cast<unsigned>(pid));
            Scheduler::terminate(*task, 0);
            ++replaced;
        }
        if (replaced != 0) {
            Scheduler::drain_zombie_list();
        }
    }

    // Issue #705: capture user-page ownership after the drain (it frees) and
    // before the PMM rewind below (the owner bitmap is restored there).
    sample_user_page_skips();

    // ---- PMM ----
    {
        __builtin_memcpy(PMM::bitmap_ptr(), g_snapshot + off_pmm_bitmap(),
                         PMM::bitmap_bytes());
        __builtin_memcpy(PMM::owner_bitmap_ptr(), g_snapshot + off_pmm_owner(),
                         PMM::bitmap_bytes());
        PMM::free_pages_ref() =
            *reinterpret_cast<uint64_t *>(g_snapshot + off_pmm_free());
    }

    // ---- Page-table pool restore (overlays main bitmap) ----
    {
        uint64_t nu = *reinterpret_cast<uint64_t *>(
            g_snapshot + off_user_page_count());
        // Check canaries — if corrupted, nu was overwritten and everything
        // downstream is garbage.  Use safe defaults to continue.
        uint64_t cb = *reinterpret_cast<uint64_t *>(
            g_snapshot + off_canary_before());
        uint64_t nu_copy = *reinterpret_cast<uint64_t *>(
            g_snapshot + off_user_page_count_copy());
        uint64_t ca = *reinterpret_cast<uint64_t *>(
            g_snapshot + off_canary_after());
        bool pool_corrupt = (cb != CANARY_BEFORE || ca != CANARY_AFTER ||
                             nu != nu_copy);
        if (pool_corrupt) {
            Logger::raw_write("[CANARY-POOL] nu corrupted at test \"");
            Logger::raw_write(test_name ? test_name : "?");
            Logger::raw_write("\" nu[0]=");
            Logger::print_dec(nu);
            Logger::raw_write(" nu[1]=");
            Logger::print_dec(nu_copy);
            Logger::raw_write(" canary_before=0x");
            Logger::print_hex(cb);
            Logger::raw_write(" canary_after=0x");
            Logger::print_hex(ca);
            Logger::raw_write("\n");
            // Rich dump: the first 4 KB of the corrupted canary region is
            // kernel machine code (55 48 89 E5 = push rbp; mov rbp,rsp; the
            // 0F 1F multi-byte NOP padding follows).  Dump 64 qwords so the
            // offending instruction bytes can be matched to a .text symbol
            // via nm/addr2line.  Also dump the live task list so the test's
            // running task is attributable.
            Logger::raw_write("[CANARY-DUMP] first 64 qwords of corrupt region "
                              "(offset ");
            Logger::print_dec(off_canary_before());
            Logger::raw_write("):\n");
            const uint64_t *rq = reinterpret_cast<const uint64_t *>(
                g_snapshot + off_canary_before());
            for (size_t d = 0; d < 64; ++d) {
                Logger::raw_write("  [");
                Logger::print_dec(d);
                Logger::raw_write("] 0x");
                Logger::print_hex(rq[d]);
                Logger::raw_write("\n");
            }
            // Live task list: which tasks are registered at detection time.
            Logger::raw_write("[CANARY-DUMP] live tasks:\n");
            uint64_t tcnt = Scheduler::task_count();
            for (uint64_t ti = 0; ti < tcnt; ++ti) {
                auto *tt = Scheduler::task_at(ti);
                if (!tt)
                    continue;
                Logger::raw_write("  id=");
                Logger::print_dec(tt->id);
                Logger::raw_write(" prio=");
                Logger::print_dec(tt->priority);
                Logger::raw_write(" st=");
                Logger::print_dec(static_cast<uint64_t>(tt->state));
                Logger::raw_write(" kstack=0x");
                Logger::print_hex(reinterpret_cast<uint64_t>(tt->kernel_stack));
                Logger::raw_write("\n");
            }
            // PTE discriminator: walk the live page tables for the canary VA
            // and compare the frame against the expected buffer frame.
            Logger::raw_write("[CANARY-DUMP] expected buf frame=0x");
            Logger::print_hex(g_snapshot_buf_frame);
            Logger::raw_write(" canary_page_off=0x");
            Logger::print_hex(off_canary_before() & ~(arch::PAGE_SIZE - 1));
            Logger::raw_write("\n");
            dump_pte_walk(reinterpret_cast<uint64_t>(
                              g_snapshot + off_canary_before()));
            // Overwrite the corrupted nu with 0 so all subsequent reads
            // (PML4 restore, etc.) use a safe value instead of garbage.
            nu = 0;
            *reinterpret_cast<uint64_t *>(
                g_snapshot + off_user_page_count()) = 0;
            *reinterpret_cast<uint64_t *>(
                g_snapshot + off_user_page_count_copy()) = 0;
        }
        if (!pool_corrupt) {
            uint64_t nk = *reinterpret_cast<uint64_t *>(
                g_snapshot + off_kstack_header(nu));
            auto *pool = reinterpret_cast<const PtPoolSnapshot *>(
                g_snapshot + off_pt_pool(nu, nk));
            PMM::restore_pool_snapshot(*pool);
            // Issue #197: re-apply post-snapshot pool allocations (pages
            // allocated mid-class would otherwise rewind-untracked while
            // live page tables still reference them).  Runs BEFORE the
            // freelist rebuild below so freelists stay consistent.
            PMM::post_snapshot_overlay_apply();
        }
    }

    // ---- Issue #704 (L3/L4): keep a quarantined task's frames and tables ----
    // ONE disposition: an apply failure is fatal.  There is no record_failure
    // and no log-and-continue - a partially quarantined task would keep
    // running with recyclable frames/page tables, the exact S1 this exists to
    // prevent.  It cannot fire: freeze-time validation + constinit bounds + the
    // structural cap (PML4 + <=1 L1 + <=512 L2 = 514 = kMaxPrivateTableFrames,
    // derived at the call site and ENSUREd in the applier) make it
    // impossible-by-design, i.e. this is an ENSURE, not a policy choice.
    // No pmm_lock_ is held here: each call takes it exactly once (sequential
    // take/release, no nesting with the VMM walk).
    for (uint64_t i = 0; i < g_exempt_count; ++i) {
        const ExemptEntry &entry = g_exempt[i];
        if (PMM::quarantine_frames(entry.stack_phys, entry.stack_pages) !=
            errors::PMM_ERR_OK)
            frozen_contract_violation(entry.t, entry.cpu,
                                      "quarantine apply failed layer=L3");
        const size_t tables =
            VMM::quarantine_private_tables(entry.pml4);
        if (tables != entry.table_frames)
            frozen_contract_violation(entry.t, entry.cpu,
                                      "quarantine apply failed layer=L4");
    }
    // ---- Rebuild PMM free list from restored bitmap ----
    // The PMM bitmap and pool bitmap were restored above, but free_head_
    // and pool_free_head_ are still in their post-test state (pointing to
    // freelist entries that may now reference allocated pages).  Rebuild
    // both freelists from the restored bitmaps to prevent double-alloc.
    PMM::rebuild_free_list();

    // ---- Kernel-stack window restore (v0.4.0 MP-6.3) ----
    // Rewind the kstack-window PT contents and slot bookkeeping so test-time
    // kslot map/unmap + slot allocations do not leak PTEs or slots across
    // test boundaries.  kslot_snapshot_restore also invlpg's the window VAs.
    {
        uint64_t nk = *reinterpret_cast<uint64_t *>(
            g_snapshot + off_kstack_header(
                *reinterpret_cast<uint64_t *>(g_snapshot +
                                              off_user_page_count())));
        kernel::kslot_snapshot_restore(
            g_snapshot + off_kslot_snapshot(
                *reinterpret_cast<uint64_t *>(g_snapshot +
                                              off_user_page_count()),
                nk));
    }
    // Issue #704 (L2, expected-dead insurance): re-keep a quarantined task's
    // kstack slot after the restore above rewound the window PTEs, the bump
    // pointer and the free list.  No-op for the admittable class (HHDM
    // fallback: slot_va == 0).
    for (uint64_t i = 0; i < g_exempt_count; ++i) {
        const ExemptEntry &entry = g_exempt[i];
        if (entry.slot_va == 0)
            continue;
        if (!kernel::kslot_quarantine(entry.slot_va, entry.slot_size,
                                      entry.stack_phys, entry.stack_pages))
            frozen_contract_violation(entry.t, entry.cpu,
                                      "kslot quarantine failed");
    }

    // ---- Restore kernel PML4 user entries ----
    // Restore PML4[0..255] from the snapshot so user-space mappings
    // set up by the ELF loader survive across test cycles.  The
    // is_allocated guard in get_table() protects against any remaining
    // stale entries that were freed during the test.
    {
        uint64_t pml4_phys = VMM::get_kernel_pml4();
        if (pml4_phys) {
            auto *pml4 = reinterpret_cast<uint64_t *>(
                arch::HHDM_OFFSET + (pml4_phys & ~0xFFFULL));
            uint64_t nu = *reinterpret_cast<uint64_t *>(
                g_snapshot + off_user_page_count());
            __builtin_memcpy(pml4,
                             g_snapshot + off_kstack_header(nu) -
                                 PML4_USER_BYTES,
                             PML4_USER_BYTES);
        }
    }

    // ---- User page content ----
    {
        uint64_t saved_count =
            *reinterpret_cast<uint64_t *>(g_snapshot + off_user_page_count());
        size_t total_pages = PMM::total_memory() / arch::PAGE_SIZE;
        uint8_t *in = g_snapshot + off_user_page_data();
        for (uint64_t p = 0; p < saved_count; ++p) {
            uint64_t page_index = *reinterpret_cast<uint64_t *>(in);
            if (page_index < total_pages) {
                // Issue #705: never write a captured page back onto a frame
                // that a quarantined live-foreign task owns now (SMP-Q-1:
                // the boundary rewinds only resources of tasks in the
                // captured set).  The frame was freed after the snapshot and
                // legitimately reallocated - e.g. as the AP task's kernel
                // stack, where the copy overwrote the stack canary.
                // RESIDUAL (dev-owned): the captured page-table entry still
                // names this frame; it is not zapped here.
                const uint64_t dst_phys = page_index * arch::PAGE_SIZE;
                bool owned_by_quarantined = false;
                for (uint64_t qi = 0; qi < g_exempt_count; ++qi) {
                    const uint64_t stack_base = g_exempt[qi].stack_phys;
                    if (stack_base == 0)
                        continue;
                    const uint64_t stack_end =
                        stack_base +
                        g_exempt[qi].stack_pages * arch::PAGE_SIZE;
                    if (dst_phys >= stack_base && dst_phys < stack_end) {
                        owned_by_quarantined = true;
                        break;
                    }
                }
                if (owned_by_quarantined || user_page_skip(page_index)) {
                    static bool skip_logged = false;
                    if (!skip_logged) {
                        skip_logged = true;
                        Logger::raw_write(
                            "[SMP-RESTORE] user-page restore skipped a "
                            "frame taken over after the snapshot dst=");
                        Logger::print_hex(dst_phys);
                        Logger::raw_write("\n");
                    }
                } else {
                    __builtin_memcpy(
                        reinterpret_cast<void *>(page_index * arch::PAGE_SIZE +
                                                 arch::HHDM_OFFSET),
                        in + sizeof(uint64_t), arch::PAGE_SIZE);
                }
            }
            in += sizeof(uint64_t) + arch::PAGE_SIZE;
        }
    }

    // Issue #705 INV-705-3: no restored user entry may name a frame that
    // was taken over after the snapshot (the content copy above skipped it).
    // Every address space is swept: the kernel root plus each task's own
    // page table (a captured user page may belong to either).
    // TLB: the root reload flushes this CPU; an AP can only use these entries
    // after a context switch into a user task, which loads that task's root
    // (full flush) - the quiesced AP never runs user code in this window.
    {
        uint64_t visits = 0;
        uint64_t cleared = 0;
        const uint64_t root_phys = VMM::get_kernel_pml4();
        if (root_phys) {
            auto *root = reinterpret_cast<uint64_t *>(
                arch::HHDM_OFFSET + (root_phys & ~0xFFFULL));
            cleared += sweep_table(root, 0, visits);
        }
        for (uint64_t ti = 0; ti < Scheduler::task_count(); ++ti) {
            auto *t = Scheduler::task_at(ti);
            if (!t || t->magic != TaskControlBlock::TCB_MAGIC)
                continue;
            const uint64_t table = t->get_page_table();
            if (table == 0 || table == root_phys)
                continue;
            auto *tp = reinterpret_cast<uint64_t *>(
                arch::HHDM_OFFSET + (table & ~0xFFFULL));
            cleared += sweep_table(tp, 0, visits);
        }
        if (cleared != 0) {
            Logger::raw_write(
                "[SMP-RESTORE] user entries cleared (taken-over frames) n=");
            Logger::print_dec(cleared);
            Logger::raw_write("\n");
            if (root_phys)
                arch::write_cr3(root_phys);
        }
    }

    // ---- MemPool ----
    {
#if defined(CONFIG_DEBUG)
        // Tripwire (issue #704): a call site that forgot the skip list would
        // silently leave one layer unprotected.
        ENSURE(g_skip.count == g_exempt_count);
#endif
        MemPool::restore_pool_data(g_snapshot + off_mempool_data(), g_skip);
        auto *meta = reinterpret_cast<const MemPool::PoolMeta *>(
            g_snapshot + off_mempool_meta());
        for (size_t i = 0; i < MemPool::pool_count(); ++i)
            MemPool::restore_pool_meta(i, meta[i], g_skip);
#if defined(CONFIG_DEBUG)
        for (uint64_t i = 0; i < g_exempt_count; ++i) {
            ENSURE(MemPool::is_block_pinned(g_exempt[i].block));
            ENSURE(!MemPool::is_block_reclaimed(g_exempt[i].block));
        }
#endif
    }
    // #748: after the byte-exact MemPool rewind, any zombie still on the
    // list (spared by drain_zombie_list's live/pinned/wait-collect legs)
    // points into a block that is free again and can be reallocated by the
    // next test as a live TCB — a stale zombie pointer would then alias a
    // READY/BLOCKED task and fail INV-ZOMBIE.  The baseline zombie list is
    // empty by snapshot_create(), so reset it unconditionally here.
    Scheduler::reset_zombie_list();
    // #748: a deferred kill intent from the prior test (task, generation,
    // cause) survives the MemPool rewind; on the next tick its generation
    // re-check can match a recycled TCB block and release the new live task
    // into the zombie list.  Clear deferred kill intents at the boundary.
    Scheduler::reset_deferred_kills_for_test();

#if defined(CONFIG_DEBUG)
    // Issue #321 diagnostic: after the byte-exact MemPool restore, report any
    // baseline task whose inbox is non-empty — the resurrected in-flight
    // message that the daemon will re-receive this test.  Log-only.
    {
        uint64_t nonempty = 0;
        for (auto *t = Scheduler::all_tasks().first_ptr(); t;
             t = Scheduler::all_tasks().next_ptr(t)) {
            if (t->magic != TaskControlBlock::TCB_MAGIC)
                continue;
            if (t->msg_queue.count != 0) {
                ++nonempty;
                Logger::raw_write("[SNAP:IPC:RESTORE] inbox id=");
                Logger::print_dec(t->id);
                Logger::raw_write(" count=");
                Logger::print_dec(t->msg_queue.count);
                Logger::raw_write(" test=");
                Logger::raw_write(test_name ? test_name : "?");
                Logger::raw_write("\n");
            }
        }
        if (nonempty != 0) {
            Logger::raw_write("[SNAP:IPC:RESTORE] non-empty inboxes=");
            Logger::print_dec(nonempty);
            Logger::raw_write("\n");
        }
    }
#endif

    // ---- Scheduler ----
    // The quiesce window was opened at the top of this function
    // (INV-SMP-RESTORE-1: quiesce_enter() -> freeze_remote_currents()).
    // No outer global take (restore paths take it per-op where needed;
    // see rationale at snapshot_create).
    {
        auto *tasks = reinterpret_cast<TaskControlBlock *const *>(
            g_snapshot + off_sched_tasks());
        auto *idtable = reinterpret_cast<TaskControlBlock *const *>(
            g_snapshot + off_sched_idtable());
        auto *misc =
            reinterpret_cast<uint64_t *>(g_snapshot + off_sched_misc());
        bool preempt = *reinterpret_cast<bool *>(g_snapshot + off_sched_misc() +
                                                 sizeof(uint64_t) * 4);
        TaskControlBlock *idle = nullptr;
        __builtin_memcpy(&idle, &misc[3], sizeof(idle));
        auto *task_fields = reinterpret_cast<const Scheduler::TaskFields *>(
            g_snapshot + off_sched_task_fields());
        Scheduler::restore_state(tasks, idtable, misc[0], misc[1], misc[2],
                                 idle, preempt, misc[6], misc[7], misc[8]);
        TaskControlBlock *shell_ptr = nullptr;
        __builtin_memcpy(&shell_ptr, &misc[5], sizeof(shell_ptr));
        Scheduler::set_shell_task(shell_ptr);

        // Restore PIT/Timer tick count so that pit_init_sets_divisor
        // sees a non-zero tick value matching the snapshot's epoch.
        // If the saved count is 0 (timer ISR hasn't fired), force 1
        // to avoid false failures in tests that require ticks() > 0.
        {
            uint64_t saved = misc[9];
            if (saved == 0)
                saved = 1;
            arch::Timer::set_ticks_for_test(saved);
        }

        // Restore per-task plain fields (deep-copy) to fix any corrupted
        // context.rsp / state / scheduling params that accumulated during
        // test execution and survived the pointer-array-only restore.
        // This also restores runq_next_/runq_prev_/in_ready_queue_/rq_priority_
        // so the intrusive linked lists are valid after this point.
        Scheduler::restore_task_fields(task_fields);

        // INV-SMP-RESTORE-2/3/3c: restore_task_fields() unconditionally wrote
        // t->context (scheduler_snapshot_fields.cpp:101), isr_depth_save
        // (:106) and scheduling state for EVERY task, including tasks live on
        // another CPU.  This validated repair (INV-7) restores the context of
        // every frozen entry and, for class A, leaves it RUNNING + unqueued
        // BEFORE rebuild_ready_queue() (which routes only on
        // state == READY) runs.
        repair_frozen_entries();

        // Rebuild AllTasksRegistry linked lists now that per-task priority
        // fields are restored to their snapshot values.  The earlier
        // restore_state() → all_tasks_.restore() read stale priorities from
        // test-execution-modified TCBs, so the per-priority lists may be
        // inconsistent.  rebuild() re-inserts tasks using the corrected
        // priority field.
        Scheduler::rebuild_all_tasks();

        // Issue #704 (L0): re-admit the quarantined foreign task to the
        // restored registry so restore_percpu validates it as this CPU's
        // current instead of falling back to idle.  Idempotent; fail-closed.
        for (uint64_t i = 0; i < g_exempt_count; ++i) {
            if (!Scheduler::admit_foreign_task(*g_exempt[i].t))
                frozen_contract_violation(g_exempt[i].t, g_exempt[i].cpu,
                                          "admit failed");
        }

        // Restore the per-CPU ReadyQueueManager PODs (issue #25 C1) from
        // the snapshot.  The per-TCB runq pointers were restored above
        // and are valid because TCBs live at the same physical addresses
        // across snapshot cycles.
        {
            auto *rqpod = reinterpret_cast<const ReadyQueuePOD *>(
                g_snapshot + off_sched_rqpod());
            for (uint64_t c = 0; c < CONFIG_MAX_CPUS; ++c)
                Scheduler::restore_rqpod(rqpod[c], c);
            Scheduler::rebuild_ready_queue();
        }

        // Single publish of the per-CPU runtime (INV-SMP-RESTORE-4 step 9):
        // the pod carries the snapshot's switch atoms (INV-5, Assumption A1)
        // but every AP current is overwritten with the LIVE registry value
        // read before the write - the snapshot's and the freeze-time values
        // are never installed (W4 gone, no re-stale).  The id table was
        // restored in order step (3), so it is visible here.  The BSP current
        // is still owned by the RSP-match re-identification below.
        // TRADE (R24): an arm / need_resched raised in (freeze, publish] is
        // discarded by this write; safe because pre-freeze arms were already
        // cancelled by quiesce_enter(), the atom write is generation-ordered,
        // and a discarded arm only defers a switch to the AP's next tick (it
        // can never name a rewound frame).
        {
            auto *percpu = reinterpret_cast<const SchedPerCpuPod *>(
                g_snapshot + off_sched_percpu());
            publish_carry_live(*percpu);
        }

#if defined(CONFIG_ARCH_X86_64)
        // Restore per-CPU TPR shadows (issue #26).  Own-CPU hardware is
        // re-asserted now; remote CPUs self-heal at their next ISR
        // prologue (spec §3.6) — cross-CPU TPR writes are forbidden
        // (INV-TPR1).
        {
            const auto *shadows = reinterpret_cast<const uint64_t *>(
                g_snapshot + off_tpr_shadows());
            for (uint64_t c = 0; c < CONFIG_MAX_CPUS; ++c)
                arch::per_cpu[c].tpr_shadow = shadows[c];
            arch::APIC::set_tpr_class(static_cast<uint8_t>(
                arch::per_cpu[arch::cpu_index()].tpr_shadow & 0xF0U));
        }
#endif
    }

    // ---- Re-identify current task by RSP match ----
    // restore_state() restores current_index_ from the snapshot, but the
    // actual CPU RSP belongs to the caller (kernel_main on the boot stack
    // or an existing task's kernel stack).  Find the task whose kernel stack
    // range contains the current RSP and set current_index_ to that task.
    // If no match (RSP on boot stack), force current_index_ to idle (0)
    // so the scheduler doesn't think a stale task is running and later
    // save the boot-stack RSP into that task's context.rsp.
    {
        uint64_t cur_rsp;
        bool found = false;
        cur_rsp = current_sp();
        for (uint64_t i = 0; i < Scheduler::task_count(); ++i) {
            auto *t = Scheduler::task_at(i);
            if (t && t->magic == TaskControlBlock::TCB_MAGIC &&
                t->kernel_stack && t->kernel_stack_top) {
                uint64_t base = reinterpret_cast<uint64_t>(t->kernel_stack);
                bool inr = (cur_rsp >= base && cur_rsp < t->kernel_stack_top);
                if (inr) {
                    if (t != Scheduler::current_task()) {
                        Scheduler::set_current_task(t);
                    }
                    found = true;
                    break;
                }
            }
        }
        if (!found) {
            Scheduler::set_current_index(0);
        }
    }
    // NOTE: the quiesce window stays open past the daemon/queue section
    // below (issue #197): rebuild_ready_queue() resets + relinks every
    // CPU's runq, and the AP tick reads those queues lock-free — exiting
    // here reopens the torn-read race that wild-jumps the AP (~1/8).
    // Quiesce stops AP *dispatch* only: the AP keeps executing its task and
    // taking ISRs (that is why the frozen-current containment above exists).
    // Nothing below waits on AP progress.

    // ---- BufferPool ----
    BufferPool::restore_state(
        kernel::Span<const uint8_t>(g_snapshot + off_bufpool(),
                                    BufferPool::state_bytes()));

    // ---- Resource Counters ----
    ResourceCounters saved;
    __builtin_memcpy(&saved, g_snapshot + off_rsrc_counts(), sizeof(saved));
    ResourceTracker::instance().restore(saved);

    // ---- Kernel stack restore (skip current task) ----
    {
        uint64_t saved_user_count =
            *reinterpret_cast<uint64_t *>(g_snapshot + off_user_page_count());
        size_t kstack_hdr_off = off_kstack_header(saved_user_count);
        uint64_t num_kstacks =
            *reinterpret_cast<uint64_t *>(g_snapshot + kstack_hdr_off);
        uint8_t *in = g_snapshot + kstack_hdr_off + sizeof(uint64_t);
        auto *current = Scheduler::current_task();
        uint64_t cur_rsp = current_sp();
        for (uint64_t i = 0; i < num_kstacks; ++i) {
            uint64_t saved_kstack = *reinterpret_cast<uint64_t *>(in);
            uint64_t saved_size =
                *reinterpret_cast<uint64_t *>(in + sizeof(uint64_t));
            if (saved_kstack != 0 && saved_size > 0) {
                // Find the task with this kernel stack
                for (uint64_t j = 0; j < Scheduler::task_count(); ++j) {
                    auto *t = Scheduler::task_at(j);
                    if (t && reinterpret_cast<uint64_t>(t->kernel_stack) ==
                                 saved_kstack) {
                        // Skip the currently-running task: never overwrite the
                        // live stack. Match by current_task_ptr_ AND by the
                        // live RSP actually residing inside this task's stack
                        // (the RSP-match in restore_state can leave
                        // current_task_ptr_ stale vs. the real running task).
                        // #678: frozen_remote_is() covers tasks live on OTHER
                        // CPUs (their stacks are live too).  The
                        // is_current_on_any_cpu() clause is a DELIBERATE
                        // re-ordering belt - dead by design after INV-1, kept
                        // permanently so a future mis-ordering degrades to the
                        // measured 12/15 behaviour instead of 2/5.  Do not
                        // remove it in later cleanups.
                        bool on_live_stack =
                            (cur_rsp >=
                                 reinterpret_cast<uint64_t>(t->kernel_stack) &&
                             cur_rsp < reinterpret_cast<uint64_t>(
                                           t->kernel_stack_top));
                        bool skip = (t == current) || on_live_stack ||
                                    frozen_remote_is(t) ||
                                    quarantined_kstack_covers(saved_kstack) ||
                                    Scheduler::is_current_on_any_cpu(t);
                        // Skip current task — its stack is active
                        if (!skip) {
                            uint64_t kstart = reinterpret_cast<uint64_t>(
                                t->kernel_stack);
                            uint64_t kend = t->kernel_stack_top;
                            // Validate destination is NOT within snapshot buffer
                            // or kernel code section (read-only).  A corrupted
                            // t->kernel_stack can point to .text, causing a GPF
                            // when memcpy tries to write saved stack data there.
                            if (kstart >= reinterpret_cast<uint64_t>(g_snapshot) &&
                                kstart < reinterpret_cast<uint64_t>(g_snapshot) +
                                             g_snapshot_size) {
                                Logger::raw_write("[KSTACK] corrupt dest in snaphot "
                                                  "buffer at test \"");
                                Logger::raw_write(test_name ? test_name : "?");
                                Logger::raw_write("\"\n");
                                continue;
                            }
                            if (kstart >= 0xFFFF800000200000ULL &&
                                kstart < 0xFFFF8000002C3000ULL) {
                                Logger::raw_write("[KSTACK] corrupt dest in .text "
                                                  "at test \"");
                                Logger::raw_write(test_name ? test_name : "?");
                                Logger::raw_write("\" kstart=0x");
                                Logger::print_hex(kstart);
                                Logger::raw_write(" id=");
                                Logger::print_dec(t->id);
                                Logger::raw_write(" prio=");
                                Logger::print_dec(t->priority);
                                Logger::raw_write(" saved=");
                                Logger::print_hex(saved_kstack);
                                Logger::raw_write("\n");
                                continue;
                            }
                            // Validate size is reasonable (not beyond stack
                            // end).  The bound tracks CONFIG_STACK_SIZE so
                            // instrumented (coverage) builds with deeper
                            // stacks do not reject every snapshot entry.
                            if (kstart + saved_size > kend ||
                                saved_size > CONFIG_STACK_SIZE) {
                                Logger::raw_write("[KSTACK] invalid saved_size=");
                                Logger::print_dec(saved_size);
                                Logger::raw_write(" in test \"");
                                Logger::raw_write(test_name ? test_name : "?");
                                Logger::raw_write("\"\n");
                                continue;
                            }
                            __builtin_memcpy(t->kernel_stack,
                                             in + sizeof(uint64_t) * 2,
                                             saved_size);
                        } else if (!frozen_remote_is(t) &&
                                   !quarantined_is(t) &&
                                   t != Scheduler::current_task() &&
                                   Scheduler::is_current_on_any_cpu(t)) {
                            // Belt-only skip (INV-9 (b)): t became current
                            // AFTER the publish.  Its context.rsp is dead (a
                            // running task saves before any load), so skipping
                            // the stack is safe, but its restored state may be
                            // READY+queued -> class-A scheduling repair.
                            // Gate FIRST (R25): the pointer came from a live
                            // cross-CPU registry read; never mutate or splice
                            // a possibly-garbage TCB into the runq.
                            if (t->magic != TaskControlBlock::TCB_MAGIC ||
                                Scheduler::find_task(t->id) != t) {
                                static bool late_logged = false;
                                if (!late_logged) {
                                    late_logged = true;
                                    Logger::raw_write("[SMP-RESTORE] late "
                                                      "current not in restored "
                                                      "set ptr=0x");
                                    Logger::print_hex(
                                        reinterpret_cast<uint64_t>(t));
                                    Logger::raw_write("\n");
                                }
                                // mutate nothing; the per-entry break below
                                // keeps this kstack entry handled exactly once
                            } else {
                                t->state = TaskState::RUNNING;
                                if (t->in_ready_queue_ || t->in_edf_queue_)
                                    Scheduler::dequeue_ready(*t);
                                static bool belt_logged = false;
                                if (!belt_logged) {
                                    belt_logged = true;
                                    Logger::raw_write("[SMP-RESTORE] late "
                                                      "current id=");
                                    Logger::print_dec(t->id);
                                    Logger::raw_write(" (belt repair)\n");
                                }
                            }
                        } else if (quarantined_is(t) &&
                                   Scheduler::is_current_on_any_cpu(t)) {
                            // Informational only: the stack is covered by the
                            // kstack clause and the scheduling state was never
                            // rewound, so no repair is due.
                            static bool confirmed_logged = false;
                            if (!confirmed_logged) {
                                confirmed_logged = true;
                                Logger::raw_write(
                                    "[SMP-RESTORE] quarantined current "
                                    "confirmed id=");
                                Logger::print_dec(t->id);
                                Logger::raw_write("\n");
                            }
                        }
                        break;
                    }
                }
            }
            in += KSTACK_ENTRY_SIZE;
        }
    }

    // ---- Fix up the live running task's context.rsp ----
    // The running task's kstack is intentionally NOT overwritten by the restore
    // above, but restore_task_fields() still re-assigned its TaskContext from the
    // snapshot, leaving context.rsp pointing at the (shallow) snapshot-time
    // stack instead of the live nested stack.  If the scheduler later dispatches
    // this task via iretq it would read a garbage iret frame (the snapshot-depth
    // stack slot, not a real interrupt frame) -> #GP.  Correct it to the live
    // RSP and make current_task_ptr_ track the real running task.
    {
        uint64_t live_rsp = current_sp();
        for (uint64_t i = 0; i < Scheduler::task_count(); ++i) {
            auto *t = Scheduler::task_at(i);
            if (!t || t->magic != TaskControlBlock::TCB_MAGIC)
                continue;
            uint64_t base = reinterpret_cast<uint64_t>(t->kernel_stack);
            if (base == 0)
                continue;
            if (live_rsp >= base &&
                live_rsp < reinterpret_cast<uint64_t>(t->kernel_stack_top)) {
                TASK_STACK_PTR(t) = live_rsp;
                Scheduler::set_current(*t);
                break;
            }
        }
    }

    // ---- Validate per-task context.rsp ----
    // The kstack restore may have skipped a task whose kernel_stack
    // address changed since snapshot capture (e.g., idle was recreated
    // by reap_orphans during a previous test).  In that case the
    // field-restored context.rsp points to stale data on the wrong
    // stack.  Reinitialize such tasks to the canonical initial frame
    // position so the first context switch loads valid register state.
    {
        auto *cur = Scheduler::current_task();
        for (uint64_t i = 0; i < Scheduler::task_count(); ++i) {
            auto *t = Scheduler::task_at(i);
            if (!t || t->magic != TaskControlBlock::TCB_MAGIC)
                continue;
            if (t == cur)
                continue;
            // #678: a frozen remote current's context.rsp is LIVE - never
            // reinitialise it (the snapshot frame was never set up on it).
            if (frozen_remote_is(t))
                continue;
            // #678/#704: a frozen or quarantined task's context.rsp is LIVE -
            // never reinitialise it (the snapshot frame was never set up).
            if (quarantined_is(t))
                continue;
            uint64_t base = reinterpret_cast<uint64_t>(t->kernel_stack);
            if (base == 0)
                continue;
            uint64_t rsp = TASK_STACK_PTR(t);
            // The harness's context.rsp is a LIVE boot-stack RSP (its genuine
            // test-mode stack, kept current by the boot-stack save in
            // switch_to_task) — outside its TCB kernel_stack by design.  Do
            // not reinitialize it.
            bool harness_boot_ctx =
                (t == Scheduler::get_harness_task() && rsp != 0 &&
                 rsp >= reinterpret_cast<uint64_t>(kernel::_stack_start) &&
                 rsp < reinterpret_cast<uint64_t>(kernel::_stack_end));
            if (!harness_boot_ctx &&
                (rsp < base || rsp > t->kernel_stack_top)) {
                static bool fixup_dumped = false;
                if (!fixup_dumped) {
                    debug_write("[DIAG-FIXUP] id=");
                    debug_write_hex(t->id);
                    debug_write(" rsp=0x");
                    debug_write_hex(rsp);
                    debug_write(" base=0x");
                    debug_write_hex(base);
                    debug_write(" top=0x");
                    debug_write_hex(t->kernel_stack_top);
                    debug_write("\n");
                    fixup_dumped = true;
                }
                TASK_STACK_PTR(t) = t->kernel_stack_top - sizeof(TaskContext);
            }
        }
    }

    // ---- Post-restore frame sanity scan (diagnostic) ----
    {
        auto *cur = Scheduler::current_task();
        for (uint64_t i = 0; i < Scheduler::task_count(); ++i) {
            auto *t = Scheduler::task_at(i);
            if (!t || t->magic != TaskControlBlock::TCB_MAGIC)
                continue;
            if (t == cur)
                continue;
            // #678: a frozen remote current's context.rsp is LIVE - never
            // reinitialise it (the snapshot frame was never set up on it).
            if (frozen_remote_is(t))
                continue;
            // #678/#704: a frozen or quarantined task's context.rsp is LIVE -
            // never reinitialise it (the snapshot frame was never set up).
            if (quarantined_is(t))
                continue;
            uint64_t rsp = TASK_STACK_PTR(t);
            uint64_t base = reinterpret_cast<uint64_t>(t->kernel_stack);
            if (base == 0 || rsp < base || rsp >= t->kernel_stack_top)
                continue;
            uint64_t *f = reinterpret_cast<uint64_t *>(rsp);
            uint64_t rip = f[136 / 8];
            uint64_t cs = f[144 / 8];
            uint64_t ss = f[168 / 8];
            if (rip == 0 || (cs != 0x8 && cs != 0x1B)) {
                static bool scandumped = false;
                if (!scandumped) {
                    debug_write("[DIAG-SCAN] ZEROFRAME id=");
                    debug_write_hex(t->id);
                    debug_write(" state=");
                    debug_write_hex((uint64_t)t->state);
                    debug_write(" rsp=0x");
                    debug_write_hex(rsp);
                    debug_write(" rip=0x");
                    debug_write_hex(rip);
                    debug_write(" cs=0x");
                    debug_write_hex(cs);
                    debug_write(" ss=0x");
                    debug_write_hex(ss);
                    debug_write("\n");
                    scandumped = true;
                }
            }
        }
    }

    // ---- Current task state fix ----
    // restore_state() enqueues all READY tasks, including the current task
    // (shell) whose kernel stack content was overwritten by test execution.
    // Remove it from the ready queue and set state=RUNNING so the first
    // context switch is AWAY (saving the fresh ISR-frame RSP), not TO this
    // task (which would load stale data).
    {
        auto *current = Scheduler::current_task();
        if (current && current->in_ready_queue_) {
            Scheduler::dequeue_ready(*current);
        }
        if (current) {
            current->state = TaskState::RUNNING;
        }
    }

    // ---- Conditional daemon restart (vfs_touched flag) ----
    // Tests that never touch VFS can skip the expensive daemon-kill + ELF-load
    // + remount cycle (~150k cycles).  The daemon tasks continue running with
    // their pre-snapshot state, which is correct because no VFS syscall was
    // issued.  Only the ready queue needs rebuilding (runq links desync from
    // cleanup_test_tasks).
    if (kernel::gs::get_vfs_touched()) {
        vfs_client::snapshot_reset();
        vfs_channel_client::snapshot_reset();
        reload_daemon_tasks();
    } else {
        Scheduler::rebuild_ready_queue();
    }
    kernel::gs::mark_vfs_touched(false);

    // #763 P4 handoff (#750): clear cached driver-PD producer state and any
    // captured wake messages unconditionally after PMM/ring restore, before
    // the next test dispatch (NOT inside the vfs_touched branch).
    serial_client::snapshot_reset();
    console_client::snapshot_reset();
    net_client::snapshot_reset();

    // ---- Daemon ----
    {
        auto *entries = reinterpret_cast<const daemon::DaemonEntry *>(
            g_snapshot + off_daemon_entries());
        uint64_t num =
            *reinterpret_cast<uint64_t *>(g_snapshot + off_daemon_num());
        daemon::restore_state(entries, num);
        // #515/#707: the proxy PID cells are TU statics, not snapshot
        // content; restore_state() itself now reconciles the restored table
        // against the live task set and re-derives every cell through
        // set_pid_fn (single writer) - no harness-side heal loop here.
    }

    // ---- VFSD / IOCD PIDs ----
    vfs_client::set_pid(
        *reinterpret_cast<uint64_t *>(g_snapshot + off_vfsd_pid()));
    iocd::set_iocd_pid(
        *reinterpret_cast<uint64_t *>(g_snapshot + off_iocd_pid()));
    watchdogd::set_watchdogd_pid(
        *reinterpret_cast<uint64_t *>(g_snapshot + off_watchdogd_pid()));
    // Issue #340 P1: restore input routing with the daemon PIDs (a test
    // aborting with ownership set must not reroute later tests).
    iocd::set_keyboard_owned(
        *reinterpret_cast<uint64_t *>(g_snapshot + off_kbd_owned()) != 0);
    Logger::info("[SNAP:RESTORE] vfsd_pid=%u iocd_pid=%u watchdogd_pid=%u",
                 vfs_client::get_pid(), iocd::get_iocd_pid(),
                 watchdogd::get_watchdogd_pid());

    // ---- Reset monitor-task handoff flag ----
    // The static s_scan_requested_ may be stale after restore; reset so
    // the monitor does not spuriously scan on the next reschedule.
#if CONFIG_DEADLINE_MONITOR_TASK
    Scheduler::reset_scan_requested();
#endif

    // ---- Post-reload fixup ----
    // Keep idle as the boot-stack proxy task.  Idle is never returned by
    // next_task() (lowest priority, RUNNING, not in ready queue).  Using
    // idle as the proxy avoids corrupting a real task's context.rsp when
    // the deferred switch saves boot-stack RSP into it.
    {
        auto *cur = Scheduler::current_task();
        if (!cur || cur->magic != TaskControlBlock::TCB_MAGIC) {
            Scheduler::set_current_index(0);
        }
#if defined(CONFIG_ARCH_X86_64)
        auto *idle = Scheduler::get_idle_task();
        if (idle && idle->magic == TaskControlBlock::TCB_MAGIC) {
            arch::GDT::set_tss_rsp0(idle->kernel_stack_top);
        }
        // Reset the I/O permission bitmap pool/owner state (issue #3) so a
        // test that granted ports can never leak a permissive bitmap or a
        // dangling owner across snapshot cycles.
        arch::iopb_snapshot_reset();
        // #476 S5: baseline PDs (serial/kbd/rtc/block-srv) grant their SDF
        // I/O-port caps before the snapshot and rely on them across tests;
        // the reset above clears the IOPB pool, so re-claim and re-grant the
        // baseline roles' IO-port caps now (test-isolation baseline).
        for (uint64_t r = 0; r < sdf::kPdRoleCount; ++r) {
            const auto role = static_cast<sdf::PdRole>(r);
            const uint64_t raw_pid = kernel::pd_registry::role_pid(role);
            if (raw_pid == 0) {
                continue;
            }
            auto *task = Scheduler::find_task(raw_pid);
            if (task == nullptr || task->magic != TaskControlBlock::TCB_MAGIC ||
                !task->is_user_) {
                continue;
            }
            sdf::CapSpec specs[sdf::kMaxCapsPerRole] = {};
            const uint64_t n = sdf::sdf_row(role, specs);
            if (n == 0 || n > sdf::kMaxCapsPerRole) {
                continue;
            }
            for (uint64_t ci = 0; ci < n; ++ci) {
                if (specs[ci].kind != sdf::CapKind::MMIO ||
                    specs[ci].io_port == 0 || specs[ci].size == 0) {
                    continue;
                }
                if (!arch::iopb_claim(*task)) {
                    break;
                }
                // Record the baseline grant in the ledger so the port
                // range tracks the baseline non-revocable role grant
                // (nullptr cap marker: no single cap owns it).
                (void)arch::iopb_ledger_add(
                    *task, nullptr, static_cast<uint16_t>(specs[ci].addr),
                    static_cast<uint32_t>(specs[ci].size));
                (void)arch::iopb_grant_range(
                    *task, static_cast<uint16_t>(specs[ci].addr),
                    static_cast<uint32_t>(specs[ci].size));
            }
        }
        // NOTE: MmioUserMap / FrameUserMap / PagerRegistry pin releases moved
        // to the pre-MemPool-restore block above (issue #320) — a pin release
        // after the MemPool refcount rewind is an over-release (premature
        // dispose of a slot-referenced cap).
        // Reset the R-MEM pressure latch (issue #575) so a latched
        // warning can never leak into the next test cycle. The latch
        // reset itself stays x86-grouped here (pre-existing arch-parity
        // gap, own follow-up); the supervisor slot/poke stamp are reset
        // in the arch-neutral block above (issue #640) — the old claim
        // that the slot is "monotonic by design (no reset seam)" was the
        // false premise behind #640.
        kernel::mem_pressure::snapshot_reset();
        // Reset the debugger bindings, stop queue, and breakpoint shadows
        // (issues #225/#226) so a debug test can never leak a live handle,
        // a queued stop, or a shadowed breakpoint into the next cycle.
        kernel::debug::debug_bindings_reset();
        kernel::debug::debug_snapshot_reset();
        // Reset the MSI-X per-(BDF, entry) claim registry (issue #10) so a
        // test that created an MsixCap never leaves a recycled (bdf, entry)
        // un-claimable in the next cycle.
        cap::MsixCap::snapshot_reset();
        // Reset the watchdog per-pid claim registry (issue #277) so a test
        // that created a WdogCap never leaves a recycled pid un-claimable
        // in the next cycle.
        cap::WdogCap::snapshot_reset();
#endif
        // Reset the death-notify registry on every arch (issue #105 Part B;
        // #662 fix2: was x86-gated above, which left supervisor-installed
        // watches persisting for the whole suite off-x86). A test that
        // registered death watches can never leak a stale watch across
        // snapshot cycles.
        kernel::ipc::DeathNotify::snapshot_reset();
    }

    // ---- Refresh snapshot scheduler state ----
    // reload_daemon_tasks freed the original daemon TCBs (pid=3,4) via
    // reap_orphans / MemPool::free and created new ones (pid=5,6).  The
    // snapshot's task-pointer array, ID table, and metadata now reference
    // freed / reallocated memory.  Recapture the live scheduler state
    // (task array, ID table, pool data, task fields) so subsequent restore
    // cycles always read valid pointers and pool data.  Preserve the
    // original next_task_id_ from the snapshot so daemon PIDs don't drift
    // across cycles.
    {
#if defined(CONFIG_DEBUG)
        // INV-SMP-RESTORE-5 observability (R5): log-only, never mutating.
        // Release relies on construction (i/ii/iii); this probe is NOT
        // enforcement.  Triage of a nonzero observation: a target inside the
        // frozen set is a live AP arm (no action); otherwise dump
        // sched_runq_trace_dump() and re-run with CONFIG_DEBUG_IPC_SCHED.
        {
            static SchedPerCpuPod s_verify_pod;
            Scheduler::capture_percpu(s_verify_pod);
            for (uint64_t c = 1; c < CONFIG_MAX_CPUS; ++c) {
                if (s_verify_pod.load_rsp_from[c] != 0 ||
                    s_verify_pod.save_rsp_to[c] != 0 ||
                    s_verify_pod.next_task_id[c] != UINT64_MAX) {
                    static bool arm_logged = false;
                    if (!arm_logged) {
                        arm_logged = true;
                        Logger::raw_write("[SMP-RESTORE] arm present on cpu ");
                        Logger::print_dec(c);
                        Logger::raw_write(" (load=");
                        Logger::print_hex(s_verify_pod.load_rsp_from[c]);
                        Logger::raw_write(" save=");
                        Logger::print_hex(s_verify_pod.save_rsp_to[c]);
                        Logger::raw_write(" next=");
                        Logger::print_dec(s_verify_pod.next_task_id[c]);
                        Logger::raw_write(")\n");
                    }
                }
            }
        }
        // INV-8 observability: the bounded frozen-id census (R20/R22) - the
        // attribution table compares panic-dump ids against frozen
        // membership, so the ids must appear in the log.
        frozen_census_log_once();
        // Issue #704 census (per-boot latch, bounded ids): the attribution
        // table compares panic-dump ids against quarantine membership.
        {
            static bool quarantine_logged = false;
            if (!quarantine_logged) {
                quarantine_logged = true;
                Logger::raw_write("[SMP-RESTORE] quarantined n=");
                Logger::print_dec(g_exempt_count);
                Logger::raw_write(" ids=[");
                uint64_t shown = 0;
                for (uint64_t i = 0; i < g_exempt_count && shown < 16; ++i) {
                    if (shown)
                        Logger::raw_write(",");
                    Logger::print_dec(g_exempt[i].t ? g_exempt[i].t->id : 0);
                    ++shown;
                }
                Logger::raw_write("]");
                if (g_exempt_count > shown) {
                    Logger::raw_write(" +");
                    Logger::print_dec(g_exempt_count - shown);
                    Logger::raw_write(" more");
                }
                Logger::raw_write(" cpus=[");
                shown = 0;
                for (uint64_t i = 0; i < g_exempt_count && shown < 16; ++i) {
                    if (shown)
                        Logger::raw_write(",");
                    Logger::print_dec(g_exempt[i].cpu);
                    ++shown;
                }
                Logger::raw_write("]\n");
            }
        }
#endif
        auto *tasks_snap = reinterpret_cast<TaskControlBlock **>(
            g_snapshot + off_sched_tasks());
        auto *idtable_snap = reinterpret_cast<TaskControlBlock **>(
            g_snapshot + off_sched_idtable());
        auto *misc_snap =
            reinterpret_cast<uint64_t *>(g_snapshot + off_sched_misc());
        uint64_t orig_next_id = misc_snap[2];
        bool &preempt_snap = *reinterpret_cast<bool *>(
            g_snapshot + off_sched_misc() + sizeof(uint64_t) * 4);
        TaskControlBlock *idle_dummy = nullptr;
        // INV-Q-13: the foreign task must not enter ANY captured array - a
        // member at cycle N+1 would be silently rewound while its bytes are
        // skipped.
        for (uint64_t i = 0; i < g_exempt_count; ++i)
            Scheduler::detach_foreign_task(*g_exempt[i].t);
        Scheduler::capture_state(tasks_snap, idtable_snap, misc_snap[0],
                                 misc_snap[1], misc_snap[2], idle_dummy,
                                 preempt_snap, &misc_snap[6], &misc_snap[7],
                                 &misc_snap[8]);
        misc_snap[2] = orig_next_id;
        __builtin_memcpy(&misc_snap[3], &idle_dummy, sizeof(idle_dummy));
        auto *shell_ptr = Scheduler::get_shell_task();
        __builtin_memcpy(&misc_snap[5], &shell_ptr, sizeof(shell_ptr));
        misc_snap[9] = arch::Timer::ticks();

        // Recapture pool data so restore_pool_data gives back the
        // post-reload state (not the pre-test state that may reference
        // freed or repurposed blocks).  INV-Q-5: the skip list is threaded
        // through the recapture too, otherwise the exemption would be
        // laundered into permanent state.
        MemPool::capture_pool_data(g_snapshot + off_mempool_data(), g_skip);
        {
            auto *meta = reinterpret_cast<MemPool::PoolMeta *>(
                g_snapshot + off_mempool_meta());
            for (size_t i = 0; i < MemPool::pool_count(); ++i)
                MemPool::capture_pool_meta(i, meta[i], g_skip);
        }

        // Recapture task fields so restore_task_fields can match the
        // post-reload task IDs (daemon PIDs changed from 3,4 to 5,6).
        auto *task_fields = reinterpret_cast<Scheduler::TaskFields *>(
            g_snapshot + off_sched_task_fields());
        Scheduler::capture_task_fields(task_fields);

        // Recapture ReadyQueuePODs so restore_pod reads the post-reload
        // queue heads/tails/counts (daemon tasks replaced).
        auto *rqpod =
            reinterpret_cast<ReadyQueuePOD *>(g_snapshot + off_sched_rqpod());
        for (uint64_t c = 0; c < CONFIG_MAX_CPUS; ++c)
            Scheduler::capture_rqpod(rqpod[c], c);

        // Re-admit the foreign task AFTER the last captured array (INV-Q-13).
        // A false return is fail-closed: G12 pre-checked the capacity, so it
        // means a harness bug and must be loud, never a silently
        // unregistered runner.
        for (uint64_t i = 0; i < g_exempt_count; ++i) {
            if (!Scheduler::admit_foreign_task(*g_exempt[i].t))
                frozen_contract_violation(g_exempt[i].t, g_exempt[i].cpu,
                                          "admit failed");
        }

        // Recapture PtPoolSnapshot — daemon reload may have changed pool state.
        {
            uint64_t nu = *reinterpret_cast<uint64_t *>(
                g_snapshot + off_user_page_count());
            uint64_t nk = *reinterpret_cast<uint64_t *>(
                g_snapshot + off_kstack_header(nu));
            auto *pool = reinterpret_cast<PtPoolSnapshot *>(
                g_snapshot + off_pt_pool(nu, nk));
            PMM::capture_pool_snapshot(*pool);
        }
    }

    // Issue #704: remember this cycle's exemptions for the next boundary's
    // stale-unpin pass (M5.3).  They are never captured - re-derived only.
    g_exempt_prev_count = g_exempt_count;
    for (uint64_t i = 0; i < g_exempt_count; ++i) {
        g_exempt_prev[i].block = g_exempt[i].block;
        g_exempt_prev[i].t = g_exempt[i].t;
    }

    // Post-check: canaries should still be intact — corruption here means
    // it happened DURING snapshot_restore, not during the test.
    if (g_snapshot) {
        uint64_t cb = *reinterpret_cast<uint64_t *>(g_snapshot + off_canary_before());
        uint64_t ca = *reinterpret_cast<uint64_t *>(g_snapshot + off_canary_after());
        if (cb != CANARY_BEFORE || ca != CANARY_AFTER) {
            Logger::raw_write("[CANARY-POST] corruption DURING restore! test=\"");
            Logger::raw_write(test_name ? test_name : "?");
            Logger::raw_write("\" canary_before=0x");
            Logger::print_hex(cb);
            Logger::raw_write(" canary_after=0x");
            Logger::print_hex(ca);
            Logger::raw_write("\n");
        }
    }

    // Issue #47 step-b1: the block-srv PD is a live user task whose
    // .bss/.data/heap rewind to the pre-bind baseline on every restore,
    // while the kernel-side bind cache (epoch, geometry, window phys)
    // persists. Without an epoch move the next transfer would address
    // a virgin PD. Bumping here forces a clean rebind (CAP_GET re-maps
    // the still-valid composed caps, BIND re-probes) — the same path
    // as a supervisor restart.
#if CONFIG_BLOCK_SRV
    kernel::block_srv::block_srv_bump_epoch();
#endif

    // Issue #197/#678: close the quiesce window at the very end - it also
    // covers the daemon restart and the post-reload recapture above.
    Scheduler::quiesce_exit();

    // Belt-and-suspenders: ensure interrupts enabled before returning to
    // test code.  Nested IrqGuards inside reload_daemon_tasks can disrupt
    // the outer guard's saved IF flag when task kernel stacks are restored.
    arch::sti();
    return rsrc_ok;
}

void snapshot_destroy() {
    if (!g_snapshot)
        return;
    if (g_snapshot_guard_phys) {
        for (size_t i = 0; i < g_snapshot_guard_pages; ++i)
            PMM::free_page(g_snapshot_guard_phys + i * arch::PAGE_SIZE);
        g_snapshot_guard_phys = 0;
        g_snapshot_guard_pages = 0;
    } else {
        uint64_t phys = reinterpret_cast<uint64_t>(g_snapshot) - arch::HHDM_OFFSET;
        size_t pages = (g_snapshot_size + arch::PAGE_SIZE - 1) / arch::PAGE_SIZE;
        for (size_t i = 0; i < pages; ++i)
            PMM::free_page(phys + i * arch::PAGE_SIZE);
    }
    g_snapshot = nullptr;
    g_snapshot_size = 0;
}

void reload_daemon_tasks() {
    arch::IrqGuard guard;
    auto *current = Scheduler::current_task();
    auto *idle = Scheduler::get_idle_task();

    // Collect registered daemon PIDs so we can preserve healthy ones.
    uint64_t daemon_pids[daemon::MAX_DAEMONS];
    uint64_t num_daemon_pids = 0;
    for (uint64_t i = 0; i < daemon::MAX_DAEMONS; ++i) {
        if (daemon::get_entry(i).pid != 0) {
            daemon_pids[num_daemon_pids++] = daemon::get_entry(i).pid;
        }
    }

    // Kill stale or corrupted daemon tasks only; healthy ones survive.
    for (uint64_t i = 0; i < num_daemon_pids; ++i) {
        auto *task = Scheduler::find_task(daemon_pids[i]);
        if (task && task->magic == TaskControlBlock::TCB_MAGIC &&
            task->state != TaskState::TERMINATED) {
            continue; // healthy daemon — keep it
        }
        // Stale PID or dead task — clean up
        for (uint64_t j = 0; j < daemon::MAX_DAEMONS; ++j) {
            const auto &entry = daemon::get_entry(j);
            if (entry.pid == daemon_pids[i]) {
                log::dmesg_push_base(0xDA05, entry.name, entry.pid);
                if (task && task->magic == TaskControlBlock::TCB_MAGIC &&
                    task != current) {
                    Scheduler::terminate(*task, 0);
                }
                daemon::notify_death(entry.pid, true);
                break;
            }
        }
    }

    // Collect test-created tasks to kill (can't mutate all_tasks_ during iter)
    static constexpr uint64_t MAX_KILL = 64;
    TaskControlBlock *to_kill[MAX_KILL];
    uint64_t num_to_kill = 0;
    for (uint64_t i = 1; i < Scheduler::task_count() && num_to_kill < MAX_KILL;
         ++i) {
        auto *t = Scheduler::task_at(i);
        if (!t)
            continue;
        bool is_daemon = false;
        for (uint64_t j = 0; j < num_daemon_pids; ++j) {
            if (t->id == daemon_pids[j]) {
                is_daemon = true;
                break;
            }
        }
        if (is_daemon)
            continue;
#if CONFIG_DEADLINE_MONITOR_TASK
        if (t == Scheduler::get_monitor_task())
            continue;
#endif
        if (t != current && t != idle && t != Scheduler::get_shell_task() &&
            t != Scheduler::get_harness_task() &&
            !IrqThread::is_irq_thread_task(t) &&
            // Issue #25 C1: spare ALL CPUs' idle tasks (the AP idle is a
            // live runner, not test debris — reload_daemon_tasks runs at
            // suite setup and between suites while the AP ticks).
            !Scheduler::is_idle_task(t) &&
            // The background ELF loader is a long-lived kernel task (like the
            // shell/harness): it must survive cleanup_test_tasks, or every
            // test boundary reaps it and the loader never processes requests.
            __builtin_strcmp(t->name, "elf-load") != 0 &&
            // Issue #191: the M5 supervisor is persistent boot
            // infrastructure (like shell/harness/elf-load). It is pinned
            // at the snapshot baseline while live; terminating it here
            // strands a pinned corpse the drain skips forever (pinned
            // rotate-skip), poisoning every exact zombie-count assert.
            // Survives; quiesces via snapshot_reset (g_ready).
            __builtin_strcmp(t->name, "supervisor") != 0 &&
            t->magic == TaskControlBlock::TCB_MAGIC) {
            to_kill[num_to_kill++] = t;
        }
    }
    for (uint64_t i = 0; i < num_to_kill; ++i)
        Scheduler::terminate(*to_kill[i], 0);

    Scheduler::drain_zombie_list();
    Scheduler::reset_ready_queue();
    // NOTE: daemons are NOT restarted here — only killed if stale.
    // The caller (e.g. test.cpp end-of-suite) adds restart_stale_daemons()
    // if a full restore to boot state is required.
}

void run_all_isolated_tests() {
    Logger::info("[TEST] Running %zu tests from generated registry",
                 generated_tests_count);

    for (size_t i = 0; i < generated_tests_count; ++i) {
        const auto &test = generated_tests[i];

        Logger::info("[TEST]  [%zu/%zu] %s", i + 1, generated_tests_count,
                     test.name);

        test.setup_func();
        test.test_func();
        test.teardown_func();

        Logger::info("[TEST]  %s completed.", test.name);
    }
}

} // namespace kernel::test
