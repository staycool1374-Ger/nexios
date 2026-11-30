# Plan — #641: rv64 try_direct_switch never arms (planner v1, 2026-11-30)

## Defect
riscv64 try_direct_switch refuses every in-harness call at the
isr_nesting_own()!=0 conjunct (scheduler_switch.cpp:1178; bench oracles
refused_isr=2114, armed=0 over 400 trips). x86_64/aarch64 arm ~2000x in the
same flow. M3 bench slope gate red on rv64 (300=tick path) vs green x86 (33)
/ aa64 (0).

## Conviction target (evidence first, Step 2 verdict table)
- V-A (primary): aggregate foreign-frame carry — a committed rv64 switch
  abandons the outer trap frame's +1 without rebase (x86 drops it at
  isr_stubs.asm:418-421; rv64 has no equivalent), so task context reads
  stale depth and every strict !=0 check refuses. Evidence: nesting>=1 at
  refuse site with in_syscall_trap_level()==false + [NEST] BLOCKED/utrap
  census matching depth + inc==dec+live frames. => Fix A.
- V-A2 (leak): inc>dec with no parked utrap task covering the delta =>
  localize unbalanced pair first, NO rebase stacked on it.
- V-B (boot carry): depth>=1 at first task entry, zero utrap/recv, inc==dec
  => HALT, planner re-scope (post-normalization boot trap with skipped tail).

## Fix A (V-A only)
riscv64/syscall_entry.S committed-switch path: set isr_nesting_depth=1
immediately before the shared tail dec (la t0; li t1,1; sd t1,0(t0)),
after `sd zero, save_rsp_to` (:363), before re-derive block (:376).
Reached ONLY on committed path (not gen_skip/abort/defer-a0==2). New
normative INV-NEST-2: every committed switch rebases to 1 so the tail dec
lands on 0 (x86 parity; aa64 never increments).
- Docs: cpu_context.hpp isr_nesting_own contract; syscall_entry.S comments
  (:219-238, :462-478 — g_depth_sat now expected noise for resumed absorbed
  frames); irq-preemption-contract.md INV-NEST-2; test-harness.md §5.2
  state line (no ISR-conjunct waiver needed); irqguard-ledger.md class-A row.
- No test files. No x86_64/aarch64 file touched (bit-identical by
  construction). No C++ store added (sole writers unchanged); SIE==0 at
  insert point; t0/t1 dead there.
- Contingency 8c (audit-rejected-as-invasive ONLY): DEBUG-only
  direct_switch_isr_waivable seam + 12th oracle waived_isr (fully specified,
  not the default).

## Validation
Static walk of rv64 apply block (:272-429) + 3-arch build + check-style 0.
rv64 debug: bench (refused_isr->~0, armed~=2000, slope<<300), ipc_core, ipc,
core_sched, hal; rv64 release run_all_classes; x86_64+aarch64 bench+ipc_core
bit-identical vs pre-change capture; x86_64 release run_all_classes.
Side-condition census (document + file follow-ups, NO scope creep):
classify() (irq_contract:38), TLS publish (scheduler_registry:318),
lock-park admission (global_state:1678), terminal refuse (:60/:118) — all
flip toward x86 semantics, verified via classes; FILED #644 (stale
SyscallTrapScope false positive); FILED #645 (M3 production reachability
from syscall context, all arches). Release legs blocked by #643.

## Risks
S1: rebase on non-committed branch (mit: placement + static walk + inc/dec
recensus); absorbed-frame resume deficit (mit: saturating dec already,
per-context bound, x86 model, post-fix census); production semantic flip on
rv64 for every strict consumer (mit: census + classes, all toward x86
semantics). S2: g_depth_sat meaning change (mit: doc notes); stale
SyscallTrapScope (mit: separate issue); x86/aa64 drift (mit: zero edits +
field-identical gates). S3: plain-global RMW (pre-existing, single-hart
SIE-masked, ledger row); .Ltrap_park unchanged (documented); production
fast path may stay syscall-unreachable (stated on issue, follow-up filed).
