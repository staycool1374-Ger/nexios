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

/// @file sched_context_hooks.hpp
/// @brief Out-of-line wait/trap scope hooks (no scheduler include).
///        Token-exact per-CPU release: an exit releases only the sidecar
///        scope naming the same CPU and token, never a foreign live scope.

#include <types.hpp>

namespace kernel {

struct TaskControlBlock;

/// @brief Begin a declared wait scope; returns this CPU's scope token.
uint64_t sched_context_wait_scope_enter(TaskControlBlock &t) noexcept;
/// @brief End a declared wait scope (token-exact release).
void sched_context_wait_scope_exit(TaskControlBlock &t, uint64_t token) noexcept;
/// @brief Begin a syscall trap scope; returns the trap tag token.
uint64_t sched_context_trap_scope_enter(TaskControlBlock &t) noexcept;
/// @brief End a syscall trap scope (token-exact release).
void sched_context_trap_scope_exit(TaskControlBlock &t, uint64_t token) noexcept;
/// @brief Release the task's live wait/trap scopes at reset, token-exact:
///        never clears a scope whose per-CPU token is still live there.
void sched_context_release_scopes_for_reset(TaskControlBlock &t) noexcept;

} // namespace kernel
