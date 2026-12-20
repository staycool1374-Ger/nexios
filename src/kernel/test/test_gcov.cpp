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

/// @file test_gcov.cpp
/// @brief GCOV code coverage metadata tests.

#include <test.hpp>
#include <logger.hpp>
#include <kernel/arch/io.hpp>
#include <kernel/arch/timer.hpp>
#include <kernel/gcov/gcov_handler.hpp>

using namespace kernel;

namespace {

#if defined(CONFIG_ARCH_X86_64)
/// @brief Capture buffer for the FUNC dump frame (default builds emit ~54 B;
///        instrumented builds grow 9 B per registered function, so a large
///        buffer keeps the success path the common case).
constexpr size_t FLUSH_CAPTURE_SIZE = 1024;
uint8_t g_flush_capture[FLUSH_CAPTURE_SIZE];

/// @brief Bounded byte cursor over a captured dump frame.
struct FrameCursor {
    const uint8_t *data = nullptr; ///< Frame bytes.
    size_t length = 0;            ///< Valid byte count.
    size_t offset = 0;            ///< Read position.
    bool overrun = false;        ///< A read crossed @c length.
};

/// @brief Consume @p text verbatim.
/// @return false on mismatch or overrun.
bool expect_text(FrameCursor &cursor, const char *text) {
    for (size_t index = 0; text[index] != '\0'; ++index) {
        if (cursor.offset >= cursor.length) {
            cursor.overrun = true;
            return false;
        }
        if (cursor.data[cursor.offset] != static_cast<uint8_t>(text[index]))
            return false;
        ++cursor.offset;
    }
    return true;
}

/// @brief Take one little-endian byte (0 and @c overrun on exhaustion).
uint8_t take_u8(FrameCursor &cursor) {
    if (cursor.offset >= cursor.length) {
        cursor.overrun = true;
        return 0;
    }
    return cursor.data[cursor.offset++];
}

/// @brief Take one little-endian 32-bit value.
uint32_t take_u32(FrameCursor &cursor) {
    uint32_t value = 0;
    for (uint32_t shift = 0; shift < 32; shift += 8)
        value |= static_cast<uint32_t>(take_u8(cursor)) << shift;
    return value;
}

/// @brief Take one little-endian 64-bit value.
uint64_t take_u64(FrameCursor &cursor) {
    uint64_t value = 0;
    for (uint32_t shift = 0; shift < 64; shift += 8)
        value |= static_cast<uint64_t>(take_u8(cursor)) << shift;
    return value;
}
#endif // CONFIG_ARCH_X86_64

} // namespace

// Runmode: kernel
// Testidea: Verifies after kernel boot, gcov handler struct is in valid state.
// Input: Check gcov handler after init (mask, capture, statuses).
// Expect: Mask == supported mask with the entry-hook bit set, capture
//         disarmed, both flush statuses untouched.
// Depends: kernel::GcovHandler
JARVIS_TEST(gcov_handler_initialized, "PRE: none | POST: none") {
    GcovHandler &handler = GcovHandler::instance();
    JARVIS_ASSERT_EQ(GcovHandler::supported_instrument_mask(),
                     handler.instrument_mask());
    JARVIS_ASSERT((handler.instrument_mask() &
                   GcovHandler::INSTRUMENT_FUNCTION_ENTRY) != 0);
    JARVIS_ASSERT(handler.instrument_enabled(
        GcovHandler::INSTRUMENT_FUNCTION_ENTRY));
    JARVIS_ASSERT(!handler.capture_active());
    JARVIS_ASSERT(!handler.last_func_flush_status().attempted);
    JARVIS_ASSERT(!handler.last_gcda_flush_status().attempted);
#if defined(CONFIG_ARCH_X86_64)
    JARVIS_ASSERT((GcovHandler::supported_instrument_mask() &
                   GcovHandler::INSTRUMENT_SERIAL_DUMP) != 0);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Verifies calling instrument function toggles the tracking bitmask
//           and that the bit really gates the dump body.
// Input: Clear/set one bit via gcov_instrument(), read the mask; on x86 also
//        arm a capture with the SERIAL_DUMP bit cleared, then set.
// Expect: Bit cleared then set again; unsupported bits are ignored; x86:
//         skipped dump reports attempted==false with an empty, disarmed
//         capture, enabled dump reports attempted==true.
// Depends: kernel::GcovHandler, gcov_instrument, gcov_flush_to_serial
JARVIS_TEST(gcov_instrument_updates_bitmask, "PRE: none | POST: none") {
    GcovHandler &handler = GcovHandler::instance();
    handler.snapshot_reset();
    constexpr uint32_t TOGGLE_BIT = GcovHandler::INSTRUMENT_FUNCTION_ENTRY;
    constexpr uint32_t UNSUPPORTED_BIT = 1u << 31;
    const uint32_t original = gcov_instrument_mask();
    JARVIS_ASSERT((original & TOGGLE_BIT) != 0);
    const uint32_t after_clear = gcov_instrument(TOGGLE_BIT, false);
    const uint32_t cleared_read = gcov_instrument_mask();
    const uint32_t after_set = gcov_instrument(TOGGLE_BIT, true);
    const uint32_t set_read = gcov_instrument_mask();
    const uint32_t unsupported_result = gcov_instrument(UNSUPPORTED_BIT, true);
    const uint32_t unsupported_read = gcov_instrument_mask();
#if defined(CONFIG_ARCH_X86_64)
    uint8_t wiring_capture[64] = {};
    handler.set_instrument(GcovHandler::INSTRUMENT_SERIAL_DUMP, false);
    handler.capture_begin(wiring_capture, sizeof(wiring_capture));
    gcov_flush_to_serial();
    const GcovFlushStatus skipped = handler.last_func_flush_status();
    const size_t skipped_length = handler.capture_length();
    const bool skipped_armed = handler.capture_active();
    handler.set_instrument(GcovHandler::INSTRUMENT_SERIAL_DUMP, true);
    handler.capture_begin(wiring_capture, sizeof(wiring_capture));
    gcov_flush_to_serial();
    const GcovFlushStatus emitted = handler.last_func_flush_status();
    const bool emitted_armed = handler.capture_active();
#endif
    // Cleanup before assert: restore the default mask and disarm.
    handler.snapshot_reset();
    JARVIS_ASSERT((after_clear & TOGGLE_BIT) == 0);
    JARVIS_ASSERT((cleared_read & TOGGLE_BIT) == 0);
    JARVIS_ASSERT((after_set & TOGGLE_BIT) != 0);
    JARVIS_ASSERT((set_read & TOGGLE_BIT) != 0);
    JARVIS_ASSERT_EQ(original, unsupported_result);
    JARVIS_ASSERT_EQ(original, unsupported_read);
    JARVIS_ASSERT_EQ(GcovHandler::supported_instrument_mask(),
                     gcov_instrument_mask());
#if defined(CONFIG_ARCH_X86_64)
    JARVIS_ASSERT(!skipped.attempted);
    JARVIS_ASSERT(!skipped_armed);
    JARVIS_ASSERT_EQ(0ULL, static_cast<uint64_t>(skipped_length));
    JARVIS_ASSERT(emitted.attempted);
    JARVIS_ASSERT(!emitted_armed);
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Verifies gcov_flush_to_serial() emits the framed coverage record
//           with an intact checksum.
// Input: Arm the one-shot capture, flush, parse the captured bytes.
// Expect: x86: attempted+captured, capture_length == byte_count, and when ok
//         the exact frame "\n@@COVBEGIN@@\nFUNC" u32 count count*(u64 addr,
//         u8 1) "STAT" u32 registered u32 dropped u32 checksum "END!"
//         "\n@@COVEND@@\n" with count == STAT registered == status
//         registered, dropped/checksum matching the status, and the wire
//         checksum equal to the wrapping u32 sum of the payload bytes; when
//         aborted: !ok, byte_count == buffer capacity, no capture armed.
//         Off-x86: the no-op twin leaves a zeroed status and consumes the
//         armed capture without storing bytes.
// Depends: kernel::GcovHandler, gcov_flush_to_serial,
//          docs/specs/coverage.md §3
JARVIS_TEST(gcov_flush_outputs_data, "PRE: none | POST: none") {
    GcovHandler &handler = GcovHandler::instance();
    handler.snapshot_reset();
#if defined(CONFIG_ARCH_X86_64)
    handler.capture_begin(g_flush_capture, sizeof(g_flush_capture));
    gcov_flush_to_serial();
    const GcovFlushStatus status = handler.last_func_flush_status();
    const size_t captured = handler.capture_length();
    const bool armed = handler.capture_active();
    handler.snapshot_reset(); // cleanup before assert
    JARVIS_ASSERT(!armed);
    JARVIS_ASSERT(status.attempted);
    JARVIS_ASSERT(status.captured);
    JARVIS_ASSERT_EQ(static_cast<uint32_t>(captured), status.byte_count);
    if (!status.ok) {
        // Overflow contract: the capture is a stalled sink, the dump aborts.
        JARVIS_ASSERT(status.aborted);
        JARVIS_ASSERT_EQ(static_cast<uint32_t>(sizeof(g_flush_capture)),
                         status.byte_count);
        JARVIS_TEST_PASS();
        return;
    }
    JARVIS_ASSERT(!status.aborted);
    FrameCursor cursor{g_flush_capture, captured, 0, false};
    const bool begin_ok = expect_text(cursor, "\n@@COVBEGIN@@\n");
    const bool func_ok = expect_text(cursor, "FUNC");
    const size_t payload_start = cursor.offset;
    const uint32_t count = take_u32(cursor);
    for (uint32_t index = 0; index < count; ++index) {
        (void)take_u64(cursor);
        (void)take_u8(cursor);
    }
    const size_t entries_end = cursor.offset;
    const bool stat_ok = expect_text(cursor, "STAT");
    const size_t stat_fields_start = cursor.offset;
    const uint32_t registered = take_u32(cursor);
    const uint32_t dropped = take_u32(cursor);
    const size_t payload_end = cursor.offset;
    const uint32_t wire_checksum = take_u32(cursor);
    const bool end_ok = expect_text(cursor, "END!");
    const bool close_ok = expect_text(cursor, "\n@@COVEND@@\n");
    uint32_t payload_sum = 0;
    for (size_t index = payload_start; index < entries_end; ++index)
        payload_sum += g_flush_capture[index];
    for (size_t index = stat_fields_start; index < payload_end; ++index)
        payload_sum += g_flush_capture[index];
    JARVIS_ASSERT(!cursor.overrun);
    JARVIS_ASSERT(begin_ok);
    JARVIS_ASSERT(func_ok);
    JARVIS_ASSERT(stat_ok);
    JARVIS_ASSERT(end_ok);
    JARVIS_ASSERT(close_ok);
    JARVIS_ASSERT_EQ(cursor.length, cursor.offset);
    JARVIS_ASSERT_EQ(status.registered, count);
    JARVIS_ASSERT_EQ(status.registered, registered);
    JARVIS_ASSERT_EQ(status.dropped, dropped);
    JARVIS_ASSERT_EQ(status.checksum, wire_checksum);
    JARVIS_ASSERT_EQ(wire_checksum, payload_sum);
#else
    // Off-x86 the serial path is a link-complete no-op twin: the status stays
    // zeroed and an armed capture is consumed without storing bytes.
    uint8_t off_arch_capture[8] = {};
    handler.capture_begin(off_arch_capture, sizeof(off_arch_capture));
    gcov_flush_to_serial();
    const GcovFlushStatus status = handler.last_func_flush_status();
    const size_t captured = handler.capture_length();
    const bool armed = handler.capture_active();
    handler.snapshot_reset(); // cleanup before assert
    JARVIS_ASSERT(!armed);
    JARVIS_ASSERT(!status.attempted);
    JARVIS_ASSERT_EQ(0ULL, static_cast<uint64_t>(status.byte_count));
    JARVIS_ASSERT_EQ(0ULL, static_cast<uint64_t>(captured));
#endif
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Verifies consecutive rdtsc() reads are non-decreasing and
// the TSC is calibrated (coarse clocks may return equal values, so
// >= instead of >).
// Input: Three back-to-back arch::rdtsc() reads.
// Expect: t1 >= t0, t2 >= t1; arch::Timer::tsc_freq_hz() != 0.
// Depends: kernel::arch::rdtsc(), kernel::arch::Timer
JARVIS_TEST(rdtsc_monotonic, "PRE: none | POST: none") {
    JARVIS_ASSERT(arch::Timer::tsc_freq_hz() != 0);
    const uint64_t t0 = arch::rdtsc();
    const uint64_t t1 = arch::rdtsc();
    const uint64_t t2 = arch::rdtsc();
    JARVIS_ASSERT(t1 >= t0);
    JARVIS_ASSERT(t2 >= t1);
    JARVIS_TEST_PASS();
}

// Runmode: kernel
// Testidea: Registers all GCOV/Profiling unit tests with the test framework.
// Input: None
// Expect: All GCOV tests registered via JARVIS_REGISTER_TEST
// Depends: kernel test framework
void register_gcov_tests() {
    Logger::info("Registering GCOV tests");
    JARVIS_REGISTER_TEST(gcov_handler_initialized);
    JARVIS_REGISTER_TEST(gcov_instrument_updates_bitmask);
    JARVIS_REGISTER_TEST(gcov_flush_outputs_data);
    JARVIS_REGISTER_TEST(rdtsc_monotonic);
}