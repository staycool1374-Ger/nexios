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

/// @file gcov_handler.hpp
/// @brief Dynamic function-level coverage — executed-function table and the
/// framed serial dump consumed by tools/coverage_report.py (issue #122).

#pragma once

#include <types.hpp>

extern "C" {

/// @brief Serialise the executed-function set over COM1 (Phase B).
/// Emits a framed, checksummed record (see docs/specs/coverage.md).
/// Safe to call with interrupts disabled; never blocks unbounded.
void gcov_flush_to_serial();

/// @brief Serialise every translation unit's gcov profile over COM1 (Phase A,
/// issue #123).  Emits one "GCOV:<len>:<filename>\n<payload>" record per
/// instrumented translation unit, framed by @@GCDABEGIN@@/@@GCDAEND@@.
/// Only provided in the -fprofile-arcs build; safe with interrupts disabled.
void gcov_line_dump_to_serial();

/// @brief Run the linker-collected static constructor table so every
/// instrumented translation unit registers its gcov profile.  Must be called
/// before any profile data is needed; only provided in the -fprofile-arcs
/// build.  Bounded by the table's own sentinels.  NOT idempotent: the gcov
/// registration table and the gcda scratch allocator are monotonic, so run it
/// once per boot (a second call double-registers TUs).
void gcov_run_ctors();

} // extern "C"

namespace kernel {

/// @brief Result/snapshot of one serial coverage dump invocation
///        (issue #717 test seam; read via GcovHandler).
///        Validity rule: @c checksum, @c registered and @c dropped are
///        authoritative only when @c ok is true (they describe the complete
///        frame).  On an aborted dump only @c attempted, @c captured,
///        @c aborted and @c byte_count are meaningful - a partial frame has
///        a partial checksum by construction.
struct GcovFlushStatus {
    bool attempted = false;  ///< Dump body entered (gate bit was enabled).
    bool ok = false;         ///< End sentinel emitted, frame complete.
    bool aborted = false;    ///< @c attempted && !ok (abort sentinel path).
    bool captured = false;   ///< Bytes routed to a capture buffer, not COM1.
    uint32_t checksum = 0;   ///< Wire STAT checksum field (iff @c ok).
    uint32_t byte_count = 0; ///< Bytes accepted by the sink in this dump.
    uint32_t registered = 0; ///< Emitted STAT registered field (iff @c ok).
    uint32_t dropped = 0;    ///< Emitted STAT dropped field (iff @c ok).
};

/// @brief Coverage instrumentation control + serial-capture seam (issue
///        #717).  One constant-initialized singleton, no allocation.  The
///        bitmask is read/written only through relaxed atomics (the function
///        entry hook can run in IRQ context).  Capture and status are
///        single-context test state: only a test task (or the IF=0 shutdown
///        dump) touches them - never an ISR, and never reentrantly.
class GcovHandler {
  public:
    /// @brief Instrumentation regions.  Default mask ==
    ///        supported_instrument_mask(), so every path behaves exactly as
    ///        before unless a caller clears a bit.
    enum Bit : uint32_t {
        INSTRUMENT_FUNCTION_ENTRY = 1u << 0, ///< Entry hook records functions.
        INSTRUMENT_SERIAL_DUMP = 1u << 1,    ///< FUNC frame is emitted.
        INSTRUMENT_GCDA_REGISTER = 1u << 2,  ///< TUs register (gcov_init/ctors).
        INSTRUMENT_GCDA_DUMP = 1u << 3,      ///< GCDA frame is emitted.
    };

    /// @brief The singleton (constant-initialized; safe from any context).
    static GcovHandler &instance() noexcept;

    /// @brief Bits that exist in this compile configuration:
    ///        x86_64+CONFIG_GCOV_LINE -> all four; x86_64 -> entry + FUNC
    ///        dump; other arches -> entry only (the serial paths are no-op).
    static constexpr uint32_t supported_instrument_mask() noexcept {
#if defined(CONFIG_ARCH_X86_64) && defined(CONFIG_GCOV_LINE)
        return INSTRUMENT_FUNCTION_ENTRY | INSTRUMENT_SERIAL_DUMP |
               INSTRUMENT_GCDA_REGISTER | INSTRUMENT_GCDA_DUMP;
#elif defined(CONFIG_ARCH_X86_64)
        return INSTRUMENT_FUNCTION_ENTRY | INSTRUMENT_SERIAL_DUMP;
#else
        return INSTRUMENT_FUNCTION_ENTRY;
#endif
    }

    /// @brief Current mask (atomic relaxed load).
    uint32_t instrument_mask() const noexcept;
    /// @brief True when every bit in @p bit is enabled.
    bool instrument_enabled(uint32_t bit) const noexcept;
    /// @brief Set or clear @p mask bits (unsupported bits are ignored).
    /// @return The resulting mask.
    uint32_t set_instrument(uint32_t mask, bool enabled) noexcept;

    /// @brief Arm a one-shot capture of the next serial dump (FUNC or GCDA).
    ///        Disarms on @p buffer null OR @p size zero.  While armed no
    ///        COM1 port I/O happens; the dump consumes the capture on exit
    ///        (even when a gate bit skips the body).
    void capture_begin(uint8_t *buffer, size_t size) noexcept;
    /// @brief Disarm the capture (pointer/capacity cleared, length kept).
    void capture_end() noexcept;
    /// @brief True while a capture is armed.
    bool capture_active() const noexcept;
    /// @brief Bytes stored by the last capture (kept after capture_end()).
    size_t capture_length() const noexcept;
    /// @brief Sink append used by the serial writers: false when capture is
    ///        inactive or the buffer is full (full == stalled sink, so the
    ///        dump takes its abort path - never a silent truncation).
    bool capture_append(uint8_t byte) noexcept;

    /// @brief Status of the last FUNC dump (gcov_flush_to_serial).
    GcovFlushStatus last_func_flush_status() const noexcept;
    /// @brief Status of the last GCDA dump (gcov_line_dump_to_serial).
    GcovFlushStatus last_gcda_flush_status() const noexcept;
    /// @brief Restore the default mask, disarm the capture, clear lengths
    ///        and both statuses.  Used by test isolation and cleanup.
    void snapshot_reset() noexcept;

  private:
    constexpr GcovHandler() noexcept
        : instrument_mask_(supported_instrument_mask()) {}
    GcovHandler(const GcovHandler &) = delete;
    GcovHandler &operator=(const GcovHandler &) = delete;
    GcovHandler(GcovHandler &&) = delete;
    GcovHandler &operator=(GcovHandler &&) = delete;

    uint32_t instrument_mask_;
};

/// @brief Free-function bitmask API (issue #717): @p enabled true sets.
/// @return The resulting mask.
uint32_t gcov_instrument(uint32_t mask, bool enabled = true) noexcept;

/// @brief Current instrument mask.
uint32_t gcov_instrument_mask() noexcept;

} // namespace kernel
