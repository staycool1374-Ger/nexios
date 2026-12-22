#pragma once

#include <types.hpp>
#include <kernel/nexios_config.h>
#include <kernel/arch/apply_gate_vectors.hpp>
#include <kernel/arch/msr.hpp>

namespace arch {

/// @brief x86_64 APIC driver — Local APIC (xAPIC + x2APIC), I/O APIC, timer.
class APIC {
public:
    /// @brief Initialise the local APIC (x2APIC MSR or xAPIC MMIO).
    /// @return true if APIC was successfully enabled.
    static bool init();

    /// @brief Send End-Of-Interrupt (no-op if APIC not initialised).
    static void eoi();

    /// @brief Whether the APIC was successfully initialised.
    static bool is_enabled() { return enabled_; }

    /// @brief Whether the APIC timer (TSC-deadline or periodic) is active.
    static bool is_timer_active() { return timer_active_; }

    /// @brief Initialise the APIC timer.
    /// @param frequency_hz Desired tick frequency in Hz.
    static void timer_init(uint32_t frequency_hz);

    /// @brief Start the APIC timer (call after timer_init).
    static void timer_start();

    /// @brief Stop the APIC timer.
    static void timer_stop();

    /// @brief Program the APIC timer to fire once after `ns` nanoseconds.
    /// Uses TSC-deadline MSR when available; falls back to one-shot bus-clock
    /// mode.  The interrupt is delivered at APIC_TIMER_VECTOR.
    /// @param ns  Delay in nanoseconds (0 = no-op).
    static void set_timer_oneshot(uint64_t ns);

    /// @brief Program the APIC timer to fire every `ns` nanoseconds.
    /// In TSC-deadline mode the ISR re-arms at `periodic_ns_`; in periodic
    /// bus-clock mode the hardware auto-re-arms.
    /// @param ns  Period in nanoseconds (0 = stop timer).
    static void set_timer_periodic(uint64_t ns);

    /// @brief Read the current APIC timer count.
    static uint32_t timer_current_count();

    /// @brief Whether CPU+APIC support TSC-deadline mode (issue #16).
    /// Valid after init() probed CPUID leaf 1 (ECX bit 24).
    /// @return true when TSC-deadline mode is available.
    static bool has_tsc_deadline() { return tsc_deadline_supported_ != 0; }

    /// @brief Arm a one-shot TSC deadline (issue #16; timer-wheel use).
    /// Fail-closed: false when the APIC is off, ns is 0, or TSC-deadline
    /// mode is unavailable. Steals the LAPIC timer: the caller must
    /// re-arm the periodic tick (timer_init + timer_start at the boot
    /// rate) after expiry.
    /// @param ns Delay in nanoseconds (0 = no-op, returns false).
    /// @return true when the deadline was armed.
    static bool arm_deadline(uint64_t ns);

    /// @brief Check whether the CPU supports an APIC.
    static bool is_apic_supported();

    // ─── TPR-based interrupt prioritization (issue #26) ───────────────────
    // TPR classes are vector-priority bands (class = vector bits 7:4);
    // an external interrupt is delivered iff its class exceeds the TPR
    // class.  The tick (0xE0) and SCHED IPI (0xEC) are class 0xE, above
    // every raised class, so they are never maskable (INV-TPR5).
    static constexpr uint8_t TPR_CLASS_ACCEPT_ALL = 0x00;
    static constexpr uint8_t TPR_CLASS_PIC        = 0x30;
    static constexpr uint8_t TPR_CLASS_IPC        = 0x70;
    static constexpr uint8_t TPR_CLASS_SCHED      = 0xD0;
    static constexpr uint8_t TPR_CLASS_MAX        = TPR_CLASS_SCHED;

    /// @brief Program a TPR class (sub-class bits forced to 0).
    /// No-op when the LAPIC is off.  See docs/specs/apic-tpr.md §3.4.
    /// @param cls Class byte (only bits 7:4 used).
    /// @return false when cls exceeds TPR_CLASS_MAX (fail-closed).
    static bool set_tpr_class(uint8_t cls);
    /// @brief Read the current hardware TPR class (ACCEPT_ALL when off).
    static uint8_t get_tpr_class();
    /// @brief Read the PPR (diagnostic only; never mutates TPR).
    static uint8_t get_ppr();
    /// @brief Raise toward cls; writes only when cls exceeds current.
    static void tpr_raise(uint8_t cls);
    /// @brief Lower toward cls; writes only when cls is below current.
    static void tpr_restore(uint8_t cls);

    /// @brief Read this CPU's LAPIC ID (bits 24-31 of the ID register).
    /// @return LAPIC ID, or 0 if the APIC is not initialised.
    static uint32_t lapic_id();

    /// @brief IPI delivery modes for send_ipi (issue #25, Phase B2).
    enum class IpiMode : uint8_t {
        INIT_ASSERT,   ///< INIT, level assert (AP reset vector arm).
        INIT_DEASSERT, ///< INIT, level deassert (completes the INIT pulse).
        SIPI,          ///< Startup IPI — vector byte is the 4 KiB page index.
        FIXED,         ///< Fixed delivery — vector runs the IDT handler.
    };

    /// @brief Send an inter-processor interrupt to a LAPIC.
    /// INIT/SIPI drive AP bring-up; FIXED targets a running CPU's IDT.
    /// @param lapic_id Destination LAPIC ID (8-bit xAPIC, 32-bit x2APIC).
    /// @param vector   Vector byte (SIPI page index / FIXED IDT vector).
    /// @param mode     Delivery mode.
    /// @return true when the local APIC accepted the command
    ///         (delivery-status clear within the bounded poll).
    static bool send_ipi(uint32_t lapic_id, uint8_t vector, IpiMode mode);

    /// @brief Enable only the LOCAL APIC on an application processor.
    /// Programs SVR + masked LVTs + TPR 0 (the BSP-owned I/O APIC routing
    /// is left untouched).  Called by ap_main on each woken AP.
    static void init_ap();

    /// @brief Map APIC/I/O-APIC MMIO pages via VMM.
    /// Must be called after VMM::init() but before APIC::init().
    static bool map_mmio();

    /// @brief Mask or unmask a legacy IRQ in the I/O APIC.
    /// @param irq  Legacy IRQ number (0-15).
    /// @param mask true = mask, false = unmask.
    /// Read-modify-write: only the mask bit changes, vector/dest/
    /// trigger/polarity programmed by firmware or init are preserved
    /// (issue #47 step-b2 — a full rewrite would force edge-triggered
    /// delivery and lose level-held device IRQs asserted across the
    /// masked window).
    static void mask_irq(uint8_t irq, bool mask);

    /// @brief Raw low dword of the legacy IRQ's I/O APIC redirection
    /// entry (issue #47 step-b2: save/restore for PD-owned delivery).
    /// @return entry value, or 0 when the APIC is off or @p irq is out
    ///         of range.
    static uint32_t ioapic_entry(uint8_t irq);

    /// @brief Raw low-dword write of the legacy IRQ's I/O APIC entry
    /// (issue #47 step-b2; no-op when the APIC is off or out of range).
    static void ioapic_write_entry(uint8_t irq, uint32_t low);

    /// @brief True when the legacy IRQ's I/O APIC entry is masked
    /// (issue #47 step-b2: was-masked tracking for PD-owned delivery).
    /// False when the APIC is off (PIC mode needs no IOAPIC tracking)
    /// or @p irq is out of range.
    static bool ioapic_masked(uint8_t irq);

    // Issue #26: moved 64 -> 0xE0 so the tick sits above every TPR class
    // (class 0xE > TPR_CLASS_MAX 0xD0 — unmaskable, INV-TPR5).
    // §1 frozen (ABI v1, issue #67); allocator + claim reject.
    static constexpr uint8_t APIC_TIMER_VECTOR = static_cast<uint8_t>(
        arch::apply_gate::X86_APIC_TIMER_VECTOR);
    /// @brief Cross-CPU scheduler wake vector (issue #25 C1): a FIXED IPI
    ///        telling the target CPU to drain its wake mailbox and arm its
    ///        reschedule flag.  Free (timer 0xE0, syscall 0x80, self-test
    ///        0xEF, spurious 0xFF).  §1 frozen (ABI v1, issue #67).
    static constexpr uint8_t SCHED_VECTOR = 0xEC;
    /// @brief Batched TLB-shootdown delivery vector (issue #159): a FIXED
    ///        IPI telling the target CPU to apply its shootdown batch
    ///        slot.  Free (0x71 TPR probe, 0x72 batch probe, 0xE0 timer,
    ///        0x80 syscall, 0xEF self-test, 0xEC sched, 0xFF spurious).
    ///        §1 frozen (ABI v1, issue #67); 0x71 TPR probe / 0x72 batch
    ///        probe are test-only (test_ipi_batching/test_apic_tpr).
    static constexpr uint8_t SHOOTDOWN_BATCH_VECTOR = 0x73;
    /// @brief Self-triggered deferred-switch apply vector (M3, F3/Q3):
    ///        a FIXED self-IPI (ICR destination-shorthand = self) that
    ///        traps into the depth-2 nested-apply path (isr_stubs.asm
    ///        allowlist).  Unregistered C++ handler by design: the vector
    ///        exists only to take the trap; IDT::handle_interrupt no-ops.
    ///        Free (class 0xE, alongside 0xE0/0xEC; above TPR_CLASS_MAX).
    static constexpr uint8_t SCHED_APPLY_VECTOR = static_cast<uint8_t>(
        arch::apply_gate::X86_SCHED_APPLY_VECTOR);
    /// @brief Send a self-IPI (M3 apply trigger): ICR destination
    ///        shorthand = self (bits 18-19 = 01), FIXED delivery.
    ///        Bounded delivery-status poll like send_ipi; loss degrades
    ///        to the tick path (at-most-once, never retried here).
    static void send_self_ipi(uint8_t vector);

private:
    // ─── MMIO base addresses ──────────────────────────────────────────────
    static constexpr uint32_t LAPIC_PHYS      = 0xFEE00000;
    static constexpr uint32_t IOAPIC_PHYS     = 0xFEC00000;

    // ─── Local APIC register offsets ──────────────────────────────────────
    static constexpr uint32_t REG_ID           = 0x020;
    static constexpr uint32_t REG_VERSION      = 0x030;
    static constexpr uint32_t REG_TPR          = 0x080;
    static constexpr uint32_t REG_APR          = 0x090;
    static constexpr uint32_t REG_PPR          = 0x0A0;
    static constexpr uint32_t REG_EOI          = 0x0B0;
    static constexpr uint32_t REG_LDR          = 0x0D0;
    static constexpr uint32_t REG_DFR          = 0x0E0;
    static constexpr uint32_t REG_SPURIOUS     = 0x0F0;
    static constexpr uint32_t REG_ESR          = 0x280;
    static constexpr uint32_t REG_ICR_LOW      = 0x300;
    static constexpr uint32_t REG_ICR_HIGH     = 0x310;
    static constexpr uint32_t REG_LVT_TIMER    = 0x320;
    static constexpr uint32_t REG_LVT_THERMAL  = 0x330;
    static constexpr uint32_t REG_LVT_PERFMON  = 0x340;
    static constexpr uint32_t REG_LVT_LINT0    = 0x350;
    static constexpr uint32_t REG_LVT_LINT1    = 0x360;
    static constexpr uint32_t REG_LVT_ERROR    = 0x370;
    static constexpr uint32_t REG_TIMER_DIVIDE = 0x3E0;
    static constexpr uint32_t REG_TIMER_INITCNT = 0x380;
    static constexpr uint32_t REG_TIMER_CURCNT = 0x390;

    // ─── I/O APIC registers ───────────────────────────────────────────────
    static constexpr uint32_t IOAPIC_REGSEL = 0x00;
    static constexpr uint32_t IOAPIC_DATA   = 0x10;
    static constexpr uint32_t IOAPIC_ID     = 0x00;
    static constexpr uint32_t IOAPIC_VER    = 0x01;
    static constexpr uint32_t IOAPIC_REDIR  = 0x10;

    // ─── MSR addresses ────────────────────────────────────────────────────
    static constexpr uint32_t MSR_APIC_BASE    = 0x1B;
    static constexpr uint32_t MSR_TSC_DEADLINE = 0x6E0;

    // ─── Bit flags ────────────────────────────────────────────────────────
    static constexpr uint32_t APIC_BASE_ENABLE  = 0x800;
    static constexpr uint32_t APIC_BASE_X2APIC  = 0x400;
    static constexpr uint32_t LVT_MASKED        = 0x10000;
    static constexpr uint32_t LVT_TIMER_PERIODIC = 0x20000;
    static constexpr uint32_t LVT_TIMER_TSCDEADLINE = 0x40000;
    static constexpr uint32_t SPURIOUS_ENABLE   = 0x100;
    static constexpr uint32_t SPURIOUS_VECTOR   = 0xFF;
    static constexpr uint32_t TIMER_DIVIDE_1    = 0x0B;
    static constexpr uint32_t IOAPIC_MASKED     = 0x10000;

    // ─── Access mode ──────────────────────────────────────────────────────
    enum Mode { MODE_NONE, MODE_X2, MODE_XAPIC };
    static Mode mode_;
    // NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
    static bool enabled_;
    // NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
    static bool timer_active_;
    // NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
    static uint64_t timer_tsc_delta_;
    // NOLINTNEXTLINE(bugprone-dynamic-static-initializers)
    static uint64_t periodic_ns_;
    static uint32_t bus_freq_hz_;
    static uint32_t tsc_deadline_supported_;

    static void x2_write(uint32_t off, uint32_t v);
    static uint32_t x2_read(uint32_t off);
    /// @brief Mode-gated LAPIC register write (x2APIC MSR else xAPIC MMIO).
    static void reg_wr(uint32_t off, uint32_t v);
    /// @brief Mode-gated LAPIC register read (x2APIC MSR else xAPIC MMIO).
    static uint32_t reg_rd(uint32_t off);
    static void ioapic_write(uint32_t reg_sel, uint32_t v);
    static uint32_t ioapic_read(uint32_t reg_sel);
    static void ioapic_redirect(uint8_t irq, uint8_t vector, bool mask);
    static uint32_t calibrate_bus_hz();
    /// @brief Program SVR + masked LVTs + ESR clear + TPR 0 on the LOCAL
    ///        APIC (shared by init() and init_ap(); never touches I/O APIC).
    static void enable_local();
};

} // namespace arch
