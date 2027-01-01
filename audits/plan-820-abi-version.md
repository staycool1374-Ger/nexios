---
tags: [kind/plan, sys/abi, sys/syscall, sys/test, sys/qe]
---
# PLAN: #820 — sys_abi_version returns 0x10000 while NEXIOS_ABI is 1.1 (0x10001): ABI golden broken

**Revision:** r1 · **Issue:** #820 (severity:S2, labels bug) · **Branch:** `main` @ `ff1bd549b` (verified from `.git/refs/heads/main`)
**Lane:** production (developer) · **Scope:** 1 production file, 3 lines, line-neutral
**Predecessor:** `audits/plan-811-wp2-stage-bc.md` r5 (Q-3 ABI bump, line 276) — the omission that became #820

## AFFECTED FILES
- `src/kernel/syscall/syscall_handlers_misc.cpp` — line 595: the returned MINOR half `0 -> 1`; lines 586-587: DOC comment that still says "ABI v1.0"/"currently 0x10000". The ONLY production edit.

Non-goals (explicitly NOT edited, see CAVEATS): `src/kernel/syscall/syscall.hpp`, `src/libc/syscall.h`, `src/libc/crt0.S`, every `src/kernel/test/**` file, `userspace/stub-roundtrip.c`, `tools/meson/footprint-manifest.txt`, `docs/specs/**`.

## INVARIANTS & CONCURRENCY BOUNDARIES
- **INV-820-1 (kernel == libc macros).** `sys_abi_version() == (NEXIOS_ABI_MAJOR << 16) | NEXIOS_ABI_MINOR` with `NEXIOS_ABI_MAJOR 1` / `NEXIOS_ABI_MINOR 1` (`src/libc/syscall.h:431-432`) -> `0x10001`. Kernel TUs lack `-I src/libc`, so the literal stays duplicated at `:595` and the mirror pins (`test_syscall.cpp:1204-1207`, `:1240`) are the binding anti-drift guard; the handler DOC (`:589-592`) stays true.
- **INV-820-2 (ABI monotonicity, #746 contract).** MINOR-only bump. MAJOR stays `1`; a MAJOR change trips the crt0 contract check `.Lfail` on all three arches and blocks every user image launch.
- **INV-820-3 (handler stays pure).** `sys_abi_version` is arg-independent, allocation-free, lock-free, dereferences no user memory. **No concurrency boundary is touched**: no `IrqGuard`, no spinlock, no IRQ-off window, no scheduler/ResourceTracker accounting, no TCB state. ABI_VERSION is a FAST-path member (`syscall.hpp:242`, `k_syscall_fast`) — that classification is unchanged; the fast path adds no canary over a constant return.
- **INV-820-4 (numbering frozen).** `SyscallNumber::ABI_VERSION == 84` (`syscall.hpp:127`, table slot `syscall.hpp:613`), `SYS_ABI_VERSION 84` (`syscall.h:281`), `MAX_SYSCALL == 112`, `UNTYPED_RETURN == 111`. Surface unchanged -> `k_recorded_abi_surface_checksum` (`test_syscall.cpp:1195`) must not move.
- **INV-820-5 (footprint).** Line-neutral edit: `syscall_handlers_misc.cpp` stays 598 lines, ceiling `605` (manifest line 392: `605 0 605`), 7 lines headroom unused; total production lines unchanged (ceiling 155606). No manifest row edit — `check_manifest_pins` pins `ALLOWANCE_LINES`/`TOTAL_CEILING` against fixed constants, so a manifest edit is itself a gate failure.
- **INV-820-6 (test sanctity).** Bit-identical diff must contain no `src/kernel/test/**` or `userspace/stub-roundtrip.c` hunk; the QE pins merged at `ff1bd549b` already encode the expected `0x10001`.
- **INV-820-7 (cross-arch parity).** One arch-neutral TU, compiled identically for `x86_64`/`aarch64`/`riscv64`; no asm, no entry-stub, no arch header touched.

## STEP-BY-STEP CHANGES
1. `src/kernel/syscall/syscall_handlers_misc.cpp:595` — replace the MINOR literal: `return (static_cast<uint64_t>(1) << 16) | static_cast<uint64_t>(0);` -> `return (static_cast<uint64_t>(1) << 16) | static_cast<uint64_t>(1);`. Keep the MAJOR shift prefix and both `static_cast<uint64_t>` casts exactly as-is (72 columns, clang-format-stable).
2. Same file, line 587 DOC — `/// (NEXIOS_ABI_MAJOR << 16) | NEXIOS_ABI_MINOR, currently 0x10000.` -> `/// (NEXIOS_ABI_MAJOR << 16) | NEXIOS_ABI_MINOR, currently 0x10001.`
3. Same file, line 586 DOC — `/// @brief ABI version query (issue #70, ABI v1.0): returns` -> `/// @brief ABI version query (issue #70; ABI v1.1 per #811 B1, #820): returns` (77 columns, <= 80).
4. Do not touch any other token, line, file, manifest row or test. Do not append a changelog comment (keeps the file line-neutral and the diff auditable as 3 lines).
5. Build + run the local gate list, then hand the patch to the auditor in diff-patch form: `git diff main -- src/kernel/syscall/syscall_handlers_misc.cpp > audits/pending_patch.diff`. Post the audit report path + `DECISION: APPROVED` on issue #820, then run the station leg list.

## TEST STRATEGY
- **New tests: none.** The contract pins already exist and are QE-owned (merged on `main`): `test_syscall.cpp:1109` (`ABI_VERSION returned %lx, want 0x10001`), `:1240` (`g_abi_zero == k_abi_version_mirror`), `:1242` (literal `0x10001`), `test_cap_tcb.cpp:2162`, `test_mm_usermgr.cpp:733`, `userspace/stub-roundtrip.c:21/25` (`PROBE_ABI_EXPECTED 0x10001`). No stub, no test file, no expected-count row change.
- **Existing classes to run (expected counts):**
  - `core_syscall` — `syscall_abi_surface_mirror_and_version`, `syscall_abi_version_macro_agreement` (89/2 -> **91/0**).
  - `mm_usermgr` — `mm_usermgr_abi_surface`, registered `TF_RELEASE` (`test_mm_usermgr.cpp:779-780`) -> 16/1 -> **17/0** on BOTH debug and release.
  - `capability` — `sys_tcb_surface_and_numbering` (214/1 -> **215/0**).
  - `elf_loader` (+ alias `proc_elf`) — `loader_stub_roundtrip_generated_stubs` exercising the ring-3 probe (28/1 -> **29/0**).
  - `selftest` (151/151) and `servers` (93/93) as untouched-baseline regression legs.
- One auto history row per class run is appended by `qemu_test.py` — never suppressed.

## SIL 3 / SAFETY RISKS
- [S2] **Wrong half or wrong file.** Bumping MAJOR to 2, or "fixing" `NEXIOS_ABI_MINOR` back to 0 in `src/libc/syscall.h`, would break the user ABI contract (crt0 `.Lfail` -> every user image fails closed; #746 golden breaks). — Mitigation: only the `:595` MINOR literal changes; MAJOR prefix untouched; `syscall.h:431-434` is already correct and stays untouched.
- [S2] **Doc/code re-drift.** #820 was a code+comment pair both stale vs the libc macros; leaving `:586-587` at "v1.0/0x10000" re-creates the trap for the next ABI reader. — Mitigation: steps 2-3 in the same commit.
- [S3] **MANIFEST edit temptation.** Touching `tools/meson/footprint-manifest.txt` fails `check_manifest_pins` (fixed `ALLOWANCE_LINES`/`TOTAL_CEILING` constants). — Mitigation: line-neutral edit, manifest untouched; run the footprint gate locally.
- [S3] **Greening by test edit.** Changing `k_abi_minor_mirror`/`0x10001` pins in `test_syscall.cpp` would green `core_syscall` while breaking the #746 user-ABI contract. — Prohibited; test trees are QE-owned; the pins are the specification.
- [S3] **Scope creep into docs/specs.** `docs/specs/syscall-abi-picolibc.md:192,256` still say "ABI v1.0" (stale since #811 B1's macro bump, docs are outside the footprint gate and the sentence describes the frozen 0-79 surface). — Out of scope; file a separate doc issue if the owner wants it refreshed.
- [S3] **Residual anti-drift hole.** `syscall_abi_version_macro_override_rejected` (`test_syscall.cpp:1267-1278`) is a pseudocode harness that passes unconditionally; the "build-time ABI drift gate (#746, not in tree yet)" does not exist, so the duplicated literal at `:595` has no compile-time binding to the header. — Documented follow-up (not this issue).
- **S1: none.** No memory safety, locking, scheduling, IRQ, accounting or allocation change; the diff is one immediate constant behind a pure query syscall.

## OPEN QUESTIONS
- none blocking. (Non-blocking: should the `docs/specs/syscall-abi-picolibc.md:192,256` "ABI v1.0" rows be refreshed in a separate doc issue? Answer does not block #820.)

## ROOT CAUSE (EXACT)
`src/kernel/syscall/syscall_handlers_misc.cpp:593-596`:

```cpp
uint64_t Syscall::sys_abi_version(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t *) {
    return (static_cast<uint64_t>(1) << 16) | static_cast<uint64_t>(0); // 0x10000
}
```

The MINOR half is the #70-era literal `0`; the DOC at `:587` repeats `0x10000`. #811 B1 bumped the libc side (`src/libc/syscall.h:431-434`: `NEXIOS_ABI_MAJOR 1`, `NEXIOS_ABI_MINOR 1`, `SYS_MAX 112`, `SYS_UNTYPED_RETURN 111`) and QE regenerated the #746 golden record (`test_syscall.cpp:1194-1195`, "Recorded 2027-01-01 with NEXIOS_ABI 1.1"), but neither `#811`'s plan item list (`audits/plan-811-wp2-stage-bc.md:136,143,185,276`) nor its footprint table (`:94`) named the handler immediate — so the kernel kept returning `0x10000` while libc, the mirrors and the probe expect `0x10001`. Result: 11 station failures / 4 red classes on `main`, all the same one-line mismatch, plus the probe failure in the ring-3 stub round trip.

Single production producer confirmed by grep: `<< 16)` + ABI scan over `src/**` returns only `syscall_handlers_misc.cpp:595` for the ABI value (all other hits are ELF ident, PCI BDF, IPv4, chacha, GDT, ACPI, version-macro `CONFIG_VERSION_*`). No `tools/**` gate pins the literal (`0x10001 | NEXIOS_ABI | abi_version` -> 0 matches in `tools/`).

## CALLERS & INVARIANTS AFFECTED
- **Kernel dispatch (unchanged, only the value moves):** declaration `syscall.hpp:420`; enum `ABI_VERSION = 84` (`:127`); table slot `:613`; FAST-set membership `:242`.
- **No kernel production consumer** of the returned value (grep: handler + tests only) — no in-kernel version gate reads it.
- **Userspace crt0 contract, all three arches, MINOR-agnostic:** x86_64 `crt0.S:72-73` (`shr $16, %rax` / `cmp $1, %rax`), aarch64 `:174-175` (`lsr x0, x0, #16` / `cmp x0, #1`), riscv64 `:274-276` (`srli a0, a0, 16` / `li t0, 1`). All compare MAJOR only, matching the spec §14 rule quoted at `:69-71` ("0.x requires exact major match; additive minors keep running"). A MINOR 0->1 bump keeps every user image launching on every arch.
- **Ring-3 probe:** `userspace/stub-roundtrip.c:21,25` (`PROBE_ABI_EXPECTED 0x10001`) -> `loader_stub_roundtrip_generated_stubs` (`test_elf_loader.cpp:255-256`) exits 0.
- **Kernel test consumers:** `test_syscall.cpp:1103-1110`, `:1240-1242`; `test_cap_tcb.cpp:2153-2162`; `test_mm_usermgr.cpp:723-734`.

## CAVEATS & SIDE-CONDITIONS
1. **MINOR only.** Never touch the `(1 << 16)` prefix; MAJOR 2 fails every crt0 contract on every arch.
2. **Do not "sync" the libc header.** `syscall.h:431-432` is already `1 / 1`; the header is the specification, the handler is the stale side.
3. **Comment lines count too.** `check_footprint.py:count_lines` counts `\n` bytes — keep the 3-line rewrite line-neutral (no wrapped comment, no added changelog line).
4. **No manifest row for `syscall_handlers_misc.cpp` is added/changed** (`:392` stays `605 0 605`).
5. **Fast-path classification is not re-litigated** (`syscall.hpp:242` stays; the change is a constant immediate, no canary surface added).
6. **No release-profile or config interaction:** `mm_usermgr_abi_surface` is `TF_RELEASE`, so the release legs must be run, not just debug; the ON builddir (`-Dconfig_defs=-DCONFIG_MEM_MGR_SRV=1,-DCONFIG_MEM_MGR_BOOTSTRAP=1`) must also be re-run because the issue's station failure set includes it.
7. **H2 deferred-switch flake is a separate, pre-existing risk** (BUGS.md, re-opened): a TIMEOUT/PANIC in `elf_loader`/`core_syscall` during verification must be re-run and reported as the known flake only with evidence (same class on baseline), never dismissed silently.
8. **`qemu_test.py` accepts only `--arch --build --class --builddir --dump-counts --history --no-history`** — the invalid `-Dconfig_defs` form is not an option; config-override legs need a `meson setup` builddir first.

## VERIFICATION COMMANDS
**Pre-flight / local (developer, on `main`):**
```bash
cd ~/jarvis
export PATH="/opt/homebrew/bin:$PATH"
git branch --show-current                      # expect: main
bash scripts/healthcheck.sh                    # exit 0, else halt
make check-style                               # Errors: 0
tools/meson/build.sh build/meson-x86_64        # clean compile
python3 tools/meson/check_footprint.py --root . --manifest tools/meson/footprint-manifest.txt
python3 -m pytest -q tools/meson/tests/test_footprint_gate.py
python3 -m pytest -q tools/meson/tests/test_mem_mgr_wire_parity.py
python3 tools/check-config.py
```

**Local class legs (x86_64 debug first, one class at a time):**
```bash
python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class core_syscall   # 91/0
python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class mm_usermgr     # 17/0
python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class capability     # 215/0
python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class elf_loader     # 29/0
python3 tools/meson/qemu_test.py --arch x86_64 --build release --class mm_usermgr   # 17/0 (TF_RELEASE)
```

**Audit hand-off:** `git diff main -- src/kernel/syscall/syscall_handlers_misc.cpp > audits/pending_patch.diff` (expect a 3-line, 1-hunk diff; no test hunks).

**Station `nexios-qe` (12 legs, matches the #820 failure set):** dispatch to the QE lane, which runs and tails `/tmp/jarvis-meson-nexios/serial.log` in container `qe-station`:
1-6. `mm_usermgr` x {`x86_64`,`aarch64`,`riscv64`} x {`debug`,`release`} -> 17/0 each.
7. `--arch x86_64 --build debug --class core_syscall` -> 91/0.
8. `--arch x86_64 --build debug --class capability` -> 215/0.
9. `--arch x86_64 --build debug --class elf_loader` -> 29/0 (ring-3 probe check 1 `PROBE_ABI_EXPECTED 0x10001`).
10. ON builddir: `meson setup build/meson-x86_64-memmgr --cross-file cross/x86_64-elf.txt -Darch=x86_64 "-Dconfig_defs=-DCONFIG_MEM_MGR_SRV=1,-DCONFIG_MEM_MGR_BOOTSTRAP=1"` then `python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class mm_usermgr --builddir build/meson-x86_64-memmgr` -> 17/0.
11. `--arch x86_64 --build debug --class selftest` -> 151/0.
12. `--arch x86_64 --build debug --class servers` -> 93/0.

Completion marker per leg `[P820]DONE a=.. b=.. c=.. d=.. t=..` in the station serial log, then:
```bash
./scripts/wait_station.sh 820 qe-station        # default MAX_WAIT=1800, POLL_INTERVAL=15
# env overrides if needed: MAX_WAIT=3600 POLL_INTERVAL=20 ./scripts/wait_station.sh 820 qe-station
```
Exit 0 = `[P820]DONE` seen; exit 3 = TIMEOUT (no marker) — then inspect the log via the QE lane, do not assume pass.

**Release gate (only when the release-version tag is being cut):** `bash scripts/run_all_classes.sh {x86_64,aarch64,riscv64} {debug,release}` — 6 runs, 0 failures.

## CROSS-ARCH PARITY ASSESSMENT
- Impact: **identical on all three arches by construction.** `syscall_handlers_misc.cpp` is arch-neutral C++ compiled into every arch image; the syscall entry stubs (`int $0x80` / `svc #0` / `ecall`) return the handler's `uint64_t` unmodified, and the ABI-version query takes no arguments on any arch.
- No arch-specific file, header, asm stub or config knob is touched -> no arch-equivalent stub is needed and no follow-up issue is owed (parity rule satisfied: one change covers x86_64 + aarch64 + riscv64).
- Verified behaviourally by the 2x3 station legs (1-6 above cover `aarch64` and `riscv64` debug+release for `mm_usermgr`, the only class carrying a `TF_RELEASE` ABI pin); `core_syscall`/`capability`/`elf_loader` ABI pins are in the debug registry and were already failing identically across the arch set in the QE report.

## FOOTPRINT ASSESSMENT
- Change is **line-neutral** (3 rewritten lines, 0 added, 0 removed): `count_lines` (\n bytes) stays 598.
- Manifest row 392 `src/kernel/syscall/syscall_handlers_misc.cpp 605 0 605` -> ceiling 605, 7 lines headroom, **untouched**.
- Total production lines unchanged (ceiling 155606); canonical `.cpp` count unchanged; no forbidden dir, no `.inl/.inc`, no legacy-identity scan hit (the edited line contains no `ramfb_`/`fw_cfg_`/`local_resolve` tokens).
- No `check_manifest_pins` impact (`ALLOWANCE_LINES`/`TOTAL_CEILING` pins stay satisfied).

## RETRIEVAL DISPOSITION (graphify + obsidian)
- `graphify query_graph("sys_abi_version ABI_VERSION kernel syscall handler ABI version macros", depth=2)` — 361 nodes; surfaced `sys_abi_version` in `src/kernel/syscall/syscall_handlers_misc.cpp` and the `Syscall` node `src/kernel/syscall/syscall.hpp:192`. **Used:** confirms `syscall.hpp` is the only kernel home for the declaration/table, i.e. no second handler site to patch. **Ignored:** the scheduler/ipc/vfs/dmesg/pci neighbours (unrelated to the ABI value).
- `graphify shortest_path("sys_abi_version", "NEXIOS_ABI_MINOR")` — "No node matching target 'NEXIOS_ABI_MINOR' found." **Used as evidence:** the libc macros are preprocessor symbols, not graph nodes, so the kernel<->libc binding exists only as test mirrors; that negative result is why the grep sweep over `src/**` and `tools/**` was run (single producer, no host gate pinning the literal).
- `obsidian_search_vault("NEXIOS_ABI")` (vault `jarvis`) — `audits/plan-811-wp2-stage-bc.md` lines 18, 44, 136, 166, 185, 243, 276. **Used:** establishes the intended bump (minor `0 -> 1`, "ABI v1.0 -> v1.1", #746 contract), that the #811 change list named only `src/libc/syscall.h` (never the handler) — the exact omission behind #820 — and that `mm_usermgr_abi_surface` was expected to observe `0x10001` (line 243). **Ignored:** the FRAME_CREATE/UNTYPED_RETURN retirement and death-latch machinery (other subsystems).
- `obsidian_search_vault("ABI version 0x10000")` — 0 matches. **Used:** nothing in the vault pins the handler literal, so no spec/vault document needs editing for #820; the fix is a single production site.
- Graph/vault staleness note: the graph and the #811 plan both predate the merged `ff1bd549b` test pins; every line citation above was re-verified against current source via Read/Grep, not from the vault excerpts.
