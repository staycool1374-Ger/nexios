# AUDIT REPORT 20261219T022717Z
PLAN: audits/plan-718-serial-lock.md (issue #718, Phase 1b, tight scope, read-only)
SCOPE: 5 high-risk claims + 2 cited anchors; static review only, no code/tests run.

## ANCHOR SPOT-CHECK
- `src/lib/logger.cpp:42-87` — CONFIRMED: putchar/puts route via arch::Serial with x86 `is_test_active()`→QemuDebugcon branch and Klog mirror under `initialized_`; plan description accurate.
- `src/kernel/task/scheduler_lock_guard.hpp:87-114` — CONFIRMED: dtor/unlock decrement depth → `lock_.unlock()` → depth==0 `scheduler_park_service_latch()`; proposed insertion point accurate.

## FINDINGS
- [S1] plan L77/L98/L106 — Emergency latch is a single global `s_direct_emergency`, but `panic()` (`src/kernel/kernel.cpp:1954-1972`) only `cli()`+`hlt`-loops the calling CPU; it never halts other APs. Once `begin_emergency()` sets the latch, every Logger call on a still-running CPU bypasses `defer_required()` and writes wire directly under scheduler_lock_/spinlock/IrqGuard/IF=0/ISR — reintroduces the convicted #718 defect on SMP and violates INV-CONS-1. WHY: "Emergency mode is process-terminal" (L77) is false on SMP; fail-closed panic can occur while APs run.
- [S2] plan L47/L49/L66/L76/L87/L98/L103-104/L106 — API inconsistency: step 1 declares free functions `kernel::log::emit_char/emit_str/begin_emergency()` and never declares a `ConsoleTx` class/namespace, but step 3 Logger sites call `kernel::log::ConsoleTx::emit_char/emit_str` and INV-CONS-4/step 5 prose use `ConsoleTx::begin_emergency()`. WHY: as written, step 3 does not compile; the fix shape is not implementable verbatim and directly affects the Logger sites the plan claims to keep unchanged.
- [S2] plan L71/L74/L98 — FIFO claim false under bounded drain: `kDrainMaxBytes=512`, yet INV-CONS-3 and step 2 assert safe path "drains pending before new ... preserves pending-before-new order". With >512 bytes pending, only 512 drain, then new bytes go direct; remaining queued bytes emit after them. WHY: post-mortem diagnostic ordering is load-bearing; the invariant is overstated.
- [S2] plan L77/L97 — `drain_all_emergency()` gives up after bounded CAS attempts if another CPU holds `drain_busy_` (possibly blocked in host-chardev `outb`), so queued bytes stay in ring and panic text goes direct. WHY: contradicts "no queued diagnostic is lost on the normal halt path" (L77); partial mid-write cell also lost.
- [S3] plan L92 — ring storage declared `volatile uint64_t/uint32_t/bool` while correctness relies on CAS/acquire/release. WHY: unless every access uses `__atomic_*` builtins, 64-bit CAS/ordering is not guaranteed across arches; specify explicitly.

## CHECKS SUMMARY
- Claim 1 (predicate): PASS. All six terms exist and are lock-free: `interrupts_enabled` (io_impl.hpp:308), `irq_guard_depth_own` (irq_guard.hpp:143), `isr_nesting_own` (cpu_context.hpp:96/112), `spinlock_held_depth_own` (spinlock_order.cpp:175, bumped from `SpinLock::lock`), `scheduler_lock_depth_own` (scheduler_lock_guard.hpp:53), `scheduler_lock_held` (scheduler.hpp:363 → relaxed atomic `is_locked_for_debug`, spinlock.hpp:159). `cpu_index()` range-checks to `&per_cpu[0]` pre-init on all three arches. Own-depth+lock-word pair covers take/release windows. No missing unsafe context (mutexes explicitly out of scope).
- Claim 2 (ring): PARTIAL — CAS push bound, single-drainer, per-cell seq release/acquire, monotonic positions, drop-newest counting sound in concept; F3 ordering + F5 atomicity caveats.
- Claim 3 (safe points): PARTIAL — hook point correct, no reentrancy via wire sink found; F3 ordering defect.
- Claim 4 (emergency): FAIL — F1 (SMP latch) + F4 (drain-busy loss).
- Claim 5 (API): FAIL — naming inconsistency affecting Logger sites.
- Retrieval artifacts present in plan table (check 7 satisfied at plan level); cross-arch shared-code shape plausible.

## REQUIRED PLAN CHANGES
1. Make emergency latch per-CPU or scope it to the panicking CPU; define/halt other APs; delete "process-terminal" claim.
2. Choose one API form (free `kernel::log::*` recommended) and apply it consistently in steps 3/5 and Logger sites; declare `ConsoleTx` explicitly if class syntax retained.
3. When pending > `kDrainMaxBytes`, enqueue new bytes into ring instead of direct write, or drop the "pending-before-new" invariant and document reorder.
4. Qualify the "no queued diagnostic lost" claim or add an emergency path that reclaims bytes without waiting on `drain_busy_`.
5. State that all ring storage accesses use `__atomic_*` builtins (or constexpr-init atomics).
6. Update irq-preemption-contract §8 / ipc.md §4 text for the SMP panic behavior.

DECISION: REJECTED
