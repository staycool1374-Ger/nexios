# PLAN: #666 — aarch64 C-flag manifest missing `-mno-outline-atomics` (host parity gate drift)

**Issue:** staycool1374-Ger/nexios#666 · **Branch:** `main` @ `5149f9e50` · **Severity:** S3 · **SIL 3 relevance:** none (host oracle only, zero kernel diff, zero codegen change)

**Retrieval (check-7):**
- `graphify query "flag manifest parity mno-outline-atomics aarch64"` (BFS d2, 5 nodes) → USED: located `load_manifest()` at `tools/meson/tests/test_flag_parity.py:91` and the lang→manifest mapping — confirms the gate is the only consumer and C/ASM TUs land on the cc manifest.
- Obsidian vault `jarvis`, search "flag manifest parity" → 0 matches; no prior vault precautions for this file.
- In-tree corroboration: `meson.build:152` `cc_arch_flags = ['-fno-pie', '-mno-outline-atomics']` vs. cc manifest containing only `-fno-pie`; precedent — x86_64-cc / riscv64-cc carry arch flags in the same block position.

**Environment correction (dev lane note):** `build/meson-aarch64` DOES exist on this host and was freshly rebuilt for #665 (post-#437 flags), so no fresh `meson setup` is needed — a rebuild of the existing dir satisfies the S3 false-pass mitigation.

## AFFECTED FILES
- `tools/meson/flag-manifest-aarch64-cc.txt` — add one flag line in the arch-flag block so the frozen C manifest matches `meson.build:152`. Single-line change; no other file touched.

## INVARIANTS & CONCURRENCY BOUNDARIES
- **INV-MANIFEST-ORACLE:** manifests are hand-frozen mirrors of `meson.build` per-arch flag blocks; never regenerated from `ninja -t commands` (gate would become self-fulfilling).
- **INV-NO-CODEGEN:** the manifest feeds only `test_flag_parity.py`; no build input, no object bytes, no kernel behavior delta possible.
- **INV-CC-ARCH-BLOCK:** aarch64 C-side arch flags are exactly `-fno-pie`, `-mno-outline-atomics` (`meson.build:152`); the cpp side is a different set — manifests must not be merged or cross-copied.
- **INV-OTHER-ARCH:** x86_64-cc / riscv64-cc / all three cpp manifests and both resolvers stay byte-identical.
- No IRQ/lock/ResourceTracker/allocation boundary crossed (Python gate + text manifest). No concurrency surface.

## STEP-BY-STEP CHANGES
1. **`tools/meson/flag-manifest-aarch64-cc.txt`** — insert `-mno-outline-atomics` after line 9 (`-fno-pie`), i.e. new line 10, matching `meson.build:152` source order. No comment line (header documents provenance; comments stripped by the gate).
2. No edits to `test_flag_parity.py`, `meson.build`, other manifests, `src/**`, or test-tree.

## TEST STRATEGY
- New tests: none. The host parity gate is the test and acceptance oracle; no QE stub (host gate, not a QEMU class ⇒ no test-history row).
- Verification: rebuild `build/meson-aarch64` (fresh objects, current flags), then `python3 tools/meson/tests/test_flag_parity.py build/meson-aarch64 aarch64` ⇒ exit 0, `flag parity PASSED: 488 TUs`; plus `meson test -C build/meson-aarch64 --suite host test_flag_parity`. Guard: x86_64/riscv64 parity gates must remain green with byte-identical manifests (`git diff --stat`: exactly 1 file, 1 insertion).
- No QEMU class run (no kernel/binary change).

## SIL 3 / SAFETY RISKS
- [S3] Stale-oracle recurrence on next aa64 arch-flag addition — no in-diff mitigation by design; provenance in `meson.build:148-152` + issue trail.
- [S3] False-pass via stale builddir — mitigated by rebuild-before-gate (existing fresh builddir on this host).
- [S3] Release-leg drift (pre-existing, out of scope, logged in `audits/report-20261203-150622-657-code.md:82`).
- [S3] Over-broad copying (cpp flags into cc) — mitigated: exactly one line.
- [S3] Masking risk (resolver change) — ruled out below.

## RULED-OUT ALTERNATIVES
- Resolver change (ignore `-m*` on cc TUs): masks real drift, destroys fail-closed value. Rejected.
- Manifest regen from build commands: tautological gate. Rejected.
- Flag change in `meson.build`: required flag (#437/#53); would be codegen change, out of scope. Rejected.
- Touching cpp manifest: already green. Rejected.
- Any `src/**` change / #661 scope change: orthogonal (C TUs get `cc_arch_flags` only). Rejected.
- Symmetry regen of other cc manifests: already match; un-evidenced. Rejected.

## OPEN QUESTIONS
none
