# PLAN: #655 — release link broken by testbed #634 SDF probes against config-gated-out boot_sdf.cpp definitions

## PREAMBLE (objective / scope / mechanism verdict / candidates / recommendation)

**Objective.** Make `build/meson-*-release` link on all three arches again, without touching a single
test file and without changing production-release behaviour.

**Scope IN.** `src/kernel/task/boot_sdf.{cpp,hpp}` (the config-gated TU) + one documentation paragraph.
**Scope OUT.** No `test/` hunks (dev lane, test sanctity), no meson / `test-policy.tsv` edits,
no caller-guard edits in `taskdefs.cpp` / `driver_pds.cpp` / `block_srv.cpp` / `vfs_srv.cpp` /
`terminal.cpp` / `supervisor.cpp`, no renumbering of test registrations, no change to any
`sdf_check_*` / row-metadata semantics.

**Retrieval artifacts (PROMPT-audit check 7).**
- `graphify query "boot_sdf sdf_row sdf_compose sdf_role_cap ... guard CONFIG_DRIVER_PD"` → used for the
  call graph of the sdf_* surface (also showed the graph lags the tree: it reports `sdf_compose()` at
  `boot_sdf.cpp:94`; the files are the current text, per staleness doctrine).
- `graphify query "release test registry TF_RELEASE test_cap_broker test_sdf_bounds"` → confirmed the
  test TUs are compile-list members, not registry-gated (verified in `src/meson.build` below).
- `obsidian_search_vault "sdf"` → `audits/design-193-memmgr.md` (SDF row / untyped-quota background),
  `audits/design-review-562-code-r1.md` (config-surface review precedent). Disposition: background only;
  no prior finding contradicts this plan.

**Mechanism verdict (file:line evidence).**
1. The guard at `boot_sdf.cpp:3-9` is a 17-term OR over `CONFIG_DRIVER_PD_*` / `CONFIG_*_SRV` /
   `CONFIG_PROC_MGR` / `CONFIG_SERIAL_TX_SHM`. Every term defaults to **0** in `nexios_config.h`
   (:707-708 PD_SERIAL, :1933-1934 VFS_SRV, :1868-1869 CAP_BROKER, :657-658 TIMER_SRV, :680-681
   SYNC_SRV, :716 SERIAL_TX_SHM …) **except `CONFIG_PROC_MGR`, which is 1 on DEBUG and 0 on release**
   (`nexios_config.h:1899-1905`). So the region compiles in debug *only because of `CONFIG_PROC_MGR`*
   and is compiled out in release. That is the entire debug-vs-release asymmetry: the build type only
   adds/removes `-DCONFIG_DEBUG` (`build/meson-x86_64/build.ninja:2458` vs
   `build/meson-x86_64-release/build.ninja:498`); there is no `config_defs` override in either dir.
2. The TU has **three** regions, not one. Gated region 1 `3-721`: includes, `mint_one`, `rollback`,
   `sdf_shm_tx_phys`, `sdf_role_frame`, **`sdf_row` 315-595**, **`sdf_zero_caps_allowed` 597-609**,
   **`sdf_policy_only` 611-621**, `capture_block_topology` 623-682, **`sdf_role_cap` 694-708**.
   Unconditional region `723-930` (`sdf_role_bounds` 728, `sdf_check_bounds` 757,
   `sdf_role_restart_class` 800, `sdf_role_failsafe` 831, `sdf_role_channels` 863,
   `sdf_check_composition` 876 — the #563 seam, commit `1bd83c74d`). Gated region 2 `932-1135`
   (`sdf_compose` 945-1091, `sdf_rebind` 1093, `pd_owns_device` 1099). Region ends: `#endif` at
   **`boot_sdf.cpp:721`** and **`boot_sdf.cpp:1135`**.
3. Release therefore emits exactly six `T` symbols (`build/meson-x86_64-release/kernel.map:43344-43366`):
   `sdf_role_bounds`, `sdf_check_bounds`, `sdf_role_restart_class`, `sdf_role_failsafe`,
   `sdf_role_channels`, `sdf_check_composition`. The five the tests reference and release lacks are
   `sdf_row` (315), `sdf_zero_caps_allowed` (597), `sdf_policy_only` (611), `sdf_role_cap` (694),
   `sdf_compose` (945).
4. Production release **does** need this TU, but only the metadata half: `taskdefs.cpp:804-822` runs the
   INV-MK-2 composition check unconditionally and says so in-code — *"The call is legal in every build
   (bound helpers compile unconditionally)"* — so `sdf_check_composition` transitively needs
   `sdf_role_bounds` / `sdf_role_restart_class` / `sdf_role_failsafe`. Every other production caller
   is knob-gated (`taskdefs.cpp:718-722` BLOCK_SRV capture; `taskdefs.cpp:966` compose;
   `driver_pds.cpp`, `block_srv.cpp`, `vfs_srv.cpp` per-role knobs; `terminal.cpp:54,113` behind
   `CONFIG_DRIVER_PD_SERIAL`). Empirically the release undefined set carries **only test TU refs** — no
   production TU references the gated half — so the six unconditional helpers are sufficient (in fact
   more than sufficient: `sdf_role_channels` / `sdf_check_bounds` are uncalled in release).
5. Test TUs enter the release link because `src/meson.build:20-41` puts **every**
   `src/kernel/test/*.cpp` into `generic_srcs` with no build-type filter; only the *registry* filters
   (`TF_RELEASE`, `src/lib/test.cpp:504`). The failing TUs are pulled by the **`capability`
   aggregate** (`test_registry.cpp:1248-1270`), which runs `run_cap_broker_group()` and
   `run_sdf_bounds_group()` — and `capability` *is* one of the 26 gate classes
   (`scripts/run_all_classes.sh:43`). Consequence: the debug leg of `capability`
   (`run_debug` → `run_filtered(0)`, `src/lib/test.cpp:684-686`) executes
   `broker_b6_sdf_bind_compat` (`test_cap_broker.cpp:195-210`) and
   `failsafe_compose_refuses_undeclared_row` (`test_sdf_bounds.cpp:138-187`) — both
   register via `JARVIS_REGISTER_TEST` (TF_KERNEL-only), so the release legs
   (`run_release` → `run_filtered(TF_RELEASE)`, `src/lib/test.cpp:504,692-694`)
   register-but-skip them. This one fact rejects every "stub returns the
   fail-closed value" design (stubs fail the debug leg at
   `test_cap_broker.cpp:198` / `test_sdf_bounds.cpp:185`); the release legs prove
   link + TF_RELEASE no-regression, not metadata truthfulness.
6. Precedent in-file: commit `1bd83c74d` ("#563 QE seam: compile pure SDF bound helpers unconditionally
   … Compose machinery stays gated; no behavior change (pure functions, no new callers); no test files
   touched") already lifted `sdf_role_bounds` / `sdf_check_bounds`. Test-side precedent also exists
   (`test_driver.cpp:524,552` + registrations `920-924` behind `#if CONFIG_SERIAL_TX_SHM`) — but it is
   testbed/QE-owned.

**Candidate shapes.**
- **A (recommended) — extend the #563 seam.** Hoist the *config-independent* surface above the guard
  (`sdf_row`, `sdf_zero_caps_allowed`, `sdf_policy_only`, `sdf_role_cap` plus the six `g_block_*`
  cells and the three role-slot tables they read) and split `sdf_compose` into an unconditional
  **refusal prologue** plus a knob-gated **mint tail** whose `#else` arm fails closed. One guard
  expression, one source of truth, no duplicated logic. Production release: identical behaviour,
  ≈+1.0–1.7 KB `.text`, ≈+1.5 KB `.bss` (no image bytes for state). Debug: same statements, new
  addresses. The debug `capability` leg then runs both tests *truthfully* and passes; the release
  leg proves link + TF_RELEASE no-regression.
- **B — guard the test call sites/registrations** with the same condition (pattern of
  `test_driver.cpp:524/552/920-924`). Correct long term but **unavailable to the dev lane** (test
  sanctity: `src/kernel/test/` is QE-owned on `testbed`), and it makes class counts build-dependent
  (`k_expected_counts` is arch-only, `test_expected_counts.hpp:344-354`): release `cap_sdf` would
  report 2 vs expected 3 → `[TCOUNT]` WARN + TEST+2 dmesg (not a hard failure). Documented only.
- **C — drop the guards entirely (always compile the TU).** Minimal diff and it would link, but it ships
  the whole mint machinery (≈1 KB `sdf_row` + 1.6 KB `sdf_compose` + mint/rollback/capture ≈ 6–10 KB of
  unreachable `.text` — the kernel link has no `--gc-sections`) into a release that has no PDs, and
  silently reverses the documented "compose machinery stays gated" decision from #563. Rejected.
- **Rejected outright — blanket fail-closed stubs** (`sdf_row→0`, `sdf_policy_only→false`,
  `sdf_compose→false`, …): the debug `capability` leg (which executes both tests) would then FAIL on
  `test_cap_broker.cpp:198` (`policy_only(CAP_BROKER)` is structurally true in every config) and on
  `test_sdf_bounds.cpp:185` (a stub emits no TASK+24 marker), breaking the very 2×3 matrix it is meant to
  fix.

**Recommendation: shape A.** It is the in-file precedent (#563), keeps the knob-off release free of mint
machinery, keeps the `sdf_row` / `sdf_policy_only` / `sdf_zero_caps_allowed` answers *true in every
config* for the rows release observes (the CAP_BROKER arm `boot_sdf.cpp:555-559`
returns 0 and `:603-608` / `:616-620` are pure membership tests) — note `sdf_row`
as a whole is NOT config-free (inner gates at `:334` CONFIG_SERIAL_TX_SHM,
`:441` CONFIG_VFS_SRV, `:472` CONFIG_BLOCK_SRV_AHCI_MSI travel with the hoist unchanged),
and touches zero test files. The knob-off arm of
`sdf_compose` is not a lie: with all 17 knobs 0 there is no PD to compose for, so "no cap installed" *is*
the correct answer; production cannot reach it (proof in V0/V1) and only a test can observe it.

## AFFECTED FILES
- `src/kernel/task/boot_sdf.cpp` — restructure into exactly one gated region (mint machinery) and one unconditional region (row metadata + refusal contract): pure moves plus one `#if/#else` around the mint tail of `sdf_compose`; no statement edited.
- `src/kernel/task/boot_sdf.hpp` — doc-only: row metadata / `sdf_role_cap` / the compose refusal contract compile in every build; a knob-off build fails a cap-bearing compose closed.
- `docs/specs/configuration.md` — one paragraph recording this TU's release surface (why the metadata half cannot be gated: `taskdefs.cpp:812` runs the INV-MK-2 check unconditionally), so the next cycle does not re-derive it.
- `audits/plan-655.md` — this plan.

## INVARIANTS & CONCURRENCY BOUNDARIES
- **#191/#646 INV-B (load-bearing):** in `sdf_compose` the persisted slot-cell clear is the **first side effect**, ahead of every refusal (slot clear → `sdf_row` → count guard → `sdf_check_bounds` → policy-only device check → fail-safe + TASK+24 marker → zero-cap allowlist → mint). The restructure moves this prologue verbatim and only brackets the mint tail; the order must be identical in the diff.
- **No new lock, no new IRQ-off window.** `boot_sdf.cpp` takes no locks itself (locking lives inside the cap mint APIs); the prologue acquires and holds nothing across the mint tail, so the hoist adds no lock-ordering edge and no `IrqGuard` nesting depth (the only `IrqGuard` interaction is the documented capture-before-guard ordering at `taskdefs.cpp:718-722`, untouched).
- **Writer/reader sets unchanged.** Writers of the hoisted cells remain knob-gated (`capture_block_topology`, `sdf_compose`); no new read/write pair is introduced. `g_block_*` written only by `capture_block_topology` (BLOCK_SRV boots); `g_role_slots/g_role_gens/g_role_slot_count` written only by `sdf_compose`, read lock-free by `sdf_role_cap` (today's contract).
- **ResourceTracker accounting:** no allocation on any hoisted path; `mint_one` / `rollback` / PMM / MemPool / FrameCap paths untouched → zero expected delta in every snapshot/restore class.
- **No dynamic allocation on an RT path:** hoisted code is buffer-local only (`sdf_row` writes exclusively into the caller array, every write bounded by `n < kMaxCapsPerRole`; `out == nullptr` → 0).
- **Production-release inertness:** after the change the only references to the newly-unconditional symbols come from test TUs; production callers stay exactly as gated today, so no release boot path reaches the hoisted code. `NEXIOS_SDF_COMPOSE_ENABLED` is the single guard truth for both sites.
- **Arch neutrality:** the guard expression carries no `CONFIG_ARCH_*` term; the hoisted bodies are arch-switched internally (`:325-333`, `:471-531`). Identical shape on x86_64 / aarch64 / riscv64.

## STEP-BY-STEP CHANGES
1. `src/kernel/task/boot_sdf.cpp`, after line 1 (`#include <kernel/task/boot_sdf.hpp>`, which pulls `nexios_config.h` via `boot_sdf.hpp:32`): define the guard **once** as `#define NEXIOS_SDF_COMPOSE_ENABLED (CONFIG_DRIVER_PD_SERIAL || … || CONFIG_SYNC_SRV)` — the exact 17 terms of lines 3-9, one per line — with a comment naming it the single source for both the region guard and the mint-tail arm, and stating "`0 ⇒ no PD/server exists in this build`".
2. `boot_sdf.cpp`: hoist the minimal include set needed by the unconditional `sdf_row` — move `#include <kernel/arch/hal/device_regions.hpp>`, `#include <kernel/arch/hal/irq_vectors.hpp>`, `#include <services/terminal/framebuffer.hpp>` from the guarded block (`:12,21,27`) to just after step 1. Keep the remaining includes inside the guard: `vfs_srv.hpp` is only named under `#if CONFIG_VFS_SRV` (guard true whenever that knob is 1), and `framebuffer.cpp` is arch-gated only, never service-gated (verified `services/terminal/framebuffer.cpp:21-332`).
3. `boot_sdf.cpp`: hoist the row-metadata state above the guard in its own `namespace kernel { namespace sdf { namespace { … } } }` block — the six block-topology cells now at `:36,37,42,43,46,47` (`g_block_mmio`, `g_block_mmio_count`, `g_block_irq_vector`, `g_block_irq_phys`, `g_block_ahci_bdf`, `g_block_ahci_valid`) and the three role tables now at `:690-692` (`g_role_slots`, `g_role_gens`, `g_role_slot_count`, external linkage preserved). Leave `g_block_dma` (`:38`), `g_shm_tx_phys/pages` (`:53-54`), `g_role_frame_phys/pages` (`:58-59`) and `g_last_*` (`:64-71`) where they are — only gated code reads them.
4. `boot_sdf.cpp`: replace the `#if` at `:3-9` with `#if NEXIOS_SDF_COMPOSE_ENABLED`; delete the six moved cell definitions from the gated block (its `namespace` openers at `:30-32` stay).
5. `boot_sdf.cpp`: move `sdf_zero_caps_allowed` (`:597-609`), `sdf_policy_only` (`:611-621`), `sdf_row` (`:315-595`) and `sdf_role_cap` (`:694-708`) **verbatim** into the unconditional region that starts at `:723` (inside the `namespace kernel { namespace sdf {` reopen at `:725-726`), ahead of `sdf_role_bounds`. Bodies unchanged; do not reformat or re-indent.
6. `boot_sdf.cpp`: move `sdf_compose` (`:945-1091`) into the same unconditional region and split it — keep `:946-1021` (declaration, INV-B clear block, `sdf_row`, count guard, `sdf_check_bounds` + marker, policy-only device-cap check, `sdf_role_failsafe` + TASK+24 marker, zero-cap allowlist return) exactly as-is; then wrap the mint tail `:1022-1090` in `#if NEXIOS_SDF_COMPOSE_ENABLED` … `#else` where the `#else` arm is a comment ("no PD/server knob set in this build: nothing can consume a minted row and the mint machinery is not compiled — a cap-bearing row fails closed, nothing installed, no partial state") plus `(void)task;` (parameter otherwise unused → `-Wextra -Werror`) and `return false;`, closed by `#endif` and the function's brace.
7. `boot_sdf.cpp`: move `sdf_rebind` (`:1093-1097`) and `pd_owns_device` (`:1099-1130`) into the unconditional region (a passthrough and a self-adapting knob switch; in a knob-off build `pd_owns_device` answers `false` for every role by construction). Then delete the now-empty second gated region (`:932-1135`) including its `#endif` trailing comment, and update the remaining `#endif` comment at `:721` to name `NEXIOS_SDF_COMPOSE_ENABLED`.
8. `boot_sdf.cpp`: the file must end with exactly one gated region (mint machinery: `mint_one`, `rollback`, `sdf_shm_tx_phys`, `sdf_role_frame`, `capture_block_topology`) and one unconditional region (row metadata, bounds/restart/failsafe/channels/composition checks, `sdf_compose`, `sdf_rebind`, `pd_owns_device`). No statement text changes anywhere — only position plus the three `#if/#else/#endif` brackets.
9. `src/kernel/task/boot_sdf.hpp`: doc comments only — extend `sdf_row` (`:181`), `sdf_policy_only` (`:311`), `sdf_zero_caps_allowed` (`:326`), `sdf_role_cap` (`:293`) with "compiled in every build; pure / state-read only, never mints"; extend `sdf_compose` (`:253-262`) with "the refusal contract (INV-B clear, row demand, policy-only, R-FAILSAFE, zero-cap allowlist) is compiled in every build; the mint tail is knob-gated and a knob-off build fails a cap-bearing row closed — the same contract as a failed mint (nothing installed)". Update the `.cpp` side `.hpp` `@file` note (`:28`) to state the metadata half is build-invariant.
10. `docs/specs/configuration.md`: one paragraph beside the existing SDF/SHM prose (`:270`) recording that `boot_sdf.cpp`'s row metadata and compose refusal contract are compiled in every configuration because `taskdefs.cpp` runs the INV-MK-2 composition check unconditionally at boot; only the mint tail is gated by the 17 PD/server knobs; a knob-off release therefore reports refusals exactly as a knob-on build and can never install a cap.
11. Run the style gate (`tools/validate_style.py` must stay `Errors: 0`) and `git diff -w` to prove steps 5-7 are moves only (no reformatting of the moved bodies).

## TEST STRATEGY
- **New tests (dev lane writes none — test files are read-only).** Two stub-first cases are specified for QE on `testbed`; neither blocks closing #655 because the existing classes already exercise both paths:
  1. `sdf_knoboff_metadata_truthful` (class `cap_sdf`, must run in a release build): asserts `sdf_row(CAP_BROKER)==0`, `sdf_policy_only(CAP_BROKER)`, `sdf_zero_caps_allowed(CAP_BROKER)`, `sdf_role_cap(0xFF,0)==false` — pins that the hoisted metadata is compiled *and* true when `NEXIOS_SDF_COMPOSE_ENABLED==0`.
  2. `sdf_knoboff_compose_fails_closed` (class `cap_sdf`, release build): asserts `sdf_compose(task,0xFF)==false` and that a cap-bearing in-enum role also returns `false` with nothing installed (ResourceTracker delta 0) — pins the `#else` arm.
  Both MUST register with `JARVIS_REGISTER_RELEASE_TEST` (TF_RELEASE): plain
  `JARVIS_REGISTER_TEST` is TF_KERNEL-only and `run_release` filters it out
  (`src/lib/test.cpp:504,692-694`) — the current broker/SDF groups are invisible
  to the release runner for exactly this reason.
  QE owns the final guard/registration shape so counts stay arch-stable.
- **Existing classes to run:**
  - `capability` (release **and** debug, x86_64) — the aggregate containing `run_cap_broker_group()` + `run_sdf_bounds_group()` (`test_registry.cpp:1266,1269`): the debug leg proves the hoisted metadata is truthful
  and the refusal contract still emits its TASK+24 marker; the release leg proves link + TF_RELEASE no-regression (TF_KERNEL-only broker/SDF tests register-but-skip there).
  - `drivers` (debug) — `test_driver.cpp:524/552` knob-ON `sdf_row` / `sdf_compose` probes: proves the knob-ON path is unchanged (shape, ring record, slot persistence).
  - `selftest` (release) and `release_build` (release, 2 `TF_RELEASE` tests) — curated boot contract: proves no behaviour change (the INV-MK-2 check at `taskdefs.cpp:812` still runs and passes).
  - `core_basic` (debug) — generic boot smoke.
  - Full 2×3 matrix before merge: `bash scripts/run_all_classes.sh {x86_64,aarch64,riscv64} {debug,release}` (6 runs, 0 failures).
- **Bookkeeping (mandatory):** one `tools/meson/test_history.py` row per class run, appended by the harness.

## SIL 3 / SAFETY RISKS
- [S1] INV-B / #191 / #646 defect shape re-introduced while moving the slot clear in the `sdf_compose` restructure (a clear placed after a refusal would keep a dead PD's `(slot, gen)` pairs published to kernel→PD BIND) — mitigation: the prologue block moves verbatim with its anchor comment and only the mint tail is bracketed; the auditor verifies the first-side-effect order in the diff and that no prologue line was edited.
- [S1] A release path reaching the hoisted `sdf_row` and composing from never-captured topology — mitigation: `sdf_row` is side-effect-free (writes only the caller buffer, every write bounded by `n < kMaxCapsPerRole`, `nullptr` → 0), `capture_block_topology` stays gated (`taskdefs.cpp:718-722`), and no production TU in the release object set references the newly-unconditional symbols (enumerated in V0/V1); the release boot-contract runs in V3 prove boot is unaffected.
- [S2] `-Wextra -Werror` breakage in the knob-off arm (`task` unused; a hoisted namespace-scope cell unused if a later edit drops its readers) — mitigation: `(void)task;` in the `#else` and every hoisted cell is read by an unconditionally-compiled function; the release TU compile is part of V1.
- [S2] Guard drift between the region guard and the inline mint-tail arm — mitigation: one `NEXIOS_SDF_COMPOSE_ENABLED` macro expanded by both sites; any drift becomes a duplicate-definition or undefined-reference **link** error, never silent divergence.
- [S2] Knob-off `sdf_compose` silently swallowing a row a future knob-on configuration expects — mitigation: the `#else` arm compiles only when *all 17* knobs are 0 (macro is the sole condition), installs nothing, returns `false` (the same fail-closed contract as a failed mint), and the header/doc contract now states it explicitly.
- [S3] Unreclaimable dead text in the release image (≈+1.0–1.7 KB `.text`, estimated from the -Og reference sizes `sdf_row` `0x41B`, `sdf_compose` whole `0x616`, `sdf_role_cap` `0x64`, `sdf_policy_only` `0x26`, `sdf_zero_caps_allowed` `0x15` — `build/meson-x86_64/kernel.map:3036-3047`; no `--gc-sections` in the kernel link, `src/meson.build:332-348`) plus ≈1.5 KB `.bss` (no image bytes) — mitigation: measured with `size` before/after (V6) and recorded on the issue; accepted versus ≈6–10 KB for shape C.
- [S3] Test-count drift — none expected: no registration changes, knob-agnostic registrations only; `cap_sdf` stays 3 on x86_64 (`test_expected_counts.hpp:98`).

## VERIFICATION MATRIX
- **V0 — pre-fix evidence (read-only, before any edit).** `nm -u ` over every `build/meson-x86_64-release/src/kernel-unpatched.elf.p/*.o` grouped by object: expect the referencing objects for `sdf_(row|compose|role_cap|policy_only|zero_caps_allowed)` to be **only** `test_cap_broker.cpp.o` and `test_sdf_bounds.cpp.o` — any production object in that list invalidates the "no release caller" proof and stops the cycle. `nm -g --defined-only …/*boot_sdf*.o | grep ' T '` → exactly 6 (matches `kernel.map:43344-43366`).
- **V1 — the gate (the issue itself).** `bash tools/meson/build.sh build/meson-x86_64-release`, then the same for `build/meson-aarch64-release` and `build/meson-riscv64-release`. All three must link (the in-script style gate must stay `Errors: 0`). Post-fix `T` count in the release `boot_sdf.cpp.o`: **13** (`sdf_row`, `sdf_zero_caps_allowed`, `sdf_policy_only`, `sdf_role_cap`, `sdf_compose`, `sdf_rebind`, `pd_owns_device` + the existing 6); `capture_block_topology` / `sdf_shm_tx_phys` / `sdf_role_frame` must **not** appear in release, and the debug object must still show all 16.
- **V2 — release behaviour (no PDs present).** `python3 tools/meson/qemu_test.py --arch x86_64 --build release --class capability` → PASS (proves link + TF_RELEASE no-regression;
  the TF_KERNEL-only broker/SDF tests register-but-skip in release, so truthfulness is NOT proven here — it is proven by V4 debug, and release-truthfulness only by the TF_RELEASE-registered QE follow-ups above).
- **V3 — release boot contract.** `--build release --class release_build` (2 `TF_RELEASE`) and `--build release --class selftest` → PASS; proves the INV-MK-2 boot path is unchanged.
- **V4 — debug no-regression (knob-ON).** `--build debug --class capability` and `--build debug --class drivers` → same pass/count as the pre-change baseline (`cap_sdf` 3 on x86_64).
- **V5 — full gate before merge.** `bash scripts/run_all_classes.sh {x86_64,aarch64,riscv64} {debug,release}` — 6 runs, 0 failures; one `test_history.py` row per class run.
- **V6 — size quantification.** `size` on all three release kernel ELFs before/after; record `.text` / `.bss` deltas on the issue (expect ≈+1.2 KB `.text`, ≈+1.5 KB `.bss`).

## ROLLBACK
- Single commit (2 kernel files + 1 doc). `git revert <sha>` restores the pre-change TU exactly — there is no build-config, meson, test-policy, registry or test-file delta to unwind, and debug is behaviourally untouched either way. The reverted state is "release link broken again", so the revert also re-opens #655 and blocks the release gate on it; no other issue is affected.

## NON-GOALS
- #627, #644, #645, #656 untouched.
- No caller-guard changes (`taskdefs.cpp`, `driver_pds.cpp`, `block_srv.cpp`, `vfs_srv.cpp`, `terminal.cpp`, `supervisor.cpp`).
- No edits under `src/kernel/test/` (test sanctity — dev lane), no `test_expected_counts` rows, no new `TF_RELEASE` registrations.
- No meson / `test-policy.tsv` change (no class is excluded from the release legs).
- No change to `sdf_check_bounds` / `sdf_role_bounds` / `sdf_check_composition` semantics and no change to the set of rows a knob-on build enables.

## OPEN QUESTIONS
- Q1 (non-blocking): file the two QE-side release-arm tests in TEST STRATEGY as a `testbed` follow-up now, or leave them to the coverage issue? The kernel fix does not depend on it.
- Q2 (non-blocking): no image-size budget gate was found in the tree; if one exists the implementer must run it for the ≈+1.2 KB `.text` delta, otherwise V6 is the only record.
