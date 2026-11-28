# PLAN-575-PMM-ATTRIB: attribute the PMM counter/bitmap accounting gap

**Issue:** #575 (R-MEM warn path + supervisor seam; Increments 1 `10aec6124` + 2 `1459b3eff` landed, audited). **Phase:** attribution only — NO code, test, worktree/main, ROADMAP/BUGS changes.
**Branch:** `main`. **Failing probe:** `mem_pressure_watermark_baseline` (class `mem_handover`, 14/15): drain-to-failure 19355 pages vs `free_pages_ref()` 48029 (~2.5x); counter != 0 at exhaustion. Station record K=28674.
**Status:** DRAFT — pending plan audit.

## Evidence sources (read-only)

- `src/kernel/memory/pmm.cpp`: `free_pages_` L63 + writers; `init()` L118-216; `rebuild_free_list()` L218-240; alloc L250-310/345-376/988-1028/1417-1453; free L1034-1075/1458-1474; `freeze_pools()` L537-652; `reserve_range()` L1106-1130; overlay L1545-1566; dead `init_err()` L1197-1259.
- `src/kernel/memory/pmm.hpp`: `free_memory()` L221-224; `free_pages_ref()` L300-304; window accessors L258-266; `WindowPages`/`compute_window_pages()` L230-256; bitmap accessors L286-299.
- `mem_pressure_notify.cpp` L63-80 (waterline capture/evaluate); `mem_pressure.cpp` L69-75 (latch/snapshot_reset, no waterline reset).
- `src/kernel/test/test_mem_handover.cpp` L1005-1095 (probe; asserts L1063/L1066), L760-837 (`kDrainCap=20000`), L181-205 — READ-ONLY.
- `src/kernel/test/test_isolate.cpp`: PMM capture L458-466; restore L1309-1317; overlay sites L851-853/L1408; rebuild L1417 — READ-ONLY.
- `kernel.cpp` L1316-1351 (`mem_size` from boot regions), L1362; `taskdefs.cpp:927` (boot freeze); `scheduler_tick.cpp:1141` (per-tick service_pending); `nexios_config.h` (BOOTSTRAP 0, STATIC_POOLS_ONLY 0, THRESHOLD_PCT 90, PAGE_TABLE_POOL 4096); `constants.hpp:49` (HHDM 128 MiB).
- `docs/specs/memory.md` §4-6.1: silent on `free_pages_` scope (verified no hit) — eventual invariant home.

## Invariants

- INV-1: every `bitmap_set(i)` paired with exactly one `--free_pages_`, every `bitmap_clear(i)` with exactly one `++free_pages_` (sites L153/159/187, L266/280/303, L367, L641, L1010, L1049, L1121, L1441, L1470). Counter is **span-scoped**: `free_pages_ == |{p in [0,total_pages) : !bitmap_test(p)}|` at quiescence.
- INV-2: alloc/free are **window-scoped** (`[window_base_page_, window_end_page_)`): fast path L257-308, colored L351-374, free rejects below window L1037/L1461, rebuild walks window only L229, freeze walks window only L592.
- INV-3 (gap): INV-1+INV-2 hold iff no out-of-window page is bitmap-clear; every clear out-of-window page is permanently counted and unallocatable (constant boot offset K).
- INV-4: isolate captures bitmap+owner+counter in one IrqGuard region and restores all three together — restore alone cannot disagree; only post-restore `post_snapshot_overlay_apply()` (sets bits, no counter adjust, L1545-1566, called L1408 before rebuild L1417) can.
- INV-5: each successful `alloc_page()` decrements exactly once ⇒ `free_pages_(end) == f0 - drained`; failing asserts encode `f0 == drained + K_final`, K_final = 28674 measured.
- INV-6: BOOTSTRAP==0 so freeze mark-and-decrement loop is compiled out; boot freeze sets flag + `g_handover_retained_total = free_pages_` only. Freeze ordering cannot explain this leg.
- Concurrency: `pmm_lock_` guards all writers; drain runs under test `arch::IrqGuard` with sanctioned order IrqGuard→pmm_lock_; latch calls are lock-free outside pmm_lock_. Census stops sit outside both regions; symbol reads only, no guest calls.
- Baseline boundary: waterline baseline captured at first tick-tail `service_pending()` after boot freeze, no reset seam — every comparison is against a boot-era denominator.

## Evidence (cheapest first)

1. **I1 local TCG repro:** `qemu_test.py --arch x86_64 --build debug --class mem_handover`. Record verbatim `take/free mismatch` line + `counter not zero` line, triple `(drained, f0, K)`, tally vs station (19355, 48029, 28674). Offsets are the object of study if absolutes differ (`mem_size` is boot-config dependent).
2. **I2 static 575-1/2 audit:** `git show --stat` + `-U3` per file for `10aec6124`, `1459b3eff`; classify hunks (a) dmesg/latch emit, (b) deny/latch call site, (c) supervisor slot/notify, (d) any write to `free_pages_`/bitmap/owner/frozen/handover/free-list heads. Class (d) empty ⇒ H-A dead as mechanism (boot-instant census executes before any warn path runs).
3. **I3 boot-instant census (t0, decisive):** GDB batch: break `PMM::init`, finish; read `total_pages_`, `free_pages_`, window bounds, `bitmap_size_`, `bitmap_`; host-side count `IN0` (clear in window), `OUT0` (clear outside); boot mem regions. Compute `X0 = free_pages_ - IN0`, `Δ0 = X0 - OUT0`. INV-1 ⇒ `Δ0 == 0`; nonzero ⇒ init-baseline bug, report as such.
4. **I4 suite-entry (t1) + drain-end (t2) census:** stop at test_mem_handover.cpp:1056 (guard closed, pre-asserts) + first-test entry; same symbol set; `IN1/OUT1/X1/Δ1`, t2 `IN2=0` expected, `free_pages_=K_final`. `Δ1==Δ0==0`, `X1==OUT1>0` ⇒ H-B; `Δ1>Δ0` ⇒ over-count beyond window — bisect via restore sequence (overlay at L1408 is the only bitmap writer there); `IN1-IN0` must equal boot+harness allocs and `free_pages_(t0)-free_pages_(t1)`.
5. **I5 discriminators (from I3/I4; revert matrix only if H-A alive):** (i) H-A = dynamic disagreement tracking warn activity, vanishing pre-575; H-B = `Δ1==Δ0==0`, `X1==OUT1` boot constant; H-C = `Δ0==0` but `Δ1>0` growing, or `IN1-drained != 0`. (ii) Pre-575 control only if `Δ0 != 0`: A-revert-style worktree reverting only I2-(b)/(d) pmm/mem_pressure hunks, keep API surface; read as counts only. (iii) pools1 leg non-discriminating by construction (`JARVIS_TEST_PASS()` at L1015 pre-drain; freeze-gate deny) — negative control only. (iv) H-C harness check: capture/restore symmetry (symmetric by inspection), overlay population at t1, waterline baseline not captured in-test (boot).
6. **I6 decision:** H-B (`Δ0=Δ1=0`, `X1==OUT1>0`, drained==IN1) ⇒ counter span-scoped vs window-scoped allocator; waterline inert when K ≥ 10% baseline (true for every -m 256M run all arches; off-x86 far larger) ⇒ **(b) production fix**, full chain, invariant `INV-PMM-1: free_pages_ == |{p in window : !bitmap_test(p)}|` in `PMM::init`, `free_memory()` truthful, docs invariant + consumer note, arch-neutral change with aa64/rv64 census legs. H-A (counter/bitmap writer in 575 hunks or control moves counts) ⇒ scoped dev fix, same chain. H-C (`Δ0==0`, `Δ1>0` from capture→rebuild window) ⇒ QE lane if producer is overlay/restore ordering (test-owned file), dev fix if kernel-side writer. Verdict must name one + falsified alternatives. 3-iteration cap, then Rule-D (lldb watchpoint on `free_pages_`, never aarch64 TCG; non-repro inconclusive).
7. **I7 deliverable:** single #575 comment (verbatim asserts, triple, t0/t1/t2 census table, I2 table, retrieval dispositions, verdict, split-off or closeable statement). Under H-B also file drain-cap headroom + baseline-staleness as S2 follow-ups (not #634/#635).

## Tests

- None this phase. Post-verdict QE stub specs: `pmm_free_counter_matches_window_bitmap`, `pmm_waterline_trips_below_threshold_after_real_drain`, `mem_handover_drain_cap_derived` (kDrainCap=20000 vs measured 19355 — 645 pages headroom).
- This phase: `mem_handover` only (x86_64 debug). Fix gate (later): mem_handover, core_memory, memory_vmm, buffer_pool, core_basic, selftest + arch_aa64/arch_rv64 + off-x86 mem_handover legs.
- Rows: repro `PASSED: 14 FAILED: 1`; control `STATUS: CONTROL-PRE575`; GDB census `STATUS: CENSUS-GDB` or `GDB-BATCH`. Timeouts: last mem_handover elapsed × 1.5.

## Risks

- [S1] INV-6 waterline inert wherever unallocatable-but-counted pages exceed 10% of baseline (all -m 256M runs; worse off-x86) — silent degrade to OOM path, the exact failure #575 prevents. Attribution + fix before #575 close; fix audit needs the K < 10% arithmetic proof.
- [S1] Closing #575 on test relaxation codifies a dead safety net — (c) forbidden unless census proves QE-restore producer.
- [S2] `free_pages_` semantic change ripples to `free_memory()` consumers (procfs meminfo, shell, stress/coloring/TLB/iommu tests) — single-point init, docs invariant, delta consumers re-run; `used` now includes non-HHDM RAM.
- [S2] Census breakpoint inside pmm_lock_/IrqGuard window deadlocks or tears — stops only at L1056 (guard closed) / post-init return; symbol reads only.
- [S2] kDrainCap=20000 vs measured 19355 (645-page margin) will false-red on growth — QE-owned follow-up, not #575.
- [S2] Waterline baseline staleness (no reset seam) can false-latch post-fix — separate S2, out of #575 gate unless validation trips it.
- [S3] Overlay counter leak if Δ1>0 — quantify; QE-owned file → report with population.
- [S3] Docs never state counter scope — INV-1/INV-3 are authority until fix documents.

## Retrieval (check-7)

- graphify "PMM free_pages counter bitmap watermark drain accounting" → 483 nodes, pmm community (USED).
- obsidian "575" → audits/plan-575.md (USED: parent plan).
- obsidian "575 watermark" / "PMM free pages counter" → 0 hits each (vault gaps, recorded).

## Open questions

- Fix shape (implementation, not attribution): window-scoped `free_pages_` (recommended: counter is allocator bookkeeping; test stays as written) vs span counter + new window accessor (needs QE re-scope).
