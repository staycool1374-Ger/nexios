#include <kernel/arch/interrupt_controller.hpp>
#include <kernel/arch/apply_gate_vectors.hpp>
#include <kernel/irq_delivery.hpp>
#include <kernel/arch/hal/io.hpp>
#include <kernel/arch/idt.hpp>
#include <kernel/arch/riscv64/hal/plic.hpp>
#include <kernel/arch/riscv64/hal/smp.hpp>
#include <kernel/arch/hal/irq_storm.hpp>
#include <kernel/arch/timer.hpp>
#include <kernel/log/dmesg.hpp>
#include <kernel/task/scheduler.hpp>
#include <kernel/task/task.hpp>
#include <kernel/task/scheduler_integrity.hpp>
#include <kernel/core/global_state.hpp>
#include <kernel/debug/debug_stop.hpp>
#include <kernel/debug/crash_dump.hpp>
#include <kernel/ipc/pager_registry.hpp>
#include <kernel/arch/irq_guard.hpp>
#include <signal.hpp>

namespace arch {

/// @brief BOOT_ONLY latch: init() programs hardware exactly once.
static bool g_plic_initialized = false;
/// @brief Last claimed INTID (diagnostic; completion is trap-owned).
/// Sentinel ~0ULL = none yet: no valid INTID ever equals it.
static uint64_t g_last_acked = ~0ULL;
/// @brief Spurious claims (claim == 0, diagnostic).
static uint64_t g_spurious_count = 0;
/// @brief Per-tick same-INTID storm limiter (never fed the timer INTID).
static IrqStormLimiter g_storm{};

/// @brief S-mode interrupt-enable bits owned by this controller (sie CSR).
///        Named (no raw shifts at use sites — audit S3, #641): SSIP is the
///        M3 direct-switch self-IPI line (rv64 counterpart of x86 APIC
///        self-IPI / aarch64 SGI); SEIE is the PLIC external line.
static constexpr uint64_t kSieSsip = 1ULL << 1U;
static constexpr uint64_t kSieSeie = 1ULL << 9U;

/// @brief F8 #561 arch gate: observe + trip-count in one call (the counter
/// increment that used to be a separate caller-side note_masked() now runs
/// inside, before the controller mask write — no ordering dependency, so the
/// substitution is behavior-identical to the pre-F8 sequence).
bool storm_gate(uint64_t intid, uint64_t now_tick) {
    if (!g_storm.observe(intid, now_tick)) {
        return false;
    }
    g_storm.note_masked();
    return true;
}

/// @brief F8 #561 effective mask: the PLIC source (fail-closed no-op for
/// source 0 / out-of-window sources).
void storm_mask_line(uint8_t vector) {
    if (vector == 0 || vector >= PLIC_MAX_SOURCES) {
        return;
    }
    ArchInterruptController::mask(vector);
}

/// @brief F8 #561 trip-count accessor.
uint64_t storm_trips() { return g_storm.masked_count(); }

/// @brief F8 #561 burst-state reset (test isolation; trips_ monotonic).
void storm_reset() { g_storm.reset(); }

void ArchInterruptController::init() {
    if (g_plic_initialized) {
        return;
    }
    // S-mode context 1 (hart 0): threshold 0, priorities, enable words.
    // Priority 0 = never interrupt; lines stay disabled here — drivers
    // enable their own IRQ when their IDT handler is registered (no
    // unsolicited delivery).
    *reinterpret_cast<volatile uint32_t *>(PLIC_THRESHOLD_S) = 0;
    for (uint32_t irq = 1; irq < PLIC_MAX_SOURCES; ++irq) {
        plic_set_priority(irq, 1);
    }
    for (uint32_t w = 0; w < 3; ++w) {
        *reinterpret_cast<volatile uint32_t *>(PLIC_ENABLE_S + w * 4) = 0;
    }
    asm volatile("fence iorw, iorw" : : : "memory");
    // Issue #641 (M3 direct-switch fast path): enable the S-mode software
    // interrupt line alongside the PLIC line.  sched_apply_trigger() pends
    // SSIP (csrs sip bit 1); without sie.SSIE the self-IPI can never trap
    // on the BSP (only AP bringup set it) and every direct-switch arm
    // degrades to the next timer tick.  The code==1 trap path clears SSIP
    // first (level-like) and fans out via the per-hart mailbox; an empty
    // mailbox is an immediate no-op return, so firmware/spurious SSIPs
    // are harmless.  Single RMW covering both lines: no wholesale sie
    // write exists anywhere (timer/AP paths are read-modify-write), so
    // the bit survives re-init.
    asm volatile("csrs sie, %0" : : "r"(kSieSsip | kSieSeie) : "memory");
    g_plic_initialized = true;
}

void ArchInterruptController::eoi(uint8_t vector) {
    // No-op by design (issue #349): completion is owned by
    // handle_plic_trap (claim+complete pair). A second complete of the
    // same INTID would corrupt PLIC state, so independent EOI callers
    // must not write PLIC_CLAIM_S here. Track the ack for diagnostics.
    (void)vector;
    g_last_acked = vector;
}

/// @brief Valid IRQ window: S-context words 0-2 cover sources 0-95.
/// Lines >= 96 have no defined register and must not touch MMIO.
inline constexpr uint32_t PLIC_MAX_IRQ = PLIC_MAX_SOURCES;

void ArchInterruptController::mask(uint8_t irq) {
    if (irq >= PLIC_MAX_IRQ) {
        return;
    }
    // RMW under IrqGuard: a thread-context mask must not interleave with
    // an ISR storm-mask write to the same word (INV/CONC).
    arch::IrqGuard irq_guard{};
    auto *enable = reinterpret_cast<volatile uint32_t *>(PLIC_ENABLE_S);
    enable[irq / 32] &= ~(1U << (irq % 32));
    asm volatile("fence iorw, iorw" : : : "memory");
}

void ArchInterruptController::unmask(uint8_t irq) {
    if (irq >= PLIC_MAX_IRQ) {
        return;
    }
    arch::IrqGuard irq_guard{};
    auto *enable = reinterpret_cast<volatile uint32_t *>(PLIC_ENABLE_S);
    enable[irq / 32] |= (1U << (irq % 32));
    asm volatile("fence iorw, iorw" : : : "memory");
}

IrqState ArchInterruptController::snapshot() {
    IrqState s{};
    s.plic_threshold =
        *reinterpret_cast<volatile uint32_t *>(PLIC_THRESHOLD_S);
    auto *enable = reinterpret_cast<volatile uint32_t *>(PLIC_ENABLE_S);
    s.plic_enable_first = enable[0];
    s.plic_enable_hi[0] = enable[1];
    s.plic_enable_hi[1] = enable[2];
    return s;
}

void ArchInterruptController::restore(const IrqState &state) {
    *reinterpret_cast<volatile uint32_t *>(PLIC_THRESHOLD_S) =
        state.plic_threshold;
    auto *enable = reinterpret_cast<volatile uint32_t *>(PLIC_ENABLE_S);
    enable[0] = state.plic_enable_first;
    enable[1] = state.plic_enable_hi[0];
    enable[2] = state.plic_enable_hi[1];
    asm volatile("fence iorw, iorw" : : : "memory");
}

uint16_t ArchInterruptController::max_vector() {
    return static_cast<uint16_t>(PLIC_MAX_SOURCES - 1);
}

bool ArchInterruptController::line_enabled(uint8_t irq) {
    if (irq == 0 || irq >= PLIC_MAX_IRQ) {
        return false;
    }
    auto *enable = reinterpret_cast<volatile uint32_t *>(PLIC_ENABLE_S);
    return (enable[irq / 32] & (1U << (irq % 32))) != 0;
}

extern "C" void handle_plic_trap(uint64_t scause, uint64_t sepc,
                                 uint64_t *regs) {
    (void)regs;
    if (scause & (1ULL << 63)) {
        uint64_t code = scause & ~(1ULL << 63);
        if (code == arch::apply_gate::RV64_SSIP_CAUSE) {
            // S-mode software interrupt (issue #351 slice-3): the IPI
            // channel.  Clear SSIP FIRST (level-like until cleared — an
            // early return would refire immediately), then fan out via
            // the per-hart mailbox (reschedule / shootdown / loopback).
            asm volatile("csrc sip, %0" : : "r"(1ULL << 1U) : "memory");
            kernel::smp::handle_sswi_ipi();
        } else if (code == arch::apply_gate::RV64_S_TIMER_CAUSE) {
            IDT::handle_interrupt(
                static_cast<uint64_t>(InterruptVector::TIMER), 0, sepc);
        } else if (code == 9) {
            uint32_t intid = plic_claim_s();
            if (intid == 0) {
                // Spurious claim: no pending source, nothing to complete.
                ++g_spurious_count;
                return;
            }
            if (intid >= PLIC_MAX_SOURCES) {
                // Out-of-window source: fail closed (complete + return,
                // never dispatch).
                plic_complete_s(intid);
                return;
            }
            // F8 #561: same object, same counter as before; observe+note now
            // happen inside storm_gate (before the mask write — immaterial).
            if (arch::storm_gate(intid, arch::Timer::ticks())) {
                arch::storm_mask_line(static_cast<uint8_t>(intid));
                kernel::log::dmesg_push_sev(
                    kernel::log::ErrorSubsystem::BASE,
                    kernel::log::kDmesgBase_BASE + 64,
                    kernel::log::LogSeverity::ERROR,
                    "irq storm masked", intid);
            } else {
                // User-space delivery (issue #354): a consumed vector skips
                // the generic handler; plic_complete_s stays single-choked
                // at the tail below.
                if (!kernel::IrqDelivery::isr_entry(
                        static_cast<uint8_t>(intid))) {
                    IDT::handle_interrupt(intid, 0, sepc);
                }
            }
            g_last_acked = intid;
            plic_complete_s(intid);
        }
    }
}

/// @brief S-mode kernel-fault handler (issue #308 first-chance path):
///        raw register frame over SBI console transport, then halt - no
///        Logger formatting (Logger may be the casualty), no recovery, no
///        SBI shutdown (preserves post-mortem). Transport stays raw SBI
///        console_putchar (a7=1), extended with SP + SATP.
extern "C" void handle_kernel_exception(uint64_t sepc, uint64_t scause,
                                        uint64_t stval, uint64_t sp) {
    auto frame = kernel::debug::make_riscv_frame(scause, sepc, stval, sp,
                                                 arch::read_satp());
    kernel::debug::first_chance_halt(frame);
}

/// @brief Latched last U-mode fault CSRs for test readback.
static uint64_t g_last_u_scause = 0;
static uint64_t g_last_u_stval = 0;
static uint64_t g_last_u_sepc = 0;

/// @brief Terminate a U-mode faulting task (issue #206 M2, mirrors
///        aarch64_el0_fault_handler). Runs IRQ-masked from the trap entry;
///        must not re-enable IRQs and must NOT call Scheduler::terminate
///        (ISR-unsafe) — marks TERMINATED, wakes a waitpid parent, and arms
///        the deferred switch via switch_away_from_terminating. The asm
///        return path applies the pending switch. Parks only when there is
///        no live user task to kill.
/// @param frame Trap save area (OFF_* layout: SEPC=idx31, SCAUSE=idx33,
///        STVAL=idx34).
/// @return Disposition for the asm epilogue (issue #513): 0 = resume this
///        frame (sepc rewritten by the caller), 1 = switch-or-park (never
///        resume this frame). Both the debugger-park path and the terminate
///        path return 1: neither rewrites frame[31], and both arm a
///        switch-away whose apply the epilogue performs (or parks when no
///        arm exists). Resuming a faulting frame here re-traps unconditionally.
extern "C" uint64_t riscv64_u_fault_handler(uint64_t *frame) {
    uint64_t sepc = frame[31];
    uint64_t scause = frame[33];
    uint64_t stval = frame[34];
    g_last_u_scause = scause;
    g_last_u_stval = stval;
    g_last_u_sepc = sepc;
    kernel::TaskControlBlock *t = kernel::Scheduler::current_task();
    if (t != nullptr && kernel::TaskControlBlock::is_valid(t) &&
        t->state != kernel::TaskState::TERMINATED) {
        // Issue #226: debugger stop routing (spec §4). scause 3
        // (breakpoint: ebreak/c.ebreak, incl. emulated-step temps) reports
        // a breakpoint at sepc (the router consumes temps into STEP);
        // other causes report a fault with stval. Attached targets park;
        // unattached keep the terminate path below.
        if (__atomic_load_n(&t->debugger_id, __ATOMIC_ACQUIRE) != 0) {
            uint64_t stop_kind = static_cast<uint64_t>(
                kernel::debug::StopKind::FAULT);
            // stval carries the fault address only for address faults
            // (misaligned/page faults); illegal instructions leave it
            // zero — report the trap pc then (mirrors x86 rip/aarch64
            // ELR for non-address faults).
            uint64_t stop_addr = (stval != 0) ? stval : sepc;
            if (scause == 3) {
                stop_kind = static_cast<uint64_t>(
                    kernel::debug::StopKind::BREAKPOINT);
                stop_addr = sepc;
            }
            if (kernel::debug::debug_route_fault(*t, stop_kind, scause,
                                                 stop_addr)) {
                // Debugger parked the target and armed the switch-away:
                // the faulting sepc is untouched, so the epilogue must
                // apply the arm (or park), never resume this frame.
                return 1;
            }
        }
        // Issue #523: user-mode page-fault delegation to a designated pager
        // (mirrors the x86 #PF arm and the aarch64 EL0 arm). The classifier
        // runs BEFORE the SIGSEGV kill below; a delegated client blocks
        // inside delegate_fault and the asm epilogue switches away with the
        // trap frame preserved for retry. Whitelist-only scause decode:
        // 13 (load page fault) / 15 (store/AMO page fault). Instruction
        // page faults (12), misaligned, illegal-instruction and S-mode
        // traps fall through to the existing kill (the classifier's F6
        // rejects instruction fetches the same way). No registration ->
        // delegate returns false -> kill path byte-identical.
        if (scause == 13 || scause == 15) {
            // x86 #PF code shape: P=0 (not-present), W=(store?1:0),
            // U/S=1 (U-mode fault), RSVD=0, I/D=0 (data).
            const uint64_t pf_code =
                ((scause == 15) ? (1ULL << 1) : 0ULL) | (1ULL << 2);
            if (kernel::ipc::PagerRegistry::delegate_fault(*t, pf_code,
                                                           frame, stval)) {
                return 1;
            }
        }
        // Issue #523: full trap-safe termination (dequeue + join-note +
        // zombie release) so the drain reaps the corpse; the deferred
        // switch below stays the trap-safe mechanism.  Refusal is
        // impossible here (task == current) — the switch runs regardless.
        const auto trap_term_err =
            kernel::Scheduler::terminate_err_from_trap(
                *t, static_cast<uint64_t>(
                        -static_cast<int64_t>(kernel::Signal::SIGSEGV)));
        (void)trap_term_err;
        kernel::Scheduler::switch_away_from_terminating(*t);
        return 1;
    }
    for (;;) {
        arch::pause();
    }
    // Unreachable: the loop above spins IRQ-masked until reset. Return the
    // switch-or-park disposition so the epilogue gate parks if ever reached.
    return 1;
}

/// @brief Post-mortem readback of the last latched U-mode fault (tests).
extern "C" uint64_t riscv64_last_u_scause() { return g_last_u_scause; }
extern "C" uint64_t riscv64_last_u_stval() { return g_last_u_stval; }
extern "C" uint64_t riscv64_last_u_sepc() { return g_last_u_sepc; }

/// @brief SPP-gated exception dispatch (issue #206 M2). U-mode (SPP==0)
///        faults terminate the task; S-mode faults keep the SBI-dump +
///        panic path (kernel bug).
/// @param frame Trap save area base (sp).
/// @param sstatus Live sstatus (SPP bit 8 discriminates).
/// @return Disposition for the asm epilogue (issue #513): 0 = resume this
///        frame (only the uaccess-recovery branch, which rewrites
///        frame[31] itself — the epilogue must sret verbatim: no sepc
///        bump, no syscall), 1 = switch-or-park (fault handled, never
///        resume the faulting frame).
extern "C" uint64_t riscv64_exception_dispatch(uint64_t *frame,
                                               uint64_t sstatus) {
    // Fault recovery for safe_copy_from/to_user (mirrors x86
    // kernel.cpp:1669): while a guarded copy runs, ANY fault redirects
    // SEPC to the recovery label so the copy returns false instead of
    // panicking (S-mode) or terminating (U-mode) the task. Checked first:
    // copies execute in S-mode task context. frame[31] carries the
    // recovery address on return, so the epilogue resumes it verbatim.
    if (kernel::g_user_access_recover_ip != 0) {
        frame[31] = kernel::g_user_access_recover_ip; // OFF_SEPC slot
        kernel::g_user_access_recover_ip = 0;
        return 0;
    }
    if ((sstatus & (1ULL << 8)) == 0) {
        // Issue #513 2.11: validate the attribution BEFORE any kill
        // decision. A frame owned by another task's stack (or no task)
        // with a mismatched live root means the published current is
        // stale — killing it would murder an innocent task (the face-A
        // signature: harness killed for the PD's frame). On PARK no live
        // task could be attributed: return 1 with no arm and the
        // epilogue gate parks instead of resuming. Otherwise the trip
        // repaired current to the faulting task: kill it here with the
        // discard save target (the live RSP may belong to a victim
        // stack — never publish it as the dead task's resume point),
        // matching the native kill below.
        const auto owner = kernel::sched_verify::validate_trap_frame(
            reinterpret_cast<uint64_t>(frame), "rv64-u");
        if (owner.foreign || owner.unresolved) {
            using kernel::sched_verify::TrapOwnerDisposition;
            if (kernel::sched_verify::trap_owner_trip(
                    owner, frame[31], frame[33], frame[34],
                    reinterpret_cast<uint64_t>(frame),
                    kernel::gs::TRAP_OWNER_SITE_RV64_U) ==
                TrapOwnerDisposition::PARK) {
                return 1;
            }
            auto *t = kernel::Scheduler::current_task();
            // Issue #523: full trap-safe termination (dequeue + join-note +
            // zombie release) so the drain reaps the corpse; the discard
            // switch below stays the trap-safe mechanism.  Refusal is
            // impossible here (task == current) — the switch runs regardless.
            const auto trap_term_err =
                kernel::Scheduler::terminate_err_from_trap(
                    *t, static_cast<uint64_t>(-static_cast<int64_t>(
                            kernel::Signal::SIGSEGV)));
            (void)trap_term_err;
            kernel::Scheduler::switch_away_from_terminating_discard(*t);
            return 1;
        }
        return riscv64_u_fault_handler(frame);
    }
    handle_kernel_exception(frame[31], frame[33], frame[34], frame[1]);
    // handle_kernel_exception halts (first-chance dump + park); the
    // switch-or-park disposition satisfies the contract if ever reached.
    return 1;
}

} // namespace arch
