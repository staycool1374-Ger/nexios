/// @file src/kernel/task/park_trace.hpp
/// @brief #647 Phase-2 PARK-TRACE ring (DEBUG-only, CONFIG_PARK_DIAG).
#pragma once
#include <types.hpp>
#include <kernel/task/task.hpp>

namespace kernel {

/// @brief PARK-TRACE event kinds (issue #647 Phase-2). Ordered by the
///        holder-lifecycle phase they witness: window, clock, scan/gates,
///        dispatch, resched-park.
enum class ParkTraceKind : uint8_t {
    WinArm = 0,
    WinBlock = 1,
    WinResume = 2,
    SleepArm = 3,
    SleepFire = 4,
    WakeScanHit = 5,
    Dispatch = 6,
    ReschedParkEnter = 7,
    ReschedParkExit = 8
};

/// @brief Fixed slot count for the trace ring (bounded, allocation-free).
inline constexpr uint64_t kParkTraceSlots = 256;

/// @brief One trace event. Tick/ns/raw are sampled together at record
///        time; domains are never mixed inside one delta (INV-P7).
struct ParkTraceEvent {
    uint64_t tick = 0;
    uint64_t ns = 0;
    uint64_t raw = 0;
    uint64_t arg0 = 0;
    uint32_t task_id = 0;
    uint32_t generation = 0;
    ParkTraceKind kind = ParkTraceKind::WinArm;
    uint8_t flags = 0;
};

/// @brief Derived Phase-2 summary for one exhaustion dump. Phases are
///        tick-domain deltas: A clock (fire-arm), B scan/gates
///        (wake-fire), C dispatch (dispatch-wake), D resume
///        (resume-dispatch). Zero means the endpoint was absent.
struct ParkTraceSnapshot {
    uint64_t phase_a = 0;
    uint64_t phase_b = 0;
    uint64_t phase_c = 0;
    uint64_t phase_d = 0;
    uint64_t phase_sum = 0;
    uint64_t dropped = 0;
    uint64_t absorbed = 0;
    uint64_t gen_mismatch = 0;
    uint64_t resume_no_dispatch = 0;
    uint64_t hlt_total = 0;
    uint64_t hlt_max = 0;
    uint64_t raw_per_tick_x1000 = 0;
    ParkTraceEvent last[6] = {};
};

#if CONFIG_PARK_DIAG
/// @brief Record one event (relaxed slot claim + stores, never logs).
///        Filtered (INV-P6): recorded only when the task has sleep_armed
///        set or its id equals the traced parker id.
void park_trace_record(ParkTraceKind kind, const TaskControlBlock &task,
                       uint64_t arg0, uint8_t flags) noexcept;
/// @brief Derive the phase summary for an exhaustion dump (bounded ring
///        scan, relaxed reads, no lock). Zero phases mark absent
///        endpoints; the caller compares phase_sum against elapsed.
void park_trace_snapshot(ParkTraceSnapshot &out, uint64_t holder_id,
                         uint32_t holder_gen) noexcept;
/// @brief Count one hlt iteration of the current park window (C5).
void park_trace_hlt_iter() noexcept;
/// @brief Fill WinResume bit1 from the existing acquire result (S1 cure:
///        no second lock call in the instrumented path).
void park_trace_note_resume_acquired(const TaskControlBlock &task,
                                     bool acquired) noexcept;
#else
inline void park_trace_record(ParkTraceKind, const TaskControlBlock &,
                              uint64_t, uint8_t) noexcept {}
inline void park_trace_snapshot(ParkTraceSnapshot &out, uint64_t,
                                uint32_t) noexcept {
    out = ParkTraceSnapshot{};
}
inline void park_trace_hlt_iter() noexcept {}
inline void park_trace_note_resume_acquired(const TaskControlBlock &,
                                            bool) noexcept {}
#endif

} // namespace kernel
