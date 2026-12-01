# Plan — #640 DEV seam: INV-S11 sink accessor + M5 task accessor
# (planner v1, 2026-11-30)

## Deliverable (narrow, purely additive, no behavior change)
1. supervisor.hpp: `struct TaskControlBlock;` forward decl (after
   `namespace kernel {`); ON branch: `void service_pass(TaskControlBlock
   *self, uint64_t pulse);` (NO noexcept — definition has none) after
   service_pending() + `TaskControlBlock *task() noexcept;` after
   alive(), each with contract doc-block (service_pass: non-null live
   TCB precondition + caller contract, pulse MEMP-prefix select, effects
   = per-role pressure_count + DAEMON WARN only (#634 defers fail-safe),
   FULL pass incl. DeathNotify drain + restart decision, no concurrent
   runs with the M5 task's own pass; task(): id+gen re-resolved every
   call, nullptr when absent/dead/recycled, borrowed-never-pin,
   re-resolve after any blocking point, non-const matches find_task
   precedent so no const_cast); OFF branch: mirrored no-op inlines
   (unnamed params) + nullptr task() stub.
2. supervisor.cpp: `TaskControlBlock *task() noexcept { return
   resolve_sup(); }` after alive() (+2-line comment). Nothing else
   touched (resolve_sup/owns_restart/alive/service_pass/main byte-identical;
   task.hpp already included).
3. docs/specs/oom-rt.md §6: one sentence naming the test-drivable seam
   (task() + service_pass(), full-pass not sink-only, OFF no-op).

## Invariants
I1 single resolver (task()!=nullptr ⟺ alive()); I2 lock-free (relaxed
loads + lock-free find_task, no new lock/IRQ window, tick-callable);
I3 generation validity (id+gen+magic+liveness, §12.1/12.2, mirrors
mem_pressure resolve); I4 borrowed pointer (re-resolve, documented);
I5 OFF/ON symbol parity (config gate, not debug gate — §6 untouched);
I6 signature identity (no noexcept — ill-formed otherwise); I7 no
allocation/no new failure path; I8 production call sites frozen
(resolve_sup NOT renamed — wrapper only); I9 arch-neutral (no arch ifs).

## Validation
check-style 0; build.sh x86_64+aarch64+riscv64 debug (ON leg) + release
(OFF leg) — 6 links; nm ON shows both symbols / release shows none;
syntax-only probe compile ON+OFF (scratch, deleted); classes: supervisor
8/8 x86_64 debug (+aa64/rv64 debug), mem_handover 20/20 x86_64 debug only,
servers 83/83 x3 debug, x86_64 release selftest + run_all_classes release
legs; rows auto-appended.

Open question resolved: mem_handover 3-arch gate — counts row on main is
{20,0,0} (x86-only per-arch lists); dev lane accepts 3-arch link +
supervisor 8/8 + servers 83/83 x3 + x86_64 mem_handover 20/20 as parity,
citing QE's testbed 20/20 x3 rows; the row update (if wanted) is QE-owned.

## Risks
S1: signature drift (mit: verbatim copy, 6-leg build gate); task() without
recheck (mit: single-expression wrapper over resolve_sup). S2: full-pass
side effects from harness (drain steals records, restart decision,
preempted concurrent pass — mit: contract docs + recommend drive shape B
to QE + monotone-not-equal asserts; no production callers so shipped
behavior unaffected); non-const return (mit: precedent + no-const_cast,
contract); borrowed-across-reschedule (mit: doc, O(1) re-resolve);
OFF-branch divergence (mit: mirrored stubs, release-leg compile of
includers cap_broker/scheduler_tick/taskdefs). S3: docs drift (mit: single
sentence); pre-existing sink shape untouched deliberately (all-role bump,
(void)record_now, no fail-safe — scope, not oversight); diff hygiene
(3 files, no tests/config/counts).
