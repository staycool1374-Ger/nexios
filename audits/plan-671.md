# PLAN: #671 — `cross_teardown_boot_hhdm_clean` slot-257 red on station KVM: mechanism confirmation + premise-fix landing (x86_64, test-conditional)

**DEV-LANE CORRECTION TO PLANNER DRAFT (verified 2026-12-07, before audit):** the draft's claim "`testbed` (`b60a64c66e8b…`) already carries the conditional version" is FALSE — commit `b60a64c66e8b` does not exist in this repo, and `testbed:src/kernel/test/test_cross_arch.cpp` carries the SAME unconditional `:942` assert as main. Branch B therefore requires AUTHORING the premise fix on `testbed` (QE-owned; dev lane supplies the concrete spec below and must not edit test files), not merely landing it. Q1 RESOLVED by dev lane: gate tree for dev work is local `21a68093f` (batch tip; remote `origin/main` is `1fcaa25ad`, 3 local commits unpushed per Rule C — station work uses a dev scratch rsync'd to the pinned local SHA, never a push).

**Retrieval record (check-7).** graphify `query "boot device window PML4 slot 257 …"` (BFS d2/d3: `map_page_in_pml4`, `PciBdf`, `pci.hpp`, `VirtioTransport`, `mmio`, `pml4`) → USED for the MMIO/pagetable neighbourhood; notable negative: NO node anywhere names slot 257 (confirms no kernel-side "slot 257" contract). `shortest_path map_page_in_pml4↔pci_enumeration_bounded_time` → USED (path runs through the test — production never hardcodes the slot). Obsidian (`vault=jarvis`): `"PML4 slot 257 … firmware BAR"` → 0; `"HHDM pagetable"` → 0; `"651"` → only unrelated audit hits → disposition: doc truth lives in-repo (`docs/specs/memory.md:18,303-306,339`, landed by #651). Prior-art audit `audits/plan-651.md` read in full, USED as base mechanism verdict. Dev-lane code reads: `test_cross_arch.cpp:912-943`, `boot.asm` (PML4[0]/[256] only), `vmm.cpp:111` (zeroes 1-255/257-511), zero kernel references to slot 257; local `hal` 133/133 on tip `21a68093f` vs station 132/133 (platform gap confirmed).

## AFFECTED FILES (branch-selected by Phase-A verdict)

- `audits/plan-671.md` — this plan (audit input). No code.
- `docs/specs/memory.md` — verify-only, likely unchanged (§7.1 `:303-306`, window table `:339` already state firmware-conditional; touch only if Phase A disproves).
- **Branch B (premise/test — QE-owned, dev does not edit):** `src/kernel/test/test_cross_arch.cpp` — AUTHOR on `testbed` (not merely land): absent slot ⇒ `Logger::info("boot device window absent (no firmware 64-bit BAR >= 512GiB)")` + skip deep check; present ⇒ position-independent PMM-tracked walk (all populated PDPT children + their PD children checked, huge-bit ⇒ 1 GiB leaf, else descend + require tracked; equal-or-stronger than present-case asserts). Optional: `test_expected_counts.hpp:328` `hal` row 131 vs 133 executed (TCOUNT warn-only).
- **Branch A (production fix — only if Phase A flips to "kernel dropped a mapping"):** `src/kernel/arch/pci.cpp` (`pci_parse_bars` 64-bit decode `:560-581`, MSI-X map `:841-851`, `pci_scan_all`/`pci_msix_premap_all` `:384-399`); `src/kernel/driver/virtio_pci.cpp` (`virtio_map_mmio` `:41-69`, caller `:138-149`); `src/kernel/memory/vmm_map.cpp` (only if `get_table` zero-rule `vmm.cpp:276-284` provably eats a device table). Nothing else.

## INVARIANTS & CONCURRENCY BOUNDARIES

- **INV-671-1 (arithmetic):** `HHDM_OFFSET = 0xFFFF800000000000` (zero low-39 bits) ⇒ `PML4_idx = 256 + (phys >> 39)`, `PDPT_idx = (phys >> 30) & 0x1FF`. Slot 257 ⇔ `phys ∈ [512 GiB, 1 TiB)`; the test's `PDPT[256]` pins `phys ∈ [768 GiB, 769 GiB)` = firmware BAR placement, NOT kernel truth.
- **INV-671-2 (retention):** every PRESENT live-kernel-PML4 entry except `[0]`, `[256]`, `PRIV_SLOT` must be PMM-tracked; when slot 257 is present, its table pages and every populated child are PMM-tracked (the authored fix keeps this, position-independently).
- **INV-671-3 (no fabricated mappings):** no mapping with `phys >> 39 ≥ 1` without a real device BAR (rules out "always map slot 257" — S1 false contract).
- **INV-671-4 (fail-closed MMIO map):** unmappable HHDM MMIO returns non-OK + unwinds (`virtio_pci.cpp:54-63`, `pci.cpp:841-851`) with `[MAP-DROP]` / dmesg ERROR. ANY such tag in the station log triggers Branch A.
- **Concurrency:** none touched (read-only test walk under existing `JARVIS_TEST` + isolate; no IrqGuard/lock/alloc/Tracker delta; Branch B has no PMM/VMM path). Phase-A inspection is out-of-band QEMU HMP (no GDB+HMP — deadlock per LEARNINGS #200 (3)).
- **Station hygiene (LEARNINGS #668):** dev scratch `/home/arnold/dev671` + dev-owned container with `/dev/kvm`; NEVER touch `/home/arnold/jarvis_test`, `qe-*`, running `qe-station`; chown-back at session end.

## STEP-BY-STEP CHANGES

### Phase A — mechanism hunt (no product code; evidence only)

1. **Pre-flight (done by dev lane):** gate tree pinned to local `21a68093f`; remote `origin/main` is `1fcaa25ad`. Record SHA in the #671 work-begun comment; later legs pin SHA + ISO sha256.
2. **Files to read:** `boot.asm:24-28` + `init_page_tables` (`:65-115`); `vmm.cpp:60-118`; `vmm_map.cpp:168-278` (no phys-range rejection); `arch/pci.cpp:520-600` (MEMORY_64 decode), `:384-399`, `:800-859`; `virtio_pci.cpp:41-69,105-163`; `hal/apic.cpp:99-108` (LAPIC ⇒ slot 256 only, not a 257 candidate); `driver/ahci.cpp:915-952`; `qemu_test.py:80-107` (OVMF order), `:140-223` (argv/KVM detect).
3. **Station scratch bring-up:** ssh → `mkdir -p /home/arnold/dev671` → rsync pinned SHA (no push, Rule C) → own container (`ghcr.io/staycool1374-ger/nexios-env:v0.6.0`, `--device=/dev/kvm`, bind dev671) → safe.directory → record qemu version, OVMF path+sha256, host uptime/load.
4. **Reproduce (A-evidence #1):** container `build.sh` + `qemu_test.py --arch x86_64 --build debug --class hal` once, tee log. Require `[qemu] KVM active` line or run is void. Expect 132/1, only `:942`. Append history row. Grep for `[MAP-DROP]`, `virtio: failed to map cfg type`, `PCI: scanned`, `virtio: found device` — decides kernel-map-failure vs firmware-absence.
5. **Host-side firmware tap (A-evidence #2):** foreground QEMU from harness argv (`-monitor stdio`, `test-config = none`, same OVMF/`-m 256M`/devices/isa-debug-exit): `info pci` (32-bit vs 64-bit BARs — tests the #651 "no 64-bit BAR requester" claim), `info mtree -f`, CR3 + `xp /512gx` PML4 bitmap. No GDB simultaneously.
6. **Local control (A-evidence #3):** same HMP capture on Mac (Homebrew edk2) + known-green local `hal` 133/133. Tabulate per-BAR-page PML4/PDPT indices both hosts.
7. **Verdict table (gates Phase B):** station-no-BAR≥512GiB + slot-257-empty + Mac-BAR-present + no MAP-DROP ⇒ firmware-conditional empty, Branch B (primary expectation). Station BAR≥512GiB present but slot empty, or MAP-DROP/failed-map tags ⇒ Branch A (production, re-audit before code). Slot present in `xp` but test reports absent ⇒ A-investigate (VMM/test_isolate), not firmware.
   Fallback (scratch-only, never committed): one line per mapped page in `virtio_pci.cpp:54-63` + `pci.cpp:841-851` logging phys + slot (committed TEMP-DBG = audit S2).

### Phase B — fix branch

8. **B-1 (Branch B, expected): QE authors the premise fix on `testbed`** to the spec: absent ⇒ INFO + skip deep check; present ⇒ position-independent PMM-tracked walk (equal-or-stronger, huge-bit handled). Dev lane posts the Phase-A bundle + this spec on #671 and requests QE authoring; dev must NOT edit `src/kernel/test/**`. Then `testbed` → `main` merge + station legs (step 12).
9. **B-2 (Branch B, verification):** read the authored hunk against INV-671-2 (absent-skip cannot mask a dropped mapping — drops are reported by map-fail tags + dmesg; present path retains PMM-tracked at every level); confirm untouched regions byte-identical.
10. **B-3 (Branch A, only on verdict A):** fix at convicted site with INV-671-3/4 preserved (BAR-decode correction + fail-closed reject; no silent skips; NEVER a fixed slot-257 reservation). Full SIL 3 code audit + cross-arch build legs.
11. **B-4 (S3 hardening, optional):** one line per device at map site recording BAR phys + computed slot (single-shot, WCET-safe); production change ⇒ full audit.
12. **B-5:** close #671 only on green station + local gates with history rows + audit/evidence links; cross-reference #651.

## TEST STRATEGY

No new tests by dev. QE-owned durable coverage proposal (Branch A only): synthetic regression mapping fake BAR at `phys = 0xC00000000` into a cloned PML4, asserting slot-257/PDPT[256] chain + PMM tracking + teardown — firmware-independent.

| Leg | Host/build | Command | Expect |
|---|---|---|---|
| L1 | Mac debug | `--arch x86_64 --build debug --class hal` | 133/0 (done 2026-12-07, control) |
| L2 | Mac debug | `--arch x86_64 --build debug --class arch_cross` | green (fast burn-in) |
| S1 | station KVM debug | `--class arch_cross` | green (burn-in before 400s runs) |
| S2 | station KVM debug | `--class hal` ×3 identical ISO | 133/0 after testbed fix; 132/1 red-under-repair before |
| S3 | station KVM release | `--class hal` | release subset green |
| X1 | local/station | aa64/rv64 `--class hal` | 84/86 unchanged (`#else` arm untouched) |

`hal` policy: `expect_timeout 600`/`outer_timeout 1200`. Station protocol: one class per boot, full tee'd log, KVM-active line mandatory, load captured, identical binary per group, strays reaped, no `run_all_classes.sh` during diagnosis. History rows mandatory per run (`hal-testhistory.txt`, `arch-testhistory.txt`). No dev test-tree edits; station legs on QE checkout or dev scratch per owner direction (see Q3).

## SIL 3 / SAFETY RISKS

- [S1] Only on verdict A: silently dropped device-MMIO = live #PF in driver. Gate: MAP-DROP/failed-map greps; Branch B forbidden until absent; Branch A needs full audit.
- [S2] Phase-A QEMU vs QE containers (CPU/KVM contention). Mitigate: verify idle, one QEMU, load logged; `none`-boot captures (no timing-sensitive class).
- [S2] `hal` 400 s/run; wrong test edit burns 3×. Mitigate: `arch_cross` burn-in first, pinned ISO.
- [S2] Wrong-tree work — resolved: local `21a68093f` pinned (§correction).
- [S3] Scratch instrumentation leaking to commit — lives only in dev671; grep probe tag before any audit diff; #671 diff must be docs-only (or empty).
- [S3] Present-case coverage weakening — authored fix must be equal-or-stronger + PMM-tracked at every walked level (auditor need not re-derive).
- [S3] TCOUNT drift (`hal` 131 vs 133) warn-only; reconcile to avoid confusion.

## OPEN QUESTIONS

- **Q1 (resolved by dev lane):** gate tree is local `21a68093f`; remote `1fcaa25ad`. Station uses dev-scratch rsync of the pinned SHA (no push).
- **Q2 (blocking branch selection):** accept #651's guest-scan argument or require host-side `info pci`/`mtree`/`xp` proof? Dev recommendation: run steps 5-6 regardless (only evidence separating "firmware placed nothing" from "kernel dropped a mapping"; #651's "no 64-bit BAR requester" claim is suspect — modern virtio BARs are typically 64-bit).
- **Q3 (blocking last mile):** who authors on testbed / lands to main / runs S2-S3 — QE checkout or QE-authorised dev scratch? Owner-directed.

## OPTIONS

1. **Author testbed premise fix + Phase-A evidence bundle (recommended).** Cost: station Phase A + QE authoring + 3 station `hal` runs; risk: none to production (no code audit; docs truth-aligned); un-reds the only faithful host's gate; keeps PMM-tracked detector position-independent.
2. **Fix kernel (guarantee slot-257 window).** Rejected: fabricated unbacked mapping (INV-671-3), HHDM collisions, S1 false contract.
3. **Document gap, keep assert.** Rejected as final state: main gate stays red on the faithful host; fine only as trigger explanation (already in #651 docs).
4. **Hybrid (1 + B-4 map log).** Better observability for future firmware windows at the price of a small audited production diff — take only on Branch A or auditor request.

## CROSS-ARCH

Failing asserts compile only under `#if defined(CONFIG_ARCH_X86_64)`; `#else` arm asserts only PAGE_SIZE/ENTRIES + non-null kernel PML4 — untouched. Slot 257 is a 4-level x86_64 HHDM-continuation artifact; riscv64 documents its own slot 258, aarch64 its own window layout — neither has an x86 slot-257 story. Branch B touches zero kernel code. Branch A fix sites are shared TUs but x86-reachable only — obligation reduces to X1 build/`hal` legs.
