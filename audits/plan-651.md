# PLAN: #651 — PML4 slot 257 is the firmware-dependent HHDM continuation, not a boot invariant (Decision B: QE test premise)

Source: planner subagent (dev-lane pipeline: plan → plan audit → implement → code audit).
Investigation read-only; **no source and no test file changed**. Only artifact written: this file.

**Objective.** Explain why `cross_teardown_boot_hhdm_clean` fails 3/3 on station KVM
(`test_cross_arch.cpp:942`, `PML4[257]` not PRESENT in the live kernel PML4) and pick a
remedy shape that respects the dev/QE lane split (dev cannot edit `src/kernel/test/**`),
3-arch parity, and "no push without order".

**Scope in.** `docs/specs/memory.md` (dev-owned doc truth: the slot-257 condition), the
QE handoff spec posted on #651 (testbed lane owns `src/kernel/test/test_cross_arch.cpp`),
this artifact.
**Scope out.** No `src/kernel/**` production edit, no `src/kernel/test/**` edit by dev,
no `test_expected_counts` row edit, no QEMU/firmware/harness change, no PMM/VMM/
compose-gate behaviour change. **Non-goals: #648, #650, #652, #653, #654 untouched.**

## MECHANISM VERDICT (file:line evidence)

The test's premise — "there is a boot device window that must be populated at PML4 slot
257" — is **wrong as an unconditional invariant**. Slot 257 is not a dedicated mapping:
it is the **HHDM continuation slot**, reached only for physical addresses in
`[512 GiB, 1 TiB)`.

1. Arithmetic. `HHDM_OFFSET = CONFIG_HHDM_OFFSET = 0xFFFF800000000000`
   (`src/kernel/nexios_config.h`, `src/lib/constants.hpp:39`) has **zero low-39 bits**, so
   for `VA = HHDM_OFFSET + phys`: `PML4_idx = 256 + (phys >> 39)`,
   `PDPT_idx = (phys >> 30) & 0x1FF`. Slot 257 ⇒ `phys >= 0x8000000000` (512 GiB). The
   test's own deep-check index `PDPT[256]` pins `phys ∈ [768 GiB, 769 GiB)`.
   Nothing in the tree names 257 except the test and the boot-layout doc line that says
   slot 257 is *zeroed* (`docs/specs/memory.md:18`).
2. Boot leaves it empty by design. `boot.asm:74-75` sets only `PML4[256]`; `VMM::init()`
   explicitly zeroes `PML4[1..255, 257..511]` — `src/kernel/memory/vmm.cpp:111-118`
   ("Zero unused PML4 entries [1-255, 257-511]"). So no boot-time mapping survives into
   slot 257: **the slot can only appear post-`VMM::init`**.
3. The only writer capable of creating it is a driver MMIO map of a 64-bit BAR.
   `pci_parse_bars` decodes MEMORY_64 BARs into a full 64-bit address
   (`src/kernel/arch/pci.cpp:560-581`), and `virtio_map_mmio` maps each page as
   `VMM::map_page_err(HHDM_OFFSET + page, page, false)` at 4 KiB granularity
   (`src/kernel/driver/virtio_pci.cpp:54-63`; same shape `src/kernel/driver/ahci.cpp:943-952`).
   A BAR `>= 512 GiB` therefore builds a **PDPT→PD→PT (3-level, 4 KiB) chain under
   PML4[257]** — exactly the "stable PMM-tracked 3-level window mapping 16 KiB PCI MMIO"
   recorded empirically on #199 (comment 5751641755, 2026-09-20) and reproduced in the
   historical baseline serial log `misc/test-baseline-737.log:5198-5201`
   (`[257] PDPT=0x...` present).
4. Presence is therefore **firmware/enumeration-dependent**: it exists iff the host
   firmware (OVMF) assigned some device a 64-bit BAR at/above 512 GiB that a driver then
   HHDM-mapped. `qemu_test.py:209-222` keeps the machine flags identical (pc/i440fx,
   `-m 256M`, OVMF pflash, `virtio-net-pci`/`virtio-rng-pci` with `disable-legacy=on`);
   the KVM branch (`qemu_test.py:153-160`) changes only accel/CPU model — **but the OVMF
   build on the station is a different artifact from the Mac's homebrew edk2, and BAR
   placement is the firmware's choice.** The station's firmware placed nothing at/above
   512 GiB ⇒ slot 257 empty ⇒ assertion red. That is a *legitimate* empty state.
5. "Recent boot-mapping change dropped it" is **disconfirmed by file scope**: #639 touched
   `pmm.{cpp,hpp}`, `docs/specs/memory.md`, `procfs.cpp` (`audits/plan-639-pmm-window.md:6-9`);
   #634 touched `boot_sdf.{cpp,hpp}`, `dmesg_catalog.hpp`, two docs
   (`audits/plan-634.md:4-8`). Neither plan touches `vmm*.cpp`, `arch/pci.cpp`,
   `driver/virtio_pci.cpp` or `driver/ahci.cpp` — no mapping site was removed or gated.

## CANDIDATE SHAPES & DECISION

| Shape | Change | Tradeoff | Audit / S1 impact |
|---|---|---|---|
| **A — kernel maps the window unconditionally** | add a fixed `HHDM+512 GiB` reservation at boot | fabricates a mapping with no backing device; collides with real device maps; invents a new kernel invariant to satisfy a test | **Rejected** — S1-class false contract, plus an audit S1 (unbacked mapping / MMIO aliasing). No correctness requirement exists for it. |
| **B (recommended) — test premise made conditional** | QE edits `test_cross_arch.cpp` (testbed): slot 257 absent ⇒ pass with a serial note; present ⇒ keep the absent-or-PMM-tracked deep walk, but position-independent (no hardcoded `PDPT[256]`) | matches the doctrine already recorded for this very test family (LEARNINGS #199: "live tables are not boot-pristine; absent-or-tracked + round-trip equality is the right invariant"); removes a Mac-host-specific expectation; costs a QE cycle on a slow class | No production code touched → no SIL 3 code audit; S1 impact zero (assertion precision unchanged where the window *is* present). Keeps the real leak detector (PMM-tracked requirement) intact. |
| **C — station/environment quirk, keep the assert** | document "station firmware places no BAR ≥ 512 GiB; expected red on station" | leaves main's authoritative gate red on the only host that can run `hal`; no host can then serve as a control; #651 stays open forever | **Rejected as final state** — acceptable only as the *explanation* of the trigger, not as the fix. An S2 test permanently red on the reference host trains everyone to ignore it. |

**Recommendation: B, with C as the recorded trigger.** Slot 257 has no architectural
presence guarantee; the kernel invariant that *does* hold is the one the test already
encodes in its first loop (`test_cross_arch.cpp:927-936`: any populated entry must be
PMM-tracked). The unconditional PRESENT assertion at `:942` and the hardcoded
`PDPT[256]` index at `:950-963` over-specify a **host firmware BAR placement** as kernel
truth.

## AFFECTED FILES
- `audits/plan-651.md` — this artifact (planner/dev lane).
- `docs/specs/memory.md` — **dev-owned, the only production-tree edit in this plan**: §7.1
  bullet list (~line 250-261) gains a bullet documenting that driver MMIO is HHDM-aliased
  and that a 64-bit BAR `>= 512 GiB` populates the HHDM's next PML4 slot (257 on x86_64),
  whose presence is firmware-dependent and **not** an invariant; plus one row in the
  private-kernel-half window table (~line 283) with the same statement. Doc-truth only.
- `src/kernel/test/test_cross_arch.cpp:939-963` — **QE-owned (testbed lane, NOT this
  lane)**; change specified in "STEP-BY-STEP CHANGES" step 4, executed by QE.
- `docs/specs/*` others — none. `src/kernel/**` production — **none**.
- `src/kernel/test/test_expected_counts.hpp:328` — **QE-owned**, only if the `hal` row is
  stale (see Open Questions Q2).

## INVARIANTS & CONCURRENCY BOUNDARIES
- **INV-651-1 (unchanged, re-stated):** every present non-slot-257 entry in the live kernel
  PML4 is PMM-tracked (`test_cross_arch.cpp:927-936`); this plan does not weaken it.
- **INV-651-2 (corrected):** slot 257 presence is *conditional* on a firmware-assigned
  64-bit BAR at/above 512 GiB being HHDM-mapped by a driver. **When present**, its table
  pages and every populated child entry must be PMM-tracked (that half of the assertion is
  retained verbatim by the QE edit).
- **INV-651-3:** no mapping with `phys >> 39 >= 1` may be created without a real device
  BAR behind it (rules out shape A).
- **Concurrency boundaries:** none touched. The doc note is comment-only; the QE edit is
  test-body-only and runs in the existing `JARVIS_TEST` context with `test_isolate`
  snapshot/restore. No `IrqGuard`, no lock ordering, no IRQ-off window, no allocation,
  no `ResourceTracker` accounting change, no PMM/VMM code path.
- **Arch parity:** the assertions live inside `#if defined(CONFIG_ARCH_X86_64)`
  (`test_cross_arch.cpp:913`); the `#else` arm is untouched, so aarch64/riscv64 `hal`
  counts (84/86, `test_expected_counts.hpp:328`) are unaffected. No kernel change ⇒ no
  cross-arch implementation obligation arises; the doc note is arch-neutral (names the
  x86_64 slot as an instance of the HHDM rule).

## STEP-BY-STEP CHANGES
1. `docs/specs/memory.md` §7.1: after the "HHDM direct map" bullet (~line 251-252), add a
   bullet: driver MMIO (PCI BARs) is mapped as `HHDM_OFFSET + phys` in 4 KiB pages by
   `virtio_map_mmio`/`ahci`; a MEMORY_64 BAR at/above 512 GiB therefore lands in the next
   HHDM PML4 slot (257 on x86_64), created post-`VMM::init` (which zeroes it,
   `vmm.cpp:111-118`); **presence is firmware-dependent and is not a boot invariant**;
   when present, the slot's tables are PMM-tracked pool pages.
2. `docs/specs/memory.md` private-kernel-half window table (~line 283): add a row
   `| HHDM continuation (phys >= 512 GiB, PML4 idx 257 on x86_64) | 257 | PDPT/PD/PT |
   inherited by value from the live kernel PML4 | by value | n/a |` with a footnote that
   the slot exists only when firmware placed a 64-bit BAR there.
3. Post the QE handoff spec on #651 as a comment (dev → QE lane), containing exactly:
   - **Finding:** slot 257 = HHDM continuation for phys ∈ [512 GiB, 1 TiB), created only by
     a driver HHDM map of a firmware-assigned 64-bit BAR (`virtio_pci.cpp:54-63`,
     `pci.cpp:560-581`); `VMM::init` zeroes it (`vmm.cpp:111-118`).
   - **Required edit (testbed):** in `test_cross_arch.cpp` replace the unconditional
     `:942` assertion with: if `pml4[257]` absent → serial note
     `"boot device window absent (no firmware 64-bit BAR >= 512GiB)"` and continue past the
     deep check (no assertion); if present → keep `PMM::is_allocated(pdpt_phys)` (`:947`),
     then derive the populated PDPT index by scanning `j = 0..511` instead of hardcoding
     `256` (`:950-963`), and for each present `pdpt_w[j]`: child PMM-tracked; if the child
     is a PD (not a 2 MiB leaf) then each present `pd[k]` is either a tracked PT or a huge
     leaf. The first loop (`:927-936`) and lines `:1016-1021` stay byte-identical.
   - **Must not change:** `pml4[0]` / `pml4[PML4_KERNEL_START]` asserts (`:937-938`),
     PDPT[0]-chain asserts (`:983-1014`), `ResourceTracker` snapshot/restore usage, and
     any `#else` arch arm.
   - **Evidence to capture on the station before the edit:** QEMU `info pci` / `info mtree`
     from a manual boot (`-monitor stdio`, recipe `docs/clion-setup.md` §4) proving all BARs
     sit below `0x8000000000`, plus the OVMF file path/version; attach to #651.
4. (QE lane, after the plan audit is green) apply the edit from step 3, update the `hal`
   row in `test_expected_counts.hpp:328` only if Q2 below shows it stale, and report counts.

## TEST STRATEGY
Verification matrix (station leg is authoritative; the Mac cannot run `hal` —
STALL-UNRECOVERED, TCG too slow):

| Leg | Host | Command | Expect |
|---|---|---|---|
| V0 | dev | `tools/meson/build.sh` + `make check-style` | build green, style Errors 0 (doc-only diff) |
| V1 | station KVM | `python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class hal` ×3 | 133/0 each (registry count; see Q2), identical binary, TIME ~395-424s/run |
| V2 | station KVM | `... --arch x86_64 --build debug --class arch_cross` ×1 | 27/0 (`test_expected_counts.hpp:274`) |
| V3 | station KVM | `... --arch x86_64 --build release --class hal` ×1 | release subset green (`test_cross_arch.cpp` has no `CONFIG_DEBUG` guard, so the release leg matters) |
| V4 | Mac (local control) | `... --arch x86_64 --build debug --class arch_cross` ×1 | 27/0 — the only x86_64 class Mac TCG completes for this file |
| V5 | Mac (local) | `... --arch x86_64 --build debug --class hal` | **expected STALL-UNRECOVERED** (documented, non-blocking, not a regression signal) |
| V6 | either | `... --arch {aarch64,riscv64} --build debug --class hal` | 84/86 unchanged — proves the `#else` arm is untouched |

New tests: **none authored by dev** (test sanctity). QE's change is a premise correction
inside an existing test, not a new test; if QE wants regression coverage for "window
present ⇒ tracked", the existing deep-check already is it.
Existing classes to run (rationale): `hal` (contains `arch_cross`, the failing test's
aggregate — the only place the assertion executes), `arch_cross` (fast isolated control,
27 tests), plus the release `hal` leg for build-config coverage. `pt_merge`/`pml4`/
`memory_vmm` are **not** required (no VMM code changed; those classes exercise
clone/merge/restore, none of which this plan touches).

**Identical-binary rerun rules (V1).** All three runs must use the same artifact: record
`sha256sum` of the debug ISO and the QEMU version + OVMF path in the #651 comment before
run 1; no source, doc, config or env change between the three runs; a run counts only if
the harness prints a PASS/FAIL summary (a TIMEOUT/STALL does not count and is reported as
`STATUS: TIMEOUT` in the test-history row). If the three runs are not 3/3 identical,
halt and report — that is an environment flake, not a verdict.

## SIL 3 / SAFETY RISKS
- [S3] Correcting the assertion could mask a genuine dropped mapping (a driver's MMIO map
  silently failing) — mitigation: the retained half of the assertion (present ⇒ PDPT/PD/PT
  PMM-tracked) plus #366 Q1a's fail-fast map errors (`virtio_pci.cpp:56-62` returns false
  and unwinds on map failure, so a dropped map makes the device probe fail loudly, not
  silently). The doc note records the discriminator.
- [S3] The doc note could be read as "slot 257 may be mapped arbitrarily" — mitigation:
  INV-651-3 states no mapping may exist without a real device BAR behind it; shape A is
  explicitly rejected.
- [S3] Hardcoded `PDPT[256]` replaced by a scan could drift into a permissive walk —
  mitigation: the scan must keep the PMM-tracked requirement at every present level
  (no "absent is always fine at inner levels" without the tracked check).
- [S2] `hal` is the slowest class (395-424s/run on the station); a partially-correct test
  edit costs a full 3× cycle — mitigation: use `--class arch_cross` first on the station
  (fast, same test file) to burn in the edit, then run the 3× `hal` gate.
- [S1] **None.** No production code, no concurrency boundary, no PMM/VMM accounting, no
  assertion masking in production paths; the sole production-tree edit is a docs file.

## OPEN QUESTIONS
- **Q1 (blocking only for the issue's "why on station" narrative, not for the fix):** the
  exact BAR address the station firmware would need — confirm empirically with host-side
  `info pci`/`info mtree` that no BAR is `>= 0x8000000000` on the station, and record the
  OVMF path/version vs the Mac's. If a station BAR *is* at/above 512 GiB while slot 257 is
  empty, the verdict flips to shape A (a real dropped mapping) and this plan must be
  re-audited before any code is written.
- **Q2:** `test_expected_counts.hpp:328` declares `hal` = 131 (x86_64 debug) while the
  station run reports `PASSED: 132 FAILED: 1` (133 executed). QE must print the live
  registry count (`list_tests.py`/`--class hal --list`) and reconcile the row in the same
  testbed cycle if it is stale — otherwise the green leg trips an unrelated count gate.
