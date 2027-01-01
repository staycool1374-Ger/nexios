# SIL 3 PLAN AUDIT — #811 WP2 Stage B+C (r6)

- **Artifact audited:** `audits/plan-811-wp2-stage-bc.md` (308 lines, `Revision: r5` header, working-tree copy modified on top of `ea3cb6bc8`; r6 re-audit)
- **Branch / tree:** `main`, HEAD `ea3cb6bc8`, working tree clean for `src userspace tools docs` (`git status --porcelain` → 0 lines), so every r5-verified source fact still holds unmodified
- **Prior audits:** r1 REJECTED, r2 REJECTED, r3 APPROVED (blocked on Q-4/Q-5), r4 REJECTED (`report-20270101T122709Z-...-r4.md`), r5 REJECTED (`report-20270101T123247Z-...-r5.md`: F-1-r5, F-2-r5 + advisories W-1/W-2/W-3)
- **Role:** auditor (read-only on source/test). Only artifact written: this report.

## DECISION: APPROVED

Both r5 blocking findings are resolved exactly as required, the §B budget itemization now closes arithmetically, and no regression is introduced in any r3/r5-verified fact, owner decision, cross-arch obligation, test-sanctity boundary or SIL 3 gate. DEV may implement **increment B1** (steps 1-11 + 5a) under the stated per-increment code audit.

---

## 1. F-1-r5 — RESOLVED

r5 finding: `AFFECTED FILES` L134 stated **delta 8** while §B L75 stated **delta 22**, and L134 omitted the r4 additions entirely.

Now (`plan L134`, verbatim):

> - `src/kernel/task/boot_sdf.hpp` — knob-driven reserved-slot terms, rewritten identity `static_assert`, donation-ring bound, **[r4/Q-4=B]** `MemGiftDesc` (24 B), `kMemMapPageGiftCap`, v2 `MemMapPage` tail `gift_head`/`gift_tail`/`gift_count`/`gifts[]`, magic `0x4D454D52u` (delta 22).

- Delta **22** now matches §B L75 (`433 / 433 | 22 | 455`) and the rev log L25 (`delta 8→22`). No "delta 8" for `boot_sdf.hpp` remains anywhere in the document.
- Every element r5 demanded is present: `MemGiftDesc` (24 B), `kMemMapPageGiftCap`, the four v2 tail members, and the `0x4D454D52u` v1→v2 magic bump.
- Live check of the zero-headroom target: `src/kernel/task/boot_sdf.hpp` = **433** lines; manifest row `tools/meson/footprint-manifest.txt:409` = `src/kernel/task/boot_sdf.hpp 433 0 433`; ceiling 433 + 22 = **455** ✓.

## 2. F-2-r5 — RESOLVED

r5 finding: the §B L75 parentheticals for the r4 additions summed to **15** (7+1+4+2+1), i.e. 8 + 15 = 23 ≠ 22.

Now (`plan L75`), the row splits the delta into the certified base plus an explicitly itemized block:

- base = `knob-driven reserved-slot terms` + rewritten identity `static_assert` (4→6) + `static_assert(CONFIG_MEM_MGR_DONATION_RING <= 8)` (2) → **8** (the pre-r4 delta, unchanged and previously verified; both natural readings of "(4→6)" close to 8 given the stated delta/ceiling)
- **[r4, Q-4=B, +14 exact]**: `kMemMapPageGiftCap` constexpr **2** (wraps at `ColumnLimit: 80`, `.clang-format:5`) + `MemGiftDesc` struct **7** + `static_assert(sizeof(MemGiftDesc)==24)` **1** + v2 `MemMapPage` tail fields **4** = **14** ✓
- `kMemMapMagic` v2 comment is an **inline edit of `:268`** → **0** added lines (the ambiguity r5 C-2 asked to remove) ✓
- `static_assert(sizeof(MemMapPage) <= CONFIG_PAGE_SIZE)` **retained unchanged** ✓ (live `boot_sdf.hpp:269-270`)

Closure: 8 + 14 = **22** = stated delta = 455 − 433 ✓. Rev log L25 states the same breakdown (`constexpr 2 + struct 7 + assert 1 + tail 4; inline magic comment 0`) ✓.

Layout arithmetic re-derived from live source (`boot_sdf.hpp:256-268`: `magic/runs_total/runs_capped` u32×3, `pages_handed/pages_retained/reserved_pages` u64×3, `handover_result/return_doorbell_slot/entry_stride` u32×3, `entries[64]` × 32 B):
- v1 `sizeof(MemMapPage)` = 56 + 2048 = **2104** ✓
- v2 header 16 B (3 × u32 + 4 B pad) → `gift_head` 2104, `gift_tail` 2108, `gift_count` 2112, `gifts` 2120 ✓ (matches L180 exactly)
- cap = `CONFIG_MEM_MGR_RETURN_SLOTS` 4 + `CONFIG_MEM_MGR_DONATION_RING` 8 = **12** (design defaults, plan L55) → `gifts` 12 × 24 = 288 → `sizeof` = **2408** ≤ 4096 ✓ (`nexios_config.h` confirms the knobs do not yet exist; both are new in step 1, so 12 holds only if the step-1 defaults are implemented as written — stated at L55/L172).

## 3. Pin arithmetic unchanged and sound

`tools/meson/check_footprint.py:44-52` live pins: `POST_DELETION_LINES 145731`, `ALLOWANCE_LINES 9350`, `TOTAL_CEILING 155081`, `CANONICAL_CPP 155`, `OTHER_POOL_CEILING 650`, `EXPECTED_DELTAS` 7 named = 8700 (`boot_sdf.cpp: 300`).

- Σ(A) 96+380+96 = **572** ✓ (rows `0 96 96`, `0 380 380`, `0 96 96`, plan L61-65, L274)
- Σ(B) 41+8+22+24+14+12+6+8+16+8+8+4+16+6 = **193** ✓
- Σ(C) 20+30+16+16+24+12+12+40+8 = **178** ✓
- Σ = 572+193+178 = **943**; `ALLOWANCE_LINES` 9350+943 = **10293** (9643 named + 650 other) ✓; `TOTAL_CEILING` 145731+10293 = **156024** ✓; `POST_DELETION_FILES` 506+3 = 509, `CANONICAL_CPP` 155+2 = 157, `POST_DELETION_LINES` unchanged ✓ (all stated at plan §E L269-271).

## 4. Advisories — disposition

| r5 advisory | status | evidence |
|---|---|---|
| W-1 magic literal suffixes | **RESOLVED in the normative places** | `plan L180` pins both suffixes: kernel `kMemMapMagic 0x4D454D52u`, PD `MEM_MAP_MAGIC 0x4D454D52UL`; rev log L25 too. Live: `boot_sdf.hpp:268` is `0x4D454D51u`, `userspace/mem-mgr-pd.c:30` is `#define MEM_MAP_MAGIC 0x4D454D51UL`, and `test_mem_mgr_wire_parity.py:170-172` literal-matches `"0x4D454D51u"` / `"MEM_MAP_MAGIC 0x4D454D51UL"` — the suffix pair stated in L180 is the correct one. **Residual:** see W-1-r6 below. |
| W-2 `death_notify.cpp` delta 6 | **annotated (rev log only)** | rev log L25 now reads "`death_notify.cpp` delta 6 is an **allowance-only ceiling** under Q-4=B (origin tag lives in `MemGiftDesc.origin`; `DeathNotify::latch_death` unchanged)"; INV-811-2 (L156) keeps `latch_death` unchanged; no step 1-34 names the file. Σ(B) kept at 193 (allowance-only, no arithmetic change) — acceptable. **Residual:** the §B row L86 and AFFECTED FILES L146 still read as if the file is edited (W-2-r6). |
| W-3 exact offsets / ill-typed pin | **RESOLVED** | `plan L180` now states `gift_head == 2104`, `gift_tail == 2108`, `gift_count == 2112`, `gifts == 2120`, `sizeof(MemMapPage) == 2408 <= 4096`, `sizeof(MemGiftDesc) == 24`, and moves `gift_count <= kMemMapPageGiftCap` to the kernel test leg `mm_usermgr_untyped_return_install` (leg exists, plan L233). All values agree with the live layout (see §2). **Residual:** L248 (W-1-r6). |

## 5. Non-blocking advisories (new, for the planner/coder; do not gate B1)

- **W-1-r6 [non-blocking, stale duplicate] — `TEST STRATEGY` L248 was not rewritten with L180.** L248 still reads: "pins `kMemMapMagic == 0x4D454D52u` and `MEM_MAP_MAGIC == 0x4D454D52u` … and `gift_count <= kMemMapPageGiftCap`", which contradicts L180 on two points: the PD define is `0x4D454D52UL` (`userspace/mem-mgr-pd.c:30`, lower-case `u` is wrong for the PD) and `gift_count` is a runtime counter a Python header-parity script cannot assert. Not blocking because (a) L180 is the normative B1/QE handoff step and is correct, (b) L248 concerns a QE-owned file DEV must not edit, (c) both errors are fail-safe — a Python substring pin on `0x4D454D52u` against `#define MEM_MAP_MAGIC 0x4D454D52UL` fails the gate loudly, never passes silently. Exact fix: replace L248 with L180's wording (or add "see step 5a L180" and delete the two wrong clauses).
- **W-2-r6 [non-blocking] — `death_notify.cpp` annotation not propagated to L86/L146.** Append "(allowance-only ceiling; file expected untouched — the death-origin tag is `MemGiftDesc.origin`)" to the §B L86 `pays for` cell and to AFFECTED FILES L146, so a coder does not spend an unaudited 6-line edit there. (The delta 6 allowance itself is harmless to `check_footprint.py`, which sums deltas.)
- **W-3-r6 [non-blocking, cosmetic] — commit anchor drift in the plan header.** L3 says "`main` @ `b9dec9071` (verified from `.git/refs/heads/main`)"; `.git/refs/heads/main` is now `ea3cb6bc8` (`b9dec9071` is its parent — the r5 plan docs commit), and L36 says "verified at `2f81d3b2d`". Re-anchor to `ea3cb6bc8`. Nothing is invalidated: `git diff --name-only 2f81d3b2d ea3cb6bc8 -- src userspace tools` = **11 files, all `src/kernel/test/*-testhistory.txt`** (no gated source, no test code), and the working tree has no source modifications.
- **W-4-r6 [non-blocking watch item for the B1 code audit] — the two tightest lines in the `boot_sdf.hpp` budget have zero slack.** (a) `kMemMapPageGiftCap` is budgeted at 2 lines: `inline constexpr uint32_t kMemMapPageGiftCap = CONFIG_MEM_MGR_RETURN_SLOTS + CONFIG_MEM_MGR_DONATION_RING;` wraps to 2 lines at `ColumnLimit: 80` only if no trailing `///<` comment is added — any comment makes it 3 and lands at delta 23 / ceiling 456, which the manifest gate rejects (fail-safe, §E self-correcting rule applies). (b) `MemGiftDesc` is budgeted at 7 lines = 6-line struct (4 members with the `init_required` value-initializers + open/close) + 1 doc comment; the one-line sketch at L178 does not show the `= 0` initializers the style checker requires. Both are the coder's responsibility at the code audit; no plan change required.

## 6. Regression check (r3/r5-verified facts and gates)

- **Owner decisions intact:** Q-4 = Option B and Q-5 = Option B (plan L7-8, L24, L280, L297); Q-1/Q-2/Q-3/Q-6 remain resolved (L24); reading of Q-5 keeps Stage C in scope with staged increments B1 → B2/B3 → B4 → C1 → C2, each with its own code audit and 3-arch gate (L8, L278).
- **Header/audit history:** L3 `Revision: r5`; L4 audit history lists r1/r2/r3/r4 and **r5 REJECTED — `report-20270101T123247Z-plan-811-wp2-stage-bc-r5.md` (fixed in this rewrite)**; L13-26 revision log carries 11 items including the r4/r5 block.
- **Cross-arch parity:** certified 2×3 matrix via `scripts/run_all_classes.sh {x86_64,aarch64,riscv64} {debug,release}` (L225), `mm_usermgr_arch_parity` leg (L243), `check-config.py` × 3 arches × 2 builds incl. `--release-profile` (L249). No single-arch-only work.
- **Test sanctity:** QE owns every test file (`L231`), DEV writes stub names only, `DEV does not edit that file` for the wire-parity pin (L180, L248); the ABI golden record at `src/kernel/test/test_syscall.cpp:1188-1201` is regenerated by QE in the same cycle (L245).
- **SIL 3 gates:** plan audit APPROVED before code → per-increment code audit on `git diff main -- <files> > audits/pending_patch.diff` → 2×3 matrix before the release-profile flip (L251); S1 risks unchanged (ring-full retain, double-donation single hook, INV-PROC-3 leaf lock, receipt forgery, authority weakening, ABI drift, slot arithmetic, freeze-deny 44-46, footprint pin drift, INV-MK-1) (L253-268).
- **Live source facts re-sampled this pass (all match the plan):** `boot_sdf.hpp` 433 lines; `MemMapPage` at `:256-267`; `kMemMapMagic` at `:268` = `0x4D454D51u`; page-fit `static_assert` at `:269-270`; `userspace/mem-mgr-pd.c:30` = `0x4D454D51UL`; `tools/meson/tests/test_mem_mgr_wire_parity.py:168-175` pins `0x4D454D51u` / `MEM_MAP_MAGIC 0x4D454D51UL` / `0x4D01u` / `0x4D02u`; `.clang-format:5` `ColumnLimit: 80`; manifest rows `death_notify.cpp 328 0 328`, `vmm_cap.cpp 225 16 241`, `nexios_config.h 2586 0 2586`, `syscall.hpp 662 0 662`, `boot_sdf.cpp 1493 300 1793`, `boot_sdf.hpp 433 0 433`, `task.cpp 3948 0 3948`.

## 7. Audit limitation (recorded)

- One combined shell verification command (multi-`grep` plus a `python3 -c` arithmetic check) was **permission-denied** by the sandbox. Per the read-only lane rule it was not retried and not wrapped in another interpreter; every check it carried was completed with the dedicated `grep` tool plus the live reads, and all sums in §3 were verified by hand. No other tool was denied.

## DECISION: APPROVED

Blocking findings from r5: **F-1-r5 resolved, F-2-r5 resolved.** Advisories W-1/W-3 resolved in the normative step (L180) with two stale carry-over lines (W-1-r6, W-2-r6) that are non-blocking and fail-safe. Cleared for B1 implementation; the file-scoped budget for `src/kernel/task/boot_sdf.hpp` is **433 → 455** (delta 22).
