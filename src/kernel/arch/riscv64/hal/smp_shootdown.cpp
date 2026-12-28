/*
 * NexIOS RTOS — Cross-CPU TLB Shootdown (SMP)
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

/// @file smp_shootdown.cpp
/// @brief RISC-V64 strong shootdown hook + RFENCE ack helper (#389/#791).
///        RFENCE primary is synchronous; mailbox fallback per-VA/full.

#include <kernel/memory/vmm.hpp>
#include <kernel/arch/riscv64/hal/smp.hpp>
#include <kernel/arch/riscv64/hal/percpu.hpp>
#include <kernel/arch/page_table.hpp>

namespace {

// SBI RFENCE extension (SBI RFENCE §8.2 / v3.0 §8.1.2): EID 0x52464E43.
constexpr uint64_t SBI_EID_RFENCE = 0x52464E43UL;
// FID 1: remote_sfence_vma(hart_mask, hart_mask_base, start, size).
constexpr uint64_t SBI_RFENCE_SFENCE_VMA = 1UL;
// SBI base extension (probing), mirroring smp.cpp.
constexpr uint64_t SBI_EID_BASE = 0x10UL;
constexpr uint64_t SBI_BASE_PROBE_EXTENSION = 3UL;

// RFENCE presence: -1 unknown (probe once), 0 absent, 1 present.
int64_t s_rfence_present = -1;
// Test override (issue #389 QE fallback-forcing): -1 none, else forced.
int64_t s_rfence_override = -1;

/// @brief SBI v0.2+ call result (sbiret: error in a0, value in a1).
struct SbiRet {
    uint64_t error;
    uint64_t value;
};

/// @brief 3-arg SBI call (probe path only).
SbiRet sbi_call3(uint64_t eid, uint64_t fid, uint64_t arg0) {
    register uint64_t reg_a0 asm("a0") = arg0;
    register uint64_t reg_a1 asm("a1") = 0;
    register uint64_t reg_a6 asm("a6") = fid;
    register uint64_t reg_a7 asm("a7") = eid;
    asm volatile("ecall"
                 : "+r"(reg_a0), "+r"(reg_a1)
                 : "r"(reg_a6), "r"(reg_a7)
                 : "memory");
    SbiRet ret = {reg_a0, reg_a1};
    return ret;
}

/// @brief 4-arg SBI call (RFENCE path: a0-a3 carry the request).
SbiRet sbi_call4(uint64_t eid, uint64_t fid, uint64_t arg0, uint64_t arg1,
                 uint64_t arg2, uint64_t arg3) {
    register uint64_t reg_a0 asm("a0") = arg0;
    register uint64_t reg_a1 asm("a1") = arg1;
    register uint64_t reg_a2 asm("a2") = arg2;
    register uint64_t reg_a3 asm("a3") = arg3;
    register uint64_t reg_a6 asm("a6") = fid;
    register uint64_t reg_a7 asm("a7") = eid;
    asm volatile("ecall"
                 : "+r"(reg_a0), "+r"(reg_a1), "+r"(reg_a2), "+r"(reg_a3)
                 : "r"(reg_a6), "r"(reg_a7)
                 : "memory");
    SbiRet ret = {reg_a0, reg_a1};
    return ret;
}

/// @brief Probe the RFENCE extension once (base EID 0x10, FID 3).
bool rfence_usable() {
    if (__atomic_load_n(&s_rfence_override, __ATOMIC_RELAXED) >= 0) {
        return __atomic_load_n(&s_rfence_override, __ATOMIC_RELAXED) > 0;
    }
    if (__atomic_load_n(&s_rfence_present, __ATOMIC_RELAXED) < 0) {
        SbiRet probe = sbi_call3(SBI_EID_BASE, SBI_BASE_PROBE_EXTENSION,
                                 SBI_EID_RFENCE);
        const int64_t present =
            (probe.error == 0 && probe.value != 0U) ? 1 : 0;
        __atomic_store_n(&s_rfence_present, present, __ATOMIC_RELAXED);
    }
    return __atomic_load_n(&s_rfence_present, __ATOMIC_RELAXED) > 0;
}

} // namespace

namespace kernel::smp {

/// @brief Force the RFENCE presence answer for tests (issue #389).
/// @param present Nonzero pretends RFENCE present, zero forces the
///        S-soft fallback path (mirrors `sbi_probe_extension`).
void set_sbi_rfence_for_test(bool present) {
    __atomic_store_n(&s_rfence_override, present ? 1 : 0, __ATOMIC_RELAXED);
}

/// @brief Clear the RFENCE test override (restore probed behavior).
void clear_sbi_rfence_for_test() {
    __atomic_store_n(&s_rfence_override, -1, __ATOMIC_RELAXED);
}

bool rfence_tlb_shootdown_full(uint64_t va, bool all) noexcept {
    if (!rfence_usable())
        return false;
    const uint64_t up_count = static_cast<uint64_t>(ap_count());
    uint64_t mask = 0;
    for (uint64_t cpu = 0; cpu <= up_count; ++cpu) {
        if (cpu >= CONFIG_MAX_CPUS)
            break;
        const uint64_t hart = cpu_hart(static_cast<uint8_t>(cpu));
        if (hart >= 64U)
            return false; // never pass the ~0 sentinel to SBI
        mask |= (1ULL << hart);
    }
    asm volatile("fence iorw, iorw" ::: "memory");
    const uint64_t start = all ? 0U : va;
    const uint64_t size = all ? 0U : arch::PAGE_SIZE;
    SbiRet ret = sbi_call4(SBI_EID_RFENCE, SBI_RFENCE_SFENCE_VMA, mask, 0U,
                           start, size);
    if (ret.error == 0U) {
        note_shootdown_applied();
        return true;
    }
    note_shootdown_send_failure();
    return false;
}

} // namespace kernel::smp

namespace kernel {

bool VMM::smp_tlb_shootdown_hook(uint64_t va, uint16_t context_id, bool all,
                                 bool acknowledged) noexcept {
    (void)context_id;
    if (acknowledged) {
        return smp_shootdown_ack_impl(va, context_id, all);
    }
    // Pre-gate the parked harts cannot drain: local was already flushed.
    if (!kernel::smp::scheduler_started()) {
        return true;
    }
    const uint64_t up_count =
        static_cast<uint64_t>(kernel::smp::ap_count());
    if (up_count == 0U) {
        return true;
    }
    if (kernel::smp::rfence_tlb_shootdown_full(va, all)) {
        return true;
    }
    for (uint64_t cpu = 0; cpu <= up_count; ++cpu) {
        if (cpu >= CONFIG_MAX_CPUS) {
            break;
        }
        if (all) {
            if (!kernel::smp::request_full_fence(cpu)) {
                kernel::smp::note_shootdown_send_failure();
            }
        } else {
            if (!kernel::smp::queue_shootdown(cpu, va)) {
                if (kernel::smp::flush_shootdowns(cpu) == 0U) {
                    kernel::smp::note_shootdown_send_failure();
                }
                kernel::smp::queue_shootdown(cpu, va);
            }
            if (kernel::smp::flush_shootdowns(cpu) == 0U) {
                kernel::smp::note_shootdown_send_failure();
            }
        }
    }
    return true;
}

} // namespace kernel
