# AUDIT REPORT 20261219T023142Z
PLAN: audits/plan-718-serial-lock.md r2 (issue #718, Phase 1b re-audit, tight scope, read-only)
SCOPE: verify r1 findings F1–F5 genuinely resolved against tree + check new S1/S2 from r2. Static only.

## FINDINGS
- [S1] F1 (global emergency latch) — RESOLVED. Latch is `bool s_direct_emergency[CONFIG_MAX_CPUS]` (L83/L108), indexed `arch::cpu_index() % CONFIG_MAX_CPUS` at every access: written only in `begin_emergency()` (L117), read in `emit_char/emit_str` (L115), `console_flush_safe_point` (L116), `emergency_direct()` and test reset (L118). `cpu_index()` is `uint64_t` = `per_cpu_current()-&per_cpu[0]` (percpu.hpp:110) with pre-GS fallback to `&per_cpu[0]` (L97-100) and `per_cpu[CONFIG_MAX_CPUS]` (L89); modulo is bounded/safe. `panic()` (kernel.cpp:1954-1972) confirmed `cli()`+local `hlt` loop, no AP halt/IPI; only the calling CPU's latch is set, so APs keep evaluating `defer_required()`. "process-terminal" survives only inside negations (L9/L12/L90/L123/L149/L163). No AP bypass.
- [S2] F2 (API inconsistency) — RESOLVED. Free functions only in `namespace kernel::log`; no active `ConsoleTx::` reference (grep: only negative mentions L10/L163). Logger steps use `kernel::log::emit_char/emit_str` (L120-121); panic uses `kernel::log::begin_emergency()` (L123). `KlogService` confirmed in `kernel::log` (ring_buffer.hpp:28/107) so `kernel::log::KlogService::instance()` compiles verbatim; exactly one Klog mirror per byte/string preserved.
- [S2] F3 (FIFO under bounded drain) — RESOLVED. Safe path drains ≤512 then, if `pending_bytes()!=0`, enqueues new bytes via `ring_push` (L86/L115/L118); direct wire only when ring observed empty post-drain; ring-full = counted drop, never direct-ahead-of-backlog. Reorder claim qualified as cross-CPU cosmetic (L86/L159). CR/LF expansion lives in `Serial::putchar` (x86 serial.cpp:65-85), so moving wire routing into `console_tx.cpp` preserves it; debugcon branch replicated (L110).
- [S2] F4 (emergency drain-busy loss) — RESOLVED. Single shared `drain_one()` per-byte CAS on `s_read_pos` (r→r+1 after `seq==r+1`) used by ordinary and emergency drains (L91/L112/L114); `emergency_drain_reclaim()` never reads/waits on `s_drain_busy_`, bounded by `kConsoleTxCapacity`; guarantee honestly qualified (L92/L150): unclaimed published bytes emitted once; at most one in-flight ordinary-drainer byte delayed/lost + possible wire interleave.
- [S3] F5 (volatile vs atomics) — RESOLVED. Plain aligned zero-init POD (no `volatile`), every access via `__atomic_*` with explicit RELAXED/ACQUIRE/RELEASE (L13/L82/L108/L158); monotonic 64-bit positions, seq release-store / acquire-load, 64-bit CAS per CODING_STYLE §11.6.

## NEW S1/S2 CHECKS (r2-specific)
- Per-byte CAS vs live drainer: CAS on `s_read_pos` claims each byte exactly once (no double-emit); `seq` is producer-written only, drainers read seq + CAS read_pos (no seq corruption). Concurrent emergency/ordinary drain may reorder wire bytes — documented/cosmetic (L92/L159). No new S1/S2.
- Enqueue-when-pending under lock: `emit_char/emit_str` check `defer_required()` first (L115); unsafe (scheduler/spinlock/IrqGuard/IF=0/ISR) always `ring_push`, never drain/direct — no wire I/O under lock; enqueue is lock-free/bounded. Safe-point flush adds no lock rank; guard dtor and `unlock()` are mutually exclusive via `owns_` (scheduler_lock_guard.hpp:87-114), so no double flush. No new S1/S2.
- Latch indexing bounds / cross-arch: `cpu_index()` bounded as above on all arches; shared code, no asm/HAL edits; x86 debugcon routing preserved. No new S1/S2.
- Docs §8 / ipc.md §4 / console-urc / briefing SMP-panic text required by Steps 7/AFFECTED FILES (L65-68/L125) — present in plan.

## CHECKS SUMMARY
F1–F5: all RESOLVED (S1×1, S2×3, S3×1 cleared). New S1/S2: none. r1 REQUIRED PLAN CHANGES 1–6 all addressed. Retrieval artifacts retained (plan L18-27). Cross-arch shared-code shape and rollback/QE/station acceptance intact.

## REQUIRED PLAN CHANGES
None blocking. Optional non-blocking precision (S3): L92/L150 "every unclaimed queued byte ... exactly once" could note the stop case where `seq[r%N] != r+1` (L114, producer claimed write_pos but not yet seq-published) — diagnostic-only, behavior already documented in Step 2.

DECISION: APPROVED
