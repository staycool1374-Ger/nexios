#pragma once

/*
 * NexIOS RTOS — Scheduling contexts (M13, issue #190)
 * Copyright (C) 2026 Arnold Hasshold
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

/// @file sched_context_errors.hpp
/// @brief SchedContext error codes (X-macro, numerics 0-20, ABI via the
///        1300-block in syscall_errors.hpp).

#include <types.hpp>

namespace kernel::task {

#define SCHED_CONTEXT_ERROR_CODES                                              \
    X(OK, 0, "OK")                                                             \
    X(INVALID_ARGS, 1, "Invalid SchedContext arguments")                       \
    X(BAD_HANDLE, 2, "SchedContext capability handle invalid")                 \
    X(BAD_OBJECT, 3, "Handle is not a valid SchedContext object")              \
    X(ALREADY_BOUND, 4, "SchedContext or target is already bound")             \
    X(NOT_BOUND, 5, "SchedContext is not bound to the target")                 \
    X(DONATED, 6, "SchedContext is donated/loaned; operation forbidden")      \
    X(DEPTH_EXCEEDED, 7, "Donation chain depth bound exceeded")                \
    X(NO_CONTEXT, 8, "Caller holds no SchedContext")                           \
    X(TARGET_NOT_PASSIVE, 9, "Donation target is not a passive server")        \
    X(TARGET_NOT_AT_RECEIVE, 10, "Donation target is not blocked at receive")  \
    X(TARGET_HAS_ARMED_WAIT, 11, "Target has an armed wait timer")             \
    X(NO_RESET_CONTEXT, 12, "Target has no valid birth reset context")         \
    X(TARGET_HAS_SPORADIC, 13, "Target holds a sporadic server")              \
    X(SC_UNCONFIGURED, 14, "SchedContext is not configured")                  \
    X(ENDPOINT_INVALID, 15, "Fault endpoint invalid or missing receiver")     \
    X(TARGET_OFFLINE, 16, "Target task is dead or offline")                    \
    X(SC_REVOKED, 17, "SchedContext was revoked")                             \
    X(TARGET_BUSY, 18, "Target task is busy")                                  \
    X(OPERATION_FORBIDDEN, 19, "Operation forbidden in current state")         \
    X(DONATION_UNWOUND, 20, "Donation chain unwound")

/// @brief SchedContext error codes (0-20 exact, abort_code-compatible).
enum class SchedContextError : uint8_t {
#define X(name, num, msg) name = (num),
    SCHED_CONTEXT_ERROR_CODES
#undef X
};

static_assert(static_cast<uint8_t>(SchedContextError::OK) == 0,
              "SchedContextError::OK must be 0");
static_assert(static_cast<uint8_t>(SchedContextError::DONATION_UNWOUND) == 20,
              "SchedContextError numeric ABI moved");

/// @brief Human-readable string for a SchedContext error.
inline const char *sched_context_error_string(SchedContextError err) noexcept {
    switch (err) {
#define X(name, num, msg)                                                      \
    case SchedContextError::name:                                              \
        return msg;
        SCHED_CONTEXT_ERROR_CODES
#undef X
    }
    return "Unknown SchedContext error";
}

} // namespace kernel::task
