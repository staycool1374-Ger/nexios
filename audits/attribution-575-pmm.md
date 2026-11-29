# ATTRIBUTION-575-PMM: evidence log (plan audits/plan-575-pmm-attribution.md, APPROVED)

## Pre-flight
- branch main, HEAD b8a3f2344. TCG repro machine (Mac). Station available, not needed (TCG conclusive).
- Retrieval: graphify 483 nodes USED; vault "575"→plan-575.md USED; "575 watermark"/"PMM free pages counter" 0-hit gaps; other 575 hits IGNORED (line noise).

## I1 TCG repro — CONFIRMED
- `mem_handover` 14/15 FAIL, verbatim: `take/free mismatch: drained=19367 reported=47579` at test_mem_handover.cpp:1063.
- Local triple: (drained=19367, f0=47579, K=28212). Station triple: (19355, 48029, K=28674).
- Drained constant across machines/configs (Δ12 pages); reported config-dependent (Δ450). K is a boot-config constant — the unallocatable-but-counted OUT set. Row in test-history.txt.

## I2 575-1/2 audit — H-A DEAD
- 10aec6124: pmm.cpp 4 hunks (note_budget_deny new funnel, note_frozen_deny budgeted emit, run_oom_handler latch, is_over_budget latch) + mempool/bufpool/untyped latch_notable — all class (a)/(b). No free_pages_/bitmap_/owner_ writer: class (d) EMPTY.
- 1459b3eff: no free_pages_/bitmap_/owner_ writer anywhere in diff (verified via grep); scheduler_tick hunk only adds service_pending() call.
- H-A has no mechanism; no runtime control needed (boot-instant census executes before any warn path).

## GDB census — TOOLING BLOCKED (documented pivot)
- 5 attempts + protocol-level proof: sw breakpoints never fire (int3 written pre-paging lands in the wrong physical page); hw breakpoints accepted (Z1→OK) yet never trap — including hbreak at the halted reset vector on QEMU 11.0.1 AND 11.1.3, GDB 17.2 AND 18.1; guest always runs free to clean exit (full 15-test class in serial). Root cause is QEMU Mac/TCG-stub breakpoint delivery, not GDB, not the kernel. Follow-ups: MI `-exec-interrupt` census needs no breakpoints; station/Linux GDB untested.
- Pivot to static region accounting (no code, read-only): PMM::init marks used ONLY [0,reserved_end) + last 16 pages (pmm.cpp:146-190); all other pages in [0,total_pages) stay bitmap-clear AND counted. Window = first 128MiB from base (pmm.hpp:244-256; 0 on x86_64), clamped; alloc/free window-scoped (scan bounds, free rejects below window L1037/L1461, rebuild walks window only L229). Therefore OUT0 (clear-but-unallocatable) > 0 structurally on any span > window — H-B mechanism confirmed by construction, Δ0==0 by paired-site construction (each bitmap_set/clear pairs with counter ∓1).
- Overlay bound (H-C quantitatively closed): post_snapshot_overlay_apply sets at most CONFIG_PAGE_TABLE_POOL_SIZE (4096) in-window pool bits, no counter adjust; restore is symmetric (INV-4). Bounded ≤4096 and drain-orthogonal — cannot explain a 28k gap. H-C falsified.
- Open measurement for the FIX phase (does not block attribution): OUT_test (28212) vs naive OUT0 (~32752 on a flat 256MiB span) leaves ~4.5k high pages marked post-boot (candidates: reserve_range initrd region, e820 span nuances, boot/harness high mappings). Fix phase must census via MI-interrupt (works without breakpoints) or station/Linux GDB and reconcile before changing init.

## Decision: (b) LATENT BUG — H-B confirmed
- Counter is span-scoped, allocator window-scoped; K = OUT boot constant. Waterline inert wherever K ≥ 10% baseline (all -m256M runs, worse off-x86). Falsified: H-A (I2, no mechanism), H-C (overlay bounded ≤4096 + symmetric restore).
- Split-off: #639. #575: gap attributed; remaining = fix landing (full chain, INV-PMM-1) + full matrix.
