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

/// @file io_impl.hpp
/// @brief RISC-V64 I/O HAL — MMIO load/store, CSR access, WFI, FPU enable,
///        and stub x86 port I/O.

#pragma once

#include <types.hpp>
#include <kernel/arch/hal/context_id.hpp>

namespace arch {

/// @brief MMIO write of an 8-bit value.
/// @param addr Destination address.
/// @param val  Value to write.
inline void mmio_write8(volatile void *addr, uint8_t val) {
    asm volatile("sb %1, 0(%0)" : : "r"(addr), "r"(val) : "memory");
}
/// @brief MMIO read of an 8-bit value.
/// @param addr Source address.
/// @return Value read.
inline uint8_t mmio_read8(const volatile void *addr) {
    uint8_t val{};
    asm volatile("lbu %0, 0(%1)" : "=r"(val) : "r"(addr) : "memory");
    return val;
}
/// @brief MMIO write of a 32-bit value.
/// @param addr Destination address.
/// @param val  Value to write.
inline void mmio_write32(volatile void *addr, uint32_t val) {
    asm volatile("sw %1, 0(%0)" : : "r"(addr), "r"(val) : "memory");
}
/// @brief MMIO read of a 32-bit value.
/// @param addr Source address.
/// @return Value read.
inline uint32_t mmio_read32(const volatile void *addr) {
    uint32_t val{};
    asm volatile("lw %0, 0(%1)" : "=r"(val) : "r"(addr) : "memory");
    return val;
}

/// @brief Stub x86 outb (no-op on RISC-V).
inline void outb(uint16_t port, uint8_t val) {
    (void)port;
    (void)val;
}
/// @brief Stub x86 inb (no-op on RISC-V).
inline uint8_t inb(uint16_t port) {
    (void)port;
    return 0;
}
/// @brief Stub x86 outw (no-op on RISC-V).
inline void outw(uint16_t port, uint16_t val) {
    (void)port;
    (void)val;
}
/// @brief Stub x86 inw (no-op on RISC-V).
inline uint16_t inw(uint16_t port) {
    (void)port;
    return 0;
}
/// @brief Stub x86 outl (no-op on RISC-V).
inline void outl(uint16_t port, uint32_t val) {
    (void)port;
    (void)val;
}
/// @brief Stub x86 inl (no-op on RISC-V).
inline uint32_t inl(uint16_t port) {
    (void)port;
    return 0;
}
/// @brief I/O delay (nop on RISC-V).
inline void io_wait() {
    asm volatile("nop");
}

/// @brief Halt CPU via WFI instruction.
inline void hlt() {
    asm volatile("wfi");
}
/// @brief CPU pause hint (nop on RISC-V).
inline void pause() {
    asm volatile("nop");
}
/// @brief Set SUM (S-mode User Memory access, sstatus bit 18) so the kernel
///        can read/write user pages (safe_copy_*, CheckedPtr, argv setup).
///        RISC-V raises load/store page faults on S-mode U-page accesses
///        with SUM=0 — the previous no-op broke every user-touching syscall
///        (issue #206 M2: waitpid status write faulted).
/// @note Unlike aarch64 PAN (needs FEAT_PAN detection), SUM is a standard
///       sstatus field — no enable gate required.
inline void stac() {
    asm volatile("csrs sstatus, %0" : : "r"((uint64_t)(1ULL << 18)) : "memory");
}
/// @brief Clear SUM (see stac()).
inline void clac() {
    asm volatile("csrc sstatus, %0" : : "r"((uint64_t)(1ULL << 18)) : "memory");
}
/// @brief Read the AC-equivalent flag — no-op placeholder.
inline uint64_t read_rflags() {
    return 0;
}
/// @brief Disable interrupts (clear SIE bit in sstatus).
/// @brief Disable interrupts (clear SIE bit in sstatus).
inline void cli() {
    asm volatile("csrc sstatus, %0" : : "r"((uint64_t)(1 << 1)) : "memory");
}
/// @brief Enable interrupts (set SIE bit in sstatus).
inline void sti() {
    asm volatile("csrs sstatus, %0" : : "r"((uint64_t)(1 << 1)) : "memory");
}

/// @brief Check whether interrupts are enabled.
/// @return true if SIE in sstatus is set.
inline bool interrupts_enabled() {
    uint64_t sstatus{};
    asm volatile("csrr %0, sstatus" : "=r"(sstatus));
    return (sstatus & (1 << 1)) != 0;
}

/// @brief Read the mtime CSR (equivalent to x86 RDTSC).
/// @return 64-bit cycle count from the time CSR.
inline uint64_t rdtsc() {
    uint64_t val{};
    asm volatile("csrr %0, time" : "=r"(val));
    return val;
}

/// @brief Exit QEMU via SBI_SHUTDOWN ecall. Never returns.
/// @param code Exit code (ignored on RISC-V; SBI_SHUTDOWN takes none).
/// @warning Halts the CPU in an infinite WFI loop if ecall fails.
inline void qemu_debug_exit(uint8_t) {
    // SBI_SHUTDOWN via ECALL
    asm volatile("li a7, 8\n\t"
                 "ecall"
                 :
                 :
                 : "a7", "memory");
    while (1) {
        asm volatile("wfi");
    }
}

/// @brief Global TLB flush via sfence.vma.
inline void sfence_vma() {
    asm volatile("sfence.vma" : : : "memory");
}
/// @brief TLB flush for a specific virtual address.
/// @param vaddr Virtual address to flush.
inline void sfence_vma_va(uint64_t vaddr) {
    asm volatile("sfence.vma %0" : : "r"(vaddr) : "memory");
}
/// @brief TLB flush for one address space (issue #352).
///        `sfence.vma x0, asid`: rs1==x0 selects ASID-only invalidation.
///        NOTE: scope selects on the rs1 REGISTER (x0), not on a zero
///        value — a value-zero word in any other register fences VA 0x0 only.
/// @param[in] asid Address-space ID to invalidate (nonzero user ID).
inline void sfence_vma_asid(uint16_t asid) {
    asm volatile("sfence.vma x0, %0"
                 :
                 : "r"(static_cast<uint64_t>(asid))
                 : "memory");
}
/// @brief TLB flush for one VA in one address space (issue #352).
/// @param[in] vaddr Virtual address to invalidate.
/// @param[in] asid Address-space ID to invalidate within.
inline void sfence_vma_va_asid(uint64_t vaddr, uint16_t asid) {
    asm volatile("sfence.vma %0, %1"
                 :
                 : "r"(vaddr), "r"(static_cast<uint64_t>(asid))
                 : "memory");
}

/// @brief Read the SATP CSR (supervisor address translation and protection).
/// @return Current SATP value.
inline uint64_t read_satp() {
    uint64_t v{};
    asm volatile("csrr %0, satp" : "=r"(v));
    return v;
}
/// @brief Write the SATP CSR with a full TLB flush.
/// @param v New SATP value.
inline void write_satp(uint64_t v) {
    asm volatile("csrw satp, %0" : : "r"(v) : "memory");
    sfence_vma();
}

/// @brief Read the page-table root physical address (x86 CR3 compat).
/// @return Physical address of the root page table.
inline uint64_t read_cr3() {
    return (read_satp() & 0xFFFFFFFFFFF) << 12;
}
/// @brief Write the page-table root with Sv39 mode (x86 CR3 compat) + TLB
/// flush.
/// @param v Physical address of the root page table.
inline void write_cr3(uint64_t v) {
    write_satp((8ULL << 60) | (v >> 12));
}
/// @brief Switch the full address space to a task-private root
/// (issue #524 parity shim). A single satp already selects both halves,
/// so this retargets with the task's context tag (issue #564: an
/// untagged retarget strands the next validating kernel entry — same
/// defect as x86_64 CR3).
/// NOTE: write_cr3() below masks to the PPN and destroys the ASID — never
/// use write_cr3 for a live user root; use this tagged retarget instead.
/// @param root_phys Physical address of the task-private root.
/// @param context_id ASID to tag the root with (0 = untagged).
inline void switch_address_space(uint64_t root_phys, uint16_t context_id) {
    write_satp(arch::context_id_tag(root_phys, context_id));
}
/// @brief Read the kernel page-table root (issue #352).  Sv39 uses one
///        shared root for both halves, so this equals the user root.
/// @return Physical address of the kernel page table.
inline uint64_t kernel_page_table_base() {
    return read_cr3();
}
/// @brief Read the user page-table root (issue #352).  Sv39 uses one
///        shared root for both halves, so this equals the kernel root.
/// @return Physical address of the current user page table.
inline uint64_t user_page_table_base() {
    return read_cr3();
}
/// @brief Read the tp register (per-hart base; mirrors write_tp below).
/// @return Raw tp value.  tp is ABI-reserved, so the read is exact.
inline uint64_t read_tp() {
    uint64_t reg_value = 0;
    asm volatile("mv %0, tp" : "=r"(reg_value));
    return reg_value;
}

/// @brief Write the tp register (user thread-local-storage base, issue #74).
/// @param v User VA of the thread block (0 clears). tp is ABI-reserved so the
/// compiler never allocates it; the write is exact. Trap-return consumes the
/// OFF_TP save area instead (syscall_entry.S), this helper covers task-context
/// live-apply (TLS_SET on the running task) and exec reset.
inline void write_tp(uint64_t v) {
    asm volatile("mv tp, %0" : : "r"(v) : "memory");
}

/// @brief Stub read_cr0 (no x86 CR0 on RISC-V).
/// @return Always 0.
inline uint64_t read_cr0() {
    return 0;
}
/// @brief Stub write_cr0 (no-op on RISC-V).
inline void write_cr0(uint64_t) {
}
/// @brief Stub read_cr4 (no x86 CR4 on RISC-V).
/// @return Always 0.
inline uint64_t read_cr4() {
    return 0;
}

/// @brief Enable the FPU by setting the FS field in sstatus to 0b11 (dirty).
inline void fp_enable() {
    // RISC-V: FS field in mstatus/sstatus, set to 0b11 (dirty)
    uint64_t sstatus{};
    asm volatile("csrr %0, sstatus" : "=r"(sstatus));
    sstatus |= (3ULL << 13);
    asm volatile("csrw sstatus, %0" : : "r"(sstatus) : "memory");
}

/// @brief Wraps arch I/O primitives into a class interface for generic use.
class ArchIO {
  public:
    /// @brief Write 8-bit value to I/O port (no-op on RISC-V).
    static inline void outb(uint16_t port, uint8_t val) {
        arch::outb(port, val);
    }
    /// @brief Read 8-bit value from I/O port (returns 0 on RISC-V).
    static inline uint8_t inb(uint16_t port) {
        return arch::inb(port);
    }
    /// @brief Write 16-bit value to I/O port (no-op on RISC-V).
    static inline void outw(uint16_t port, uint16_t val) {
        arch::outw(port, val);
    }
    /// @brief Read 16-bit value from I/O port (returns 0 on RISC-V).
    static inline uint16_t inw(uint16_t port) {
        return arch::inw(port);
    }
    /// @brief Write 32-bit value to I/O port (no-op on RISC-V).
    static inline void outl(uint16_t port, uint32_t val) {
        arch::outl(port, val);
    }
    /// @brief Read 32-bit value from I/O port (returns 0 on RISC-V).
    static inline uint32_t inl(uint16_t port) {
        return arch::inl(port);
    }
    /// @brief I/O delay.
    static inline void io_wait() {
        arch::io_wait();
    }
    /// @brief Halt CPU (WFI).
    static inline void hlt() {
        arch::hlt();
    }
    /// @brief CPU pause hint.
    static inline void pause() {
        arch::pause();
    }
    /// @brief Disable interrupts.
    static inline void cli() {
        arch::cli();
    }
    /// @brief Enable interrupts.
    static inline void sti() {
        arch::sti();
    }
};

} // namespace arch
