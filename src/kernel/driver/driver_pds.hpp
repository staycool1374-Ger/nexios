#pragma once

/*
 * NexIOS RTOS — Development Roadmap / Kernel Core
 * Copyright (C) 2026 Arnold Hasshold
 *
 * Legacy include path: driver-PD client declarations moved to
 * <kernel/ipc/driver_client.hpp> (issue #476 S4).  Retained until S5.
 */

#include <kernel/ipc/driver_client.hpp>

namespace kernel {
namespace driver_pds = driver_client;
} // namespace kernel
