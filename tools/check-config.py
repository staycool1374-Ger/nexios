#!/usr/bin/env python3
"""
Jarvis RTOS — Config Validation Script (check-config)

Parses src/kernel/nexios_config.h and validates every compile-time
tunable against its documented range, cross-dependencies, and
architecture constraints.  Exits with code 0 on success, 1 on
errors, 2 on warnings.

Usage:
    python3 tools/check-config.py [--nexios-config path] [--arch ARCH]
                                  [--build release|debug]
                                  [--release-profile PATH]
"""

import argparse
import os
import re
import sys
from pathlib import Path

ARCHES = ("x86_64", "aarch64", "riscv64")

# Debug-only kill-switches labelled "Master switch" in nexios_config.h; they
# are not subsystem externalization/profile switches (issue #49 WP1).
EXCLUDED_HEADER_MASTER_SWITCHES = {
    "CONFIG_LOCK_PARK_ENABLE": "debug timed-park kill-switch",
    "CONFIG_IDLE_MONITOR_ENABLED": "debug idle-monitor slice switch",
}

# ─── Preprocessor evaluator ────────────────────────────────────────────────

def preprocess(filepath: str, arch: str | None = None,
               build: str = "release") -> dict[str, int]:
    """
    Crude preprocessor: reads #define lines and evaluates #if/#elif/#else/#endif.
    Returns a dict of macro -> integer value.
    Supports simple expressions: defined(MACRO), MACRO, integer literals,
    !, &&, ||, ==, !=, >=, <=, >, <, numeric comparisons.
    """
    defines: dict[str, int] = {}
    # Seed CONFIG_DEBUG for debug-profile evaluation (header defaults only).
    if build == "debug":
        defines["CONFIG_DEBUG"] = 1
    # Seed with architecture flags from the build environment.
    # Priority: 1) `arch` argument (from --arch CLI or ARCH env var),
    #           2) host platform detection.
    if arch is not None:
        arch_clean = arch.lower().replace("_", "").replace("-", "")
        if arch_clean in ("x8664", "amd64", "x86"):
            defines["CONFIG_ARCH_X86_64"] = 1
        elif arch_clean in ("aarch64", "arm64", "arm"):
            defines["CONFIG_ARCH_AARCH64"] = 1
        elif "riscv" in arch_clean:
            defines["CONFIG_ARCH_RISCV64"] = 1
    else:
        import platform
        host = platform.machine()
        if host in ("x86_64", "AMD64"):
            defines["CONFIG_ARCH_X86_64"] = 1
        elif host in ("aarch64", "arm64"):
            defines["CONFIG_ARCH_AARCH64"] = 1
        elif "riscv" in host:
            defines["CONFIG_ARCH_RISCV64"] = 1

    lines = Path(filepath).read_text().splitlines()
    # Stack of branch states: True = active, False = skipped
    # Each entry is (active, seen_any_true_in_this_if_group)
    # We track if we've already taken a branch in the current #if/#elif chain.
    branch_stack: list[tuple[bool, bool]] = [(True, False)]  # (active, taken)

    def is_active() -> bool:
        return all(b[0] for b in branch_stack)

    def evaluate_cond(cond: str) -> bool:
        """Evaluate a simple C preprocessor condition."""
        c = cond.strip()
        # Handle 'defined(MACRO)' or 'defined MACRO'
        def replace_defined(m):
            name = m.group(1) or m.group(2)
            return "1" if name in defines and defines[name] != 0 else "0"
        c = re.sub(r'defined\s*\(\s*(\w+)\s*\)|defined\s+(\w+)', replace_defined, c)
        # Replace macro names with their values
        def replace_macro(m):
            name = m.group(0)
            if name in defines:
                return str(defines[name])
            return "0"  # undefined macro → 0
        # Replace identifiers that are not operators/keywords
        for tok in re.findall(r'\b[a-zA-Z_]\w*\b', c):
            if tok not in ("0", "1", "defined", "if", "else", "endif"):
                c = re.sub(r'\b' + tok + r'\b', replace_macro, c, count=1)
        # Replace logical operators with Python equivalents
        c = c.replace("&&", "and").replace("||", "or")
        c = c.replace("!", "not ")
        try:
            return bool(eval(c))
        except Exception:
            return True  # default to active on parse error

    for line in lines:
        trimmed = line.strip()

        # Track #if / #elif / #else / #endif
        if trimmed.startswith("#ifdef "):
            macro = trimmed[7:].strip()
            active = is_active() and (macro in defines and defines[macro] != 0)
            branch_stack.append((active, active))
            continue
        if trimmed.startswith("#ifndef "):
            macro = trimmed[8:].strip()
            active = is_active() and (macro not in defines or defines[macro] == 0)
            branch_stack.append((active, active))
            continue
        if trimmed.startswith("#if "):
            cond = trimmed[4:].strip()
            active = is_active() and evaluate_cond(cond)
            branch_stack.append((active, active))
            continue
        if trimmed.startswith("#elif "):
            cond = trimmed[6:].strip()
            parent_active = branch_stack[-2][0] if len(branch_stack) >= 2 else True
            _, taken = branch_stack[-1]
            if taken:
                # Already took a branch in this group — skip rest
                branch_stack[-1] = (False, True)
            else:
                active = parent_active and evaluate_cond(cond)
                branch_stack[-1] = (active, active)
            continue
        if trimmed == "#else":
            parent_active = branch_stack[-2][0] if len(branch_stack) >= 2 else True
            _, taken = branch_stack[-1]
            active = parent_active and not taken
            branch_stack[-1] = (active, taken)
            continue
        if trimmed == "#endif":
            if len(branch_stack) > 1:
                branch_stack.pop()
            continue

        if not is_active():
            continue

        # Match #define MACRO value or #define MACRO (simple cases)
        m = re.match(r'#define\s+(\w+)\s+(.+)', trimmed)
        if m:
            name, val_str = m.group(1), m.group(2).strip()
            val_str = re.sub(r'\s*//.*$', '', val_str)
            val_str = val_str.strip()
            try:
                # Strip C integer suffixes (ULL, UL, LL, L, ULL, u, l)
                clean = re.sub(r'[uUlL]+$', '', val_str)
                if clean.startswith('0x') or clean.startswith('0X'):
                    defines[name] = int(clean, 16)
                elif clean.startswith('0') and len(clean) > 1 and clean.isdigit():
                    defines[name] = int(clean, 8)
                else:
                    defines[name] = int(clean)
            except ValueError:
                pass

    return defines


# ─── Validation helpers ────────────────────────────────────────────────────

errors = []
warnings = []

def E(msg: str):
    errors.append(f"ERROR: {msg}")

def W(msg: str):
    warnings.append(f"WARN:  {msg}")

def check_range(name: str, val: int, lo: int, hi: int, desc: str = ""):
    if val < lo or val > hi:
        desc_str = f" ({desc})" if desc else ""
        E(f"{name} = {val}, valid range [{lo}..{hi}]{desc_str}")

def check_eq(name: str, val: int, expected: int, desc: str = ""):
    if val != expected:
        desc_str = f" ({desc})" if desc else ""
        E(f"{name} = {val}, expected {expected}{desc_str}")

def check_ge(name: str, val: int, minimum: int, desc: str = ""):
    if val < minimum:
        desc_str = f" ({desc})" if desc else ""
        E(f"{name} = {val}, must be >= {minimum}{desc_str}")

def check_le(name: str, val: int, maximum: int, desc: str = ""):
    if val > maximum:
        desc_str = f" ({desc})" if desc else ""
        E(f"{name} = {val}, must be <= {maximum}{desc_str}")

def check_bool(name: str, val: int):
    if val not in (0, 1):
        E(f"{name} = {val}, must be 0 or 1")

def check_onehot(names: list[str], vals: list[int]):
    """Exactly one of the values must be 1."""
    count = sum(1 for v in vals if v == 1)
    if count == 0:
        E(f"Exactly one of {{{', '.join(names)}}} must be defined (none found)")
    elif count > 1:
        E(f"Exactly one of {{{', '.join(names)}}} must be defined ({count} defined)")


# ─── Validator ─────────────────────────────────────────────────────────────

def validate(cfg: dict[str, int]):
    # ═══════════════════════════════════════════════════════════════════════
    # 1. Architecture — exactly one must be 1
    # ═══════════════════════════════════════════════════════════════════════
    arch_names = ["CONFIG_ARCH_X86_64", "CONFIG_ARCH_AARCH64", "CONFIG_ARCH_RISCV64"]
    arch_vals = [cfg.get(n, 0) for n in arch_names]
    check_onehot(arch_names, arch_vals)
    is_x86 = cfg.get("CONFIG_ARCH_X86_64", 0) == 1
    is_aarch64 = cfg.get("CONFIG_ARCH_AARCH64", 0) == 1
    is_riscv64 = cfg.get("CONFIG_ARCH_RISCV64", 0) == 1

    # ═══════════════════════════════════════════════════════════════════════
    # 2. Scheduling Tunables
    # ═══════════════════════════════════════════════════════════════════════
    max_tasks = cfg.get("CONFIG_MAX_TASKS", 64)
    check_range("CONFIG_MAX_TASKS", max_tasks, 2, 4096,
                "minimum 2 (idle + 1 task), maximum 4096 for 12-bit ID table")

    tick_hz = cfg.get("CONFIG_TICK_HZ", 1000)
    check_range("CONFIG_TICK_HZ", tick_hz, 100, 100000)

    priority_ceil = cfg.get("CONFIG_PRIORITY_CEILING", 127)
    check_range("CONFIG_PRIORITY_CEILING", priority_ceil, 1, 127)

    max_prio = cfg.get("CONFIG_MAX_PRIORITY", 128)
    check_eq("CONFIG_MAX_PRIORITY", max_prio, priority_ceil + 1,
             f"must equal CONFIG_PRIORITY_CEILING ({priority_ceil}) + 1 = {priority_ceil + 1}")

    check_range("CONFIG_SPORADIC_SERVER_MAX_TASKS",
                cfg.get("CONFIG_SPORADIC_SERVER_MAX_TASKS", 8), 0, max_tasks)

    check_bool("CONFIG_PREEMPTION", cfg.get("CONFIG_PREEMPTION", 1))
    check_bool("CONFIG_TIME_SLICING", cfg.get("CONFIG_TIME_SLICING", 1))
    check_bool("CONFIG_IDLE_YIELD", cfg.get("CONFIG_IDLE_YIELD", 0))

    # TICK_HZ must divide PIT base evenly (for PIT-based calibration)
    PIT_BASE = 1193182
    if tick_hz > 0:
        if PIT_BASE % tick_hz != 0:
            W(f"CONFIG_TICK_HZ={tick_hz} does not divide PIT base frequency "
              f"({PIT_BASE}) evenly — TSC calibration may be inaccurate")

    # ═══════════════════════════════════════════════════════════════════════
    # 3. Memory Layout
    # ═══════════════════════════════════════════════════════════════════════
    stack_size = cfg.get("CONFIG_STACK_SIZE", 65536)
    min_stack = cfg.get("CONFIG_MIN_STACK_SIZE", 4096)
    check_ge("CONFIG_STACK_SIZE", stack_size, min_stack,
             f"must be >= CONFIG_MIN_STACK_SIZE ({min_stack})")
    check_ge("CONFIG_MIN_STACK_SIZE", min_stack, 4096,
             "page granularity — minimum 4096")

    if stack_size % 4096 != 0:
        E(f"CONFIG_STACK_SIZE={stack_size} must be a multiple of page size (4096)")

    heap_size = cfg.get("CONFIG_HEAP_SIZE", 16777216)
    check_ge("CONFIG_HEAP_SIZE", heap_size, 4096)
    if heap_size % 4096 != 0:
        W(f"CONFIG_HEAP_SIZE={heap_size} is not a multiple of page size (4096)")

    page_size = cfg.get("CONFIG_PAGE_SIZE", 4096)
    check_eq("CONFIG_PAGE_SIZE", page_size, 4096)

    pml4_user = cfg.get("CONFIG_PML4_USER_COUNT", 256)
    check_range("CONFIG_PML4_USER_COUNT", pml4_user, 0, 256)

    # Ensure CONFIG_HHDM_OFFSET is correct per architecture
    hhdm = cfg.get("CONFIG_HHDM_OFFSET", 0)
    hhdm_str = f"0x{hhdm:X}" if hhdm else "not found"
    if is_x86:
        if hhdm != 0xFFFF800000000000:
            W(f"CONFIG_HHDM_OFFSET={hhdm_str}, expected 0xFFFF800000000000 for x86_64")
    if is_aarch64:
        W(f"CONFIG_HHDM_OFFSET={hhdm_str}, expected 0xFFFF800000000000 for AArch64")
    if is_riscv64 and hhdm != 0xFFFFFFC000000000:
        W(f"CONFIG_HHDM_OFFSET={hhdm_str}, expected 0xFFFFFFC000000000 for RISC-V64")

    # ═══════════════════════════════════════════════════════════════════════
    # 4. Cross-Sizing Constraints
    # ═══════════════════════════════════════════════════════════════════════
    # stack_size * max_tasks should not exceed ~50% of heap_size (rough estimate)
    total_stack = stack_size * max_tasks
    if total_stack * 2 > heap_size:
        W(f"CONFIG_STACK_SIZE ({stack_size}) × CONFIG_MAX_TASKS ({max_tasks}) = "
          f"{total_stack} bytes of kernel stack, which exceeds 50% of "
          f"CONFIG_HEAP_SIZE ({heap_size}). Only {heap_size - total_stack} bytes "
          f"remain for MemPool, page tables, and IPC buffers.")

    # ═══════════════════════════════════════════════════════════════════════
    # 5. Subsystem Sizing
    # ═══════════════════════════════════════════════════════════════════════
    check_ge("CONFIG_MAX_FDS", cfg.get("CONFIG_MAX_FDS", 32), 1)
    check_ge("CONFIG_MAX_MOUNTS", cfg.get("CONFIG_MAX_MOUNTS", 32), 1)
    check_ge("CONFIG_MAX_DRIVERS", cfg.get("CONFIG_MAX_DRIVERS", 16), 1)
    check_ge("CONFIG_MAX_DAEMONS", cfg.get("CONFIG_MAX_DAEMONS", 16), 1)
    check_range("CONFIG_MAX_PROGRAMS", cfg.get("CONFIG_MAX_PROGRAMS", 32), 1, 1024)
    check_ge("CONFIG_IPC_MAX_MSG_SIZE", cfg.get("CONFIG_IPC_MAX_MSG_SIZE", 64), 1,
             "must be at least 1 byte")
    check_ge("CONFIG_IPC_MAX_QUEUE_MSG", cfg.get("CONFIG_IPC_MAX_QUEUE_MSG", 16), 1)
    check_ge("CONFIG_IPC_PRIORITY_LEVELS", cfg.get("CONFIG_IPC_PRIORITY_LEVELS", 32), 1)
    check_ge("CONFIG_IPC_SHMEM_MAX_PAGES", cfg.get("CONFIG_IPC_SHMEM_MAX_PAGES", 64), 0)
    check_ge("CONFIG_BUFFER_POOL_PAGES", cfg.get("CONFIG_BUFFER_POOL_PAGES", 128), 1)
    check_ge("CONFIG_MAX_PROCESS_PAGES", cfg.get("CONFIG_MAX_PROCESS_PAGES", 512), 1)
    check_ge("CONFIG_MAX_SIGNAL_HANDLERS", cfg.get("CONFIG_MAX_SIGNAL_HANDLERS", 32), 1)
    check_ge("CONFIG_VFS_MAX_PATH", cfg.get("CONFIG_VFS_MAX_PATH", 256), 1)
    check_range("CONFIG_TASK_NAME_LEN", cfg.get("CONFIG_TASK_NAME_LEN", 16), 1, 256)
    check_ge("CONFIG_SYNC_MAX_WAITERS", cfg.get("CONFIG_SYNC_MAX_WAITERS", 32), 1)
    check_ge("CONFIG_DMESG_CAPACITY", cfg.get("CONFIG_DMESG_CAPACITY", 4096), 1)

    # DMESG_CAPACITY should be a power of 2
    dmesg = cfg.get("CONFIG_DMESG_CAPACITY", 4096)
    if dmesg & (dmesg - 1) != 0:
        W(f"CONFIG_DMESG_CAPACITY={dmesg} is not a power of 2")

    # ═══════════════════════════════════════════════════════════════════════
    # 6. MemPool Configuration (F21, #573 — table lives in mempool.cpp)
    # ═══════════════════════════════════════════════════════════════════════
    # The CONFIG_MEMPOOL_* macros were deleted (dead, referenced nowhere);
    # the pool table is hard-coded in mempool.cpp and pinned by the TCB
    # static_assert in task.hpp. Flag a resurrection as an error — the
    # single-source rule must not silently fork.
    for dead_name in ("CONFIG_MEMPOOL_NUM_POOLS",
                        "CONFIG_MEMPOOL_BLOCK_SIZES",
                        "CONFIG_MEMPOOL_BLOCK_COUNTS"):
        if cfg.get(dead_name) is not None:
            E(f"{dead_name} is dead (F21); size the table in mempool.cpp")

    # ── Mem-mgr bootstrap M4 (#563) / WP2 Stage A ──
    check_bool("CONFIG_MEM_MGR_BOOTSTRAP",
               cfg.get("CONFIG_MEM_MGR_BOOTSTRAP", 0))
    check_bool("CONFIG_MEM_MGR_SRV", cfg.get("CONFIG_MEM_MGR_SRV", 0))
    if (cfg.get("CONFIG_MEM_MGR_SRV", 0) != 0 and
            cfg.get("CONFIG_MEM_MGR_BOOTSTRAP", 0) == 0):
        E("CONFIG_MEM_MGR_SRV=1 requires CONFIG_MEM_MGR_BOOTSTRAP=1")
    check_ge("CONFIG_MEM_MGR_MAX_CLIENTS",
             cfg.get("CONFIG_MEM_MGR_MAX_CLIENTS", 16), 1)
    check_range("CONFIG_MEM_MGR_MAX_CLIENT_CNODES",
                cfg.get("CONFIG_MEM_MGR_MAX_CLIENT_CNODES", 16), 1, 16,
                "mem-mgr §6.1 row budget")
    if (cfg.get("CONFIG_MEM_MGR_MAX_CLIENT_CNODES", 16) + 3 + 45 >
            cfg.get("CONFIG_CSLOT_COUNT", 64)):
        E("CONFIG_MEM_MGR_MAX_CLIENT_CNODES + 3 + 45 must be <= "
          "CONFIG_CSLOT_COUNT (mem-mgr §6.1 19+45 budget)")
    check_range("CONFIG_MEM_MGR_MAX_RUNS",
                cfg.get("CONFIG_MEM_MGR_MAX_RUNS", 32), 1, 32,
                "mem-mgr §6.1 run cap")
    if (cfg.get("CONFIG_MEM_MGR_MAX_RUNS", 32) >
            cfg.get("CONFIG_CAP_MAX_UNTYPED", 64)):
        E("CONFIG_MEM_MGR_MAX_RUNS must be <= CONFIG_CAP_MAX_UNTYPED")
    check_ge("CONFIG_MEM_MGR_MAX_REGIONS",
             cfg.get("CONFIG_MEM_MGR_MAX_REGIONS", 48), 1)
    check_ge("CONFIG_MEM_MGR_MAX_GRANTS",
             cfg.get("CONFIG_MEM_MGR_MAX_GRANTS", 64), 1)
    for k, default in (("CONFIG_MEM_MGR_MAX_HOLES", 4),
                       ("CONFIG_MEM_MGR_RETURN_SLOTS", 4),
                       ("CONFIG_MEM_MGR_MAX_QUARANTINE", 4),
                       ("CONFIG_MEM_MGR_DONATION_RING", 8),
                       ("CONFIG_MEM_MGR_UNCLAIMED", 4)):
        check_range(k, cfg.get(k, default), 1, 8,
                    "mem-mgr §6.1 bounded static table")
    check_bool("CONFIG_MEM_MGR_APPS", cfg.get("CONFIG_MEM_MGR_APPS", 0))
    if cfg.get("CONFIG_MEM_MGR_APPS", 0) and not cfg.get("CONFIG_MEM_MGR_SRV", 0):
        E("CONFIG_MEM_MGR_APPS=1 requires CONFIG_MEM_MGR_SRV=1")
    if (cfg.get("CONFIG_MEM_MGR_MAX_CLIENT_CNODES", 16) + 3 + 32 +
            cfg.get("CONFIG_MEM_MGR_MAX_HOLES", 4) +
            cfg.get("CONFIG_MEM_MGR_RETURN_SLOTS", 4) + 1 + 1 + 3 >
            cfg.get("CONFIG_CSLOT_COUNT", 64)):
        E("CONFIG_MEM_MGR_MAX_CLIENT_CNODES must fit mem-mgr §6.1 symbolic 64-slot identity")
    check_ge("CONFIG_MEM_HANDOVER_MAX_RUNS",
             cfg.get("CONFIG_MEM_HANDOVER_MAX_RUNS", 64), 1)
    check_ge("CONFIG_MEM_HANDOVER_KERNEL_RESERVE_PAGES",
             cfg.get("CONFIG_MEM_HANDOVER_KERNEL_RESERVE_PAGES", 512), 0)
    pct = cfg.get("CONFIG_MEM_PRESSURE_THRESHOLD_PCT", 90)
    if not (1 <= pct <= 100):
        E("CONFIG_MEM_PRESSURE_THRESHOLD_PCT must be 1..100")

    # ═══════════════════════════════════════════════════════════════════════
    # 7. Priority Inheritance & Ceiling Protocol
    # ═══════════════════════════════════════════════════════════════════════
    check_bool("CONFIG_PRIORITY_CEILING_PROTOCOL",
               cfg.get("CONFIG_PRIORITY_CEILING_PROTOCOL", 1))
    check_ge("CONFIG_MAX_HELD_CEILINGS", cfg.get("CONFIG_MAX_HELD_CEILINGS", 16), 1)
    check_bool("CONFIG_MUTEX_PIP", cfg.get("CONFIG_MUTEX_PIP", 1))
    check_bool("CONFIG_SEMAPHORE_PIP", cfg.get("CONFIG_SEMAPHORE_PIP", 1))
    check_bool("CONFIG_QUEUE_PIP", cfg.get("CONFIG_QUEUE_PIP", 1))

    # ═══════════════════════════════════════════════════════════════════════
    # 8. IRQ & Preemption Latency
    # ═══════════════════════════════════════════════════════════════════════
    check_range("CONFIG_PREEMPTION_LATENCY_MAX_CYCLES",
                cfg.get("CONFIG_PREEMPTION_LATENCY_MAX_CYCLES", 0), 0, 1 << 63)

    irq_hist = cfg.get("CONFIG_IRQ_LATENCY_HISTOGRAM", 1)
    check_bool("CONFIG_IRQ_LATENCY_HISTOGRAM", irq_hist)

    irq_max_ns = cfg.get("CONFIG_IRQ_LATENCY_MAX_NS", 0)
    if irq_max_ns > 0 and irq_hist == 0:
        E("CONFIG_IRQ_LATENCY_MAX_NS > 0 requires CONFIG_IRQ_LATENCY_HISTOGRAM = 1")

    check_bool("CONFIG_USE_APIC_TIMER", cfg.get("CONFIG_USE_APIC_TIMER", 1))
    if cfg.get("CONFIG_USE_APIC_TIMER", 1) and not is_x86:
        W("CONFIG_USE_APIC_TIMER=1 on non-x86_64 — APIC timer is x86-only; "
          "fallback to arch timer")

    threaded_irqs = cfg.get("CONFIG_THREADED_IRQS", 1)
    check_bool("CONFIG_THREADED_IRQS", threaded_irqs)
    if threaded_irqs:
        check_ge("CONFIG_MAX_THREADED_IRQS",
                 cfg.get("CONFIG_MAX_THREADED_IRQS", 16), 1)
    # Issue #309b: aarch64 barrier-strength selector (1 = TCG dmb, 0 = HW dsb).
    check_bool("CONFIG_TCG_BARRIERS", cfg.get("CONFIG_TCG_BARRIERS", 1))

    # ═══════════════════════════════════════════════════════════════════════
    # 9. Hooks
    # ═══════════════════════════════════════════════════════════════════════
    check_bool("CONFIG_IDLE_HOOK", cfg.get("CONFIG_IDLE_HOOK", 0))
    check_bool("CONFIG_TICK_HOOK", cfg.get("CONFIG_TICK_HOOK", 0))
    check_bool("CONFIG_STACK_OVERFLOW_HOOK", cfg.get("CONFIG_STACK_OVERFLOW_HOOK", 0))
    check_bool("CONFIG_OOM_HOOK", cfg.get("CONFIG_OOM_HOOK", 0))
    check_bool("CONFIG_INIT_HOOK", cfg.get("CONFIG_INIT_HOOK", 0))
    # v0.4.0 MP-3/MP-4: sentinel canaries + SMEP/SMAP (SMAP enabled 2026-08-13).
    check_bool("CONFIG_CANARY_GUARD", cfg.get("CONFIG_CANARY_GUARD", 1))
    check_bool("CONFIG_SMEP", cfg.get("CONFIG_SMEP", 1))
    check_bool("CONFIG_SMAP", cfg.get("CONFIG_SMAP", 1))
    check_bool("CONFIG_SPORADIC_SERVER_DEADLINE_HOOK",
               cfg.get("CONFIG_SPORADIC_SERVER_DEADLINE_HOOK", 1))

    # ═══════════════════════════════════════════════════════════════════════
    # 10. Deadline & WCET
    # ═══════════════════════════════════════════════════════════════════════
    check_bool("CONFIG_DEADLINE_MISS_DETECTION",
               cfg.get("CONFIG_DEADLINE_MISS_DETECTION", 1))
    check_bool("CONFIG_WCET_OVERRUN_DETECTION",
               cfg.get("CONFIG_WCET_OVERRUN_DETECTION", 1))
    check_bool("CONFIG_SPORADIC_SERVER_EXHAUSTION_IS_DEADLINE",
               cfg.get("CONFIG_SPORADIC_SERVER_EXHAUSTION_IS_DEADLINE", 0))

    deadline_action = cfg.get("CONFIG_DEADLINE_ACTION", 0)
    if deadline_action not in (0, 1, 2, 3, 4):
        E(f"CONFIG_DEADLINE_ACTION={deadline_action}, must be 0-4 "
          "(0=LOG, 1=PANIC, 2=DEMOTE, 3=KILL, 4=NOTIFY_MONITOR)")
    if deadline_action == 4:
        monitor_pid = cfg.get("CONFIG_DEADLINE_MONITOR_PID", 0)
        if monitor_pid == 0:
            E("CONFIG_DEADLINE_ACTION=4 requires "
              "CONFIG_DEADLINE_MONITOR_PID > 0")

    dm_task = cfg.get("CONFIG_DEADLINE_MONITOR_TASK", 1)
    check_bool("CONFIG_DEADLINE_MONITOR_TASK", dm_task)

    # ═══════════════════════════════════════════════════════════════════════
    # 11. Architecture Feature Detection
    # ═══════════════════════════════════════════════════════════════════════
    check_bool("CONFIG_HAS_FPU", cfg.get("CONFIG_HAS_FPU", 1))
    check_bool("CONFIG_HAS_MPU", cfg.get("CONFIG_HAS_MPU", 0))
    check_bool("CONFIG_HAS_HPET", cfg.get("CONFIG_HAS_HPET", 0))

    if is_x86:
        check_bool("CONFIG_HAS_RDRAND", cfg.get("CONFIG_HAS_RDRAND", 1))

    # ═══════════════════════════════════════════════════════════════════════
    # 12. Architecture-specific cross-checks
    # ═══════════════════════════════════════════════════════════════════════
    if is_aarch64:
        if not cfg.get("CONFIG_HAS_GIC", 1):
            E("CONFIG_ARCH_AARCH64 requires CONFIG_HAS_GIC=1")
    if is_riscv64:
        if not cfg.get("CONFIG_HAS_PLIC", 1):
            E("CONFIG_ARCH_RISCV64 requires CONFIG_HAS_PLIC=1")
        if not cfg.get("CONFIG_HAS_SBI", 1):
            E("CONFIG_ARCH_RISCV64 requires CONFIG_HAS_SBI=1")


# ─── Release profile gate (issue #49 WP1) ──────────────────────────────────

PROFILE_FIELDS = 12
PROFILE_STATUSES = {"ENFORCED", "TEST_ONLY", "HARD_ERROR", "DELETED", "SPEC"}
MASTER_LABEL_RE = re.compile(r"(?i)(master\s+switch|externalization\s+master)")
CONFIG_TOKEN_RE = re.compile(r"\bCONFIG_[A-Z0-9_]+\b")
CONFIG_DECL_RE = re.compile(
    r"^\s*#\s*(?:ifndef|define)\s+(CONFIG_[A-Z0-9_]+)\b")


def discover_master_switches(header_text: str) -> list[str]:
    """Find CONFIG_* master switches labelled in nexios_config.h comments."""
    lines = header_text.splitlines()
    found: list[str] = []
    for i, line in enumerate(lines):
        if not MASTER_LABEL_RE.search(line):
            continue
        m = CONFIG_TOKEN_RE.search(line)
        name = m.group(0) if m else None
        if name is None:
            for j in range(i + 1, min(i + 14, len(lines))):
                dm = CONFIG_DECL_RE.match(lines[j])
                if dm:
                    name = dm.group(1)
                    break
        if name and name not in found:
            found.append(name)
    return found


def _non_comment_lines(header_text: str) -> list[str]:
    out = []
    for line in header_text.splitlines():
        stripped = line.lstrip()
        if stripped.startswith("//") or stripped.startswith("/*") or \
                stripped.startswith("*"):
            continue
        out.append(re.sub(r"//.*$", "", line))
    return out


def load_release_profile(path: str) -> list[dict]:
    """Parse tools/meson/release-profile.tsv with strict schema checks."""
    rows: list[dict] = []
    seen: set[tuple[str, str]] = set()
    by_knob: dict[str, dict[str, list[dict]]] = {}

    def bad(line_no: int, msg: str):
        errors.append(
            f"ERROR: release profile manifest: line {line_no}: {msg}")

    for line_no, raw in enumerate(Path(path).read_text().splitlines(), 1):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        parts = [p.strip() for p in line.split("|")]
        if len(parts) != PROFILE_FIELDS:
            bad(line_no, f"expected {PROFILE_FIELDS} fields, got {len(parts)}")
            continue
        (subsystem, knob, arch, dbg, rel, target, status, owner,
         role, elf, mechanism, fallback) = parts
        if not subsystem or arch not in ("any",) + ARCHES:
            bad(line_no, f"invalid arch '{arch}'")
            continue
        is_spec = (knob == "-")
        if is_spec:
            if status != "SPEC":
                bad(line_no, f"knob '-' requires status SPEC, got '{status}'")
                continue
        else:
            if not re.fullmatch(r"CONFIG_[A-Z0-9_]+", knob):
                bad(line_no, f"invalid knob '{knob}'")
                continue
            valid_status = (status in PROFILE_STATUSES and status != "SPEC") or \
                bool(re.fullmatch(r"PENDING:WP[0-9]+", status))
            if not valid_status:
                bad(line_no, f"invalid status '{status}'")
                continue
            for name, val in (("debug_default", dbg),
                              ("release_default", rel),
                              ("target", target)):
                if not re.fullmatch(r"[01]", val):
                    bad(line_no, f"invalid {name} '{val}'")
                    continue
            if status.startswith("PENDING:"):
                wp = status.split(":", 1)[1]
                if not re.fullmatch(r"WP[0-9]+", wp) or owner != wp:
                    bad(line_no,
                        f"PENDING owner_wp '{owner}' must equal '{wp}'")
                    continue
        row = dict(subsystem=subsystem, knob=knob, arch=arch,
                   debug_default=dbg, release_default=rel, target=target,
                   status=status, owner_wp=owner, pd_role=role, pd_elf=elf,
                   kernel_mechanism=mechanism, fallback=fallback)
        key = (knob, arch) if not is_spec else ("-", f"SPEC:{line_no}")
        if key in seen:
            bad(line_no, f"duplicate (knob, arch) {knob}[{arch}]")
            continue
        seen.add(key)
        by_knob.setdefault(knob, {"any": [], "arch": []})
        by_knob[knob]["any" if arch == "any" else "arch"].append(row)
        rows.append(row)

    for knob, groups in by_knob.items():
        if groups["any"] and groups["arch"]:
            errors.append(
                f"ERROR: release profile manifest: knob {knob} mixes 'any' "
                "and per-arch rows")
        if groups["arch"]:
            archs = {r["arch"] for r in groups["arch"]}
            if archs != set(ARCHES):
                errors.append(
                    f"ERROR: release profile manifest: knob {knob} per-arch "
                    "rows must cover x86_64,aarch64,riscv64")
    return rows


def validate_release_profile(header_path: str, manifest_path: str):
    """Validate header defaults against the frozen release profile manifest."""
    if not Path(manifest_path).exists():
        errors.append(
            f"ERROR: release profile manifest: {manifest_path} not found")
        return
    header_text = Path(header_path).read_text()
    non_comment = _non_comment_lines(header_text)
    header_tokens = "\n".join(non_comment)
    rows = load_release_profile(manifest_path)

    discovered = set(discover_master_switches(header_text))
    exclusions = set(EXCLUDED_HEADER_MASTER_SWITCHES)
    for knob in sorted(exclusions - discovered):
        errors.append(
            f"ERROR: release profile coverage: stale exclusion {knob} "
            "not discovered")
    covered = {r["knob"] for r in rows if r["knob"] != "-"}
    for knob in sorted((discovered - exclusions) - covered):
        errors.append(
            f"ERROR: release profile coverage: {knob} missing from manifest "
            "(master-switch label in header)")

    cfgs = {(arch, build): preprocess(str(header_path), arch, build)
            for arch in ARCHES for build in ("release", "debug")}

    for row in rows:
        knob = row["knob"]
        if knob == "-":
            continue
        if not re.search(rf"\b{re.escape(knob)}\b", header_tokens):
            errors.append(f"ERROR: release profile manifest: unknown knob {knob}")
            continue
        status = row["status"]
        owner = row["owner_wp"]
        expected_rel = int(row["release_default"])
        expected_dbg = int(row["debug_default"])
        target = int(row["target"])
        archs = ARCHES if row["arch"] == "any" else (row["arch"],)
        guard_re = re.compile(rf"^\s*#\s*error\b.*\b{re.escape(knob)}\b")
        def_re = re.compile(rf"^\s*#\s*define\s+{re.escape(knob)}\b")
        for arch in archs:
            tag = f"{knob}[{arch}]"
            rel_eff = cfgs[(arch, "release")].get(knob, 0)
            dbg_eff = cfgs[(arch, "debug")].get(knob, 0)
            mismatch = (
                f"ERROR: release profile mismatch: {tag} release "
                f"effective={rel_eff} expected={expected_rel} "
                f"(status={status} owner_wp={owner})")
            if status == "ENFORCED":
                if rel_eff != expected_rel or expected_rel != target or \
                        target not in (0, 1):
                    errors.append(mismatch)
            elif status.startswith("PENDING:"):
                if rel_eff != expected_rel or expected_rel == target:
                    errors.append(mismatch)
            elif status == "TEST_ONLY":
                if rel_eff != expected_rel or expected_rel != 0 or target != 0:
                    errors.append(mismatch)
            elif status == "HARD_ERROR":
                if rel_eff != expected_rel or expected_rel != 0 or target != 0:
                    errors.append(mismatch)
                if not any(guard_re.match(line) for line in non_comment):
                    errors.append(
                        f"ERROR: release profile: HARD_ERROR row {knob} "
                        "has no active #error guard in header")
            elif status == "DELETED":
                if any(def_re.match(line) for line in non_comment) or \
                        rel_eff != 0:
                    errors.append(
                        f"ERROR: release profile: DELETED row {knob} "
                        "is still defined")
            if dbg_eff != expected_dbg:
                errors.append(
                    f"ERROR: release profile debug mismatch: {tag} debug "
                    f"effective={dbg_eff} expected={expected_dbg}")


# ─── Main ──────────────────────────────────────────────────────────────────

def main():
    parser = argparse.ArgumentParser(
        description="Validate Jarvis RTOS compile-time configuration")
    parser.add_argument("--nexios-config", default="src/kernel/nexios_config.h",
                        help="Path to nexios_config.h (default: src/kernel/nexios_config.h)")
    parser.add_argument("--arch", default=None,
                        help="Target architecture: x86_64, aarch64, or riscv64 "
                             "(default: detect from host)")
    parser.add_argument("--build", choices=("release", "debug"),
                        default="release",
                        help="Header-default build profile (default: release)")
    parser.add_argument("--release-profile",
                        default=str(Path(__file__).resolve().parent /
                                    "meson" / "release-profile.tsv"),
                        help="Release profile manifest "
                             "(default: tools/meson/release-profile.tsv)")
    args = parser.parse_args()

    path = Path(args.nexios_config)
    if not path.exists():
        print(f"FATAL: {path} not found")
        sys.exit(2)

    # If --arch not provided, check the ARCH environment variable (set to
    # x86_64 by the `check-config` run_target; export ARCH=<arch> manually
    # for other arches). Fall back to host detection for bare invocation.
    if args.arch is None:
        args.arch = os.environ.get("ARCH", None)

    cfg = preprocess(str(path), args.arch, args.build)
    validate(cfg)
    validate_release_profile(str(path), args.release_profile)

    # Print results
    print(f"Checked {len(cfg)} configuration symbols from {path}")
    print()

    if warnings:
        for w in warnings:
            print(f"  {w}")
        print()

    if errors:
        for e in errors:
            print(f"  {e}")
        print()
        print(f"FAILED: {len(errors)} error(s), {len(warnings)} warning(s)")
        sys.exit(1)
    elif warnings:
        print(f"PASSED with {len(warnings)} warning(s)")
        sys.exit(0)
    else:
        print("PASSED — all configurations valid")
        sys.exit(0)


if __name__ == "__main__":
    main()
