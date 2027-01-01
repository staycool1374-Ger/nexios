# PLAN AUDIT r5 — #811 WP2 Stage B+C (SIL 3)

- **Report:** `audits/report-20270101T123247Z-plan-811-wp2-stage-bc-r5.md`
- **Plan under audit:** `audits/plan-811-wp2-stage-bc.md` (header `Revision: r4`, 308 lines, uncommitted working-tree edit)
- **Prior audit:** `audits/report-20270101T122709Z-plan-811-wp2-stage-bc-r4.md` — `REJECTED` (F-1 v2-tail step/footprint gap; F-2 magic bump / QE wire-parity pin)
- **Owner decisions:** #811 comment 8280913177 — **Q-4 = B**, **Q-5 = B** (taken from the plan's recorded decision; not re-fetched — MCP not used in this lane)
- **Branch:** `main` (read-only on source/test; only this report written)

## DECISION: REJECTED

r4's two blocking findings **F-1** and **F-2** are substantively fixed: step 5a (L177-180) now defines the `MemMapPage` v2 gift tail, the ACQUIRE/RELEASE ordering, the size bound and the magic carrier in both files, and the QE pin item exists. All r3-verified facts and the pin arithmetic are intact (see §Verified).

The plan is rejected on two narrow, newly-introduced defects in the **`boot_sdf.hpp` budget row** — the same exact-delta category that r4 rejected, one of them an explicit r4 remediation instruction that was not applied to `AFFECTED FILES`:

1. **F-1-r5 [BLOCKING] — `AFFECTED FILES` L134 contradicts the budget table and step 5a.** L134 still reads "…knob-driven reserved-slot terms, rewritten identity `static_assert`, donation-ring bound **(delta 8)**" — it omits `MemGiftDesc`, the `MemMapPage` v2 tail, the `kMemMapPageGiftCap` bound, and the `kMemMapMagic` v1→v2 bump, and states **delta 8** where §B L75 states **delta 22** and step 5a adds the new work. r4 remediation item 3 explicitly required "add the same change to AFFECTED FILES L133". A zero-headroom file (`433/433`, manifest `src/kernel/task/boot_sdf.hpp 433 0 433`) now has two conflicting stated deltas (8 vs 22) in the same document, against the plan's own rule ("a file that overshoots its stated delta returns to plan revision").
2. **F-2-r5 [BLOCKING] — the §B L75 itemization does not sum to the stated delta 22.** The row's parentheticals for the r4 additions sum to **7 + 1 + 4 + 2 + 1 = 15**, not the 14 implied by `delta 22` (revision log L25: "`boot_sdf.hpp` delta 8→22"); base 8 + 15 = **23** ≠ 22. The `kMemMapPageGiftCap` one-liner `inline constexpr uint32_t kMemMapPageGiftCap = CONFIG_MEM_MGR_RETURN_SLOTS + CONFIG_MEM_MGR_DONATION_RING;` is 100 chars and wraps to 2 lines under `ColumnLimit: 80` (`.clang-format:5`), so the "(2)" item is real; and "`kMemMapMagic` v2 comment (1)" is +1 only if a new comment line is added (the existing inline comment at `boot_sdf.hpp:268` could be edited in place at 0 cost). As written, a coder following step 5a literally lands at 23 lines and breaches the 22-line stated delta.

### Exact corrections (minimal, for the planner — apply as r5)

- **C-1 (fixes F-1-r5):** rewrite `AFFECTED FILES` L134 to match §B L75 + step 5a, e.g.:
  `- src/kernel/task/boot_sdf.hpp — knob-driven reserved-slot terms, rewritten identity static_assert, donation-ring bound; MemGiftDesc + MemMapPage v2 gift tail (gift_head/gift_tail/gift_count/gifts[kMemMapPageGiftCap], ACQUIRE/RELEASE, ≤4096 B); kMemMapMagic v1→v2 bump (delta 22).`
- **C-2 (fixes F-2-r5):** make the L75 itemization sum to the stated delta. Pick exactly one:
  - **(a) keep delta 22, itemize 14 added lines** — e.g. `MemGiftDesc` struct 7 + `static_assert(sizeof(MemGiftDesc)==24)` 1 + tail fields 4 + `kMemMapPageGiftCap` constexpr **2** (wraps at 80 cols) + `kMemMapMagic` v2 comment edited in place **0** = 14; 8 + 14 = 22, ceiling 455, Σ(B) 193, Σ 943, `ALLOWANCE_LINES` 10293, `TOTAL_CEILING` 156024 (everything already written stays correct); **or**
  - **(b) delta 23, itemize 8 + 15** — ceiling **456**; Σ(B) **194** (41+8+23+24+14+12+6+8+16+8+8+4+16+6); Σ **944**; `ALLOWANCE_LINES` **10294** (named 8700+944 = 9644 + other 650 = 10294); `TOTAL_CEILING` **156025** (145731+10294); then update L25, L75, L88, L117-119 and C-1 accordingly.
  Also state explicitly whether `MemGiftDesc` carries a doc comment and whether `kMemMapMagic`'s comment is edited in place or added, so the 14/15 count is unambiguous.

### Advisory (non-blocking)

- **W-1-r5 [new] — PD literal suffix in the QE pin item.** L180/L248 write both constants as `0x4D454D52u`, but the PD define is `#define MEM_MAP_MAGIC 0x4D454D51UL` (`userspace/mem-mgr-pd.c:30`), and `tools/meson/tests/test_mem_mgr_wire_parity.py:168-170` literal-matches `"0x4D454D51u"` (kernel) and `"MEM_MAP_MAGIC 0x4D454D51UL"` (PD). State the suffix pair explicitly: kernel `kMemMapMagic == 0x4D454D52u`, PD `MEM_MAP_MAGIC == 0x4D454D52UL`, so the QE handoff is unambiguous. (`src/kernel/test/test_mm_usermgr.cpp:179` compares against `sdf::kMemMapMagic` symbolically — no QE change needed there.)
- **W-2-r5 (carried from r4 W-2) — `death_notify.cpp` delta 6 is still unjustified under Q-4 = B.** L86 row (`328 / 328 | 6 | 334`) and L146 ("death-origin tagging (Option B origin bit)") have **no corresponding edit in any step** (steps 1-34 never name `src/kernel/ipc/death_notify.cpp`), and INV-811-2 (L156) states `DeathNotify::latch_death` (`scheduler_terminate.cpp:164`) is unchanged. Under Option B the death-origin tag is the `MemGiftDesc.origin` byte written kernel-side by `mem_mgr_return` (step 5a L178, "origin 0 = client return, 1 = death donation"), not by `death_notify.cpp`. The row is an **unused allowance** (harmless to `check_footprint.py`, which only sums deltas) — either annotate it "allowance only; file expected untouched" or drop it (Σ(B) 193→187, Σ 943→937, `ALLOWANCE_LINES` 10287, `TOTAL_CEILING` 156018, named 8700+937 = 9637 + 650 = 10287, drop the `EXPECTED_DELTAS` row). If dropped, re-run C-2 arithmetic on top.
- **W-3-r5 [new] — pin values not stated, one pin ill-typed.** State the exact expected offsets for the QE pin: `offsetof(MemMapPage, gift_head) == 2104`, `gift_tail == 2108`, `gift_count == 2112`, `offsetof(MemMapPage, gifts) == 2120` (8-byte alignment after the 3 × u32 + 4 B pad), `sizeof(MemMapPage) == 2408`, `sizeof(MemGiftDesc) == 24`. `gift_count <= kMemMapPageGiftCap` is a runtime invariant — assign it to the `mm_usermgr_*` kernel test leg (L240 already co-asserts ring occupancy 8); the Python header-parity script cannot assert a runtime counter.

---

## Verified facts (this audit)

### 1. F-1 (r4) — RESOLVED
- Step **5a** (L177-180) is a numbered B1 step and defines everything r4 asked for:
  - `struct MemGiftDesc { uint64_t receipt; uint64_t handle; uint32_t origin; uint32_t client_id; }` → 24 B (8+8+4+4), `static_assert(sizeof(MemGiftDesc) == 24)`; `receipt` = §3.3 packed `slot:8 | seq:40 | gen:16` (64 bit); `origin` 0 = client return / 1 = death donation; `client_id` = originating client PID (0 for death).
  - `MemMapPage` v2 tail after `entries[64]`: `uint32_t gift_head`, `uint32_t gift_tail`, `uint32_t gift_count`, `MemGiftDesc gifts[kMemMapPageGiftCap]`; `kMemMapPageGiftCap = CONFIG_MEM_MGR_RETURN_SLOTS + CONFIG_MEM_MGR_DONATION_RING` = 4 + 8 = **12** (defaults per design §6.1/§7.4, plan L55).
  - Ordering: kernel writes descriptor fields, releases `gift_tail`; PD acquires `gift_tail` before reading, releases `gift_head` after drain; monotone indices mod cap; `gift_count <= kMemMapPageGiftCap`.
  - **Size math verified live** (`src/kernel/task/boot_sdf.hpp:256-270`): header 56 B (3 × u32 + 4 pad + 3 × u64 + 3 × u32 + 4 pad) + `entries[64]` × 32 B (`MemMapEntry` 32 B, `static_assert` at :255) = **2104 B**; v2 tail 3 × 4 B + 4 B pad = 16 B → `gifts` at **2120**; 12 × 24 B = 288 B → **2408 B** ≤ 4096 (`CONFIG_PAGE_SIZE`), 8-aligned → `sizeof` 2408. The plan's "current 2104 B + 16 B header + 12 × 24 B = 2408 B" is exact.
  - `static_assert(sizeof(MemMapPage) <= CONFIG_PAGE_SIZE)` already exists (`boot_sdf.hpp:269-270`) and is retained.
- §B L75 now carries the v2 tail in the `boot_sdf.hpp` row with delta 22 / ceiling 455 (subject to F-2-r5 above).

### 2. F-2 (r4) — RESOLVED
- Magic bump stated for **both** carrier sites, both verified live: `kMemMapMagic = 0x4D454D51u` at `src/kernel/task/boot_sdf.hpp:268` and `#define MEM_MAP_MAGIC 0x4D454D51UL` at `userspace/mem-mgr-pd.c:30` (rejected at `:170` → both must move together). L179 states the bump to `0x4D454D52` v2 with **no v1 fallback path, no dual carrier**.
- QE-owned pin item present at L180 (B1 step 5a) **and** §TEST STRATEGY L248: `kMemMapMagic`/`MEM_MAP_MAGIC` v2, `sizeof(MemGiftDesc) == 24`, `offsetof(MemMapPage, gifts)`, `sizeof(MemMapPage) <= 4096`, `gift_count <= kMemMapPageGiftCap`; DEV does not edit the test file (L151, L180, L248).
- Current-pin conflict confirmed and correctly handed to QE: `tools/meson/tests/test_mem_mgr_wire_parity.py:168-170` hard-pins the v1 literal strings → will fail on B1 until QE updates them in the same increment (intended, test sanctity preserved). `src/kernel/test/test_mm_usermgr.cpp:179` compares against the symbolic `sdf::kMemMapMagic` → unaffected.
- Kernel magic writers `src/kernel/task/boot_sdf.cpp:1595,1645` store `kMemMapMagic` (symbol) → bump propagates without touching that file.

### 3. Footprint arithmetic vs `tools/meson/check_footprint.py` manifest semantics — SOUND (except F-2-r5)
Gate semantics read from `check_footprint.py:211-278` and `:332-343`: row `path baseline delta ceiling`, `ceiling == baseline + delta`, unique paths; `len(entries) == POST_DELETION_FILES`; `Σ baseline == POST_DELETION_LINES`; `Σ delta == ALLOWANCE_LINES`; `Σ ceiling == TOTAL_CEILING`; `named == len(EXPECTED_DELTAS)` with exact per-path delta; non-named delta sum `<= OTHER_POOL_CEILING` (650, currently fully consumed); canonical `.cpp` count excludes `src/kernel/arch/`.
- Σ(A) = 96 + 380 + 96 = **572** ✓ (three new TUs do not exist on disk → baseline-0 rows valid: `src/kernel/memory/mem_mgr_return.{hpp,cpp}`, `src/kernel/syscall/syscall_handlers_untyped.cpp`).
- Σ(B) = 41+8+22+24+14+12+6+8+16+8+8+4+16+6 = **193** ✓ (of which `boot_sdf.cpp` is an increment on an existing named row: 300 → 324, ceiling 1817 = 1493 + 324 ✓).
- Σ(C) = 20+30+16+16+24+12+12+40+8 = **178** ✓ (`task.cpp` +24: manifest `3948 0 3948` → `3948 24 3972` ✓; `vmm_cap.cpp` +8: `225 16 241` → `225 24 249` ✓; `syscall_handlers_misc.cpp` 30: `605 0 605` → `605 30 635` ✓; `syscall_handlers_shm.cpp` 20: `125 0 125` → `125 20 145` ✓).
- Σ = 572 + 193 + 178 = **943** ✓; `ALLOWANCE_LINES` 9350 + 943 = **10293** ✓ (named 8700 + 943 = 9643; other 650; 9643 + 650 = 10293 ✓); `TOTAL_CEILING` 145731 + 10293 = **156024** ✓; `POST_DELETION_FILES` 506 + 3 = **509** ✓; `POST_DELETION_LINES` stays **145731** ✓; `CANONICAL_CPP` 155 + 2 = **157** ✓ (`mem_mgr_return.cpp`, `syscall_handlers_untyped.cpp`, both outside `src/kernel/arch/`).
- **Live counts re-measured (`wc -l`) match every row**: boot_sdf.hpp 433 (`433 0 433`), boot_sdf.cpp 1793 (`1493 300 1793`), nexios_config.h 2586, syscall.hpp 662, taskdefs.cpp 1201, scheduler_terminate.cpp 640, scheduler.hpp 2304, untyped_handover.hpp 71, untyped_handover.cpp 225, vmm.cpp 735, elf_loader.cpp 1993, cap_types.hpp 194, untyped.cpp 384, death_notify.cpp 328, syscall_handlers_shm.cpp 125, syscall_handlers_misc.cpp 598, elf.cpp 991, elf_shared.cpp 1577, task.cpp 3947, frame.cpp 121, carved_object.cpp 126, proc_fork_carve.cpp 710, vmm_cap.cpp 241, cap.cpp 1786, pd_registry.cpp 771, ipc.cpp 8395, proc_svc.cpp 1651, proc_tcb_caps.cpp 592.
- §D headroom-served rows: `ipc.cpp` 8395 ≤ 8410 with **0** lines allowed (Q-4 option A not selected) ✓.

### 4. No regression in r3-verified facts
- Σ(A) 572, Σ(C) 178, `POST_DELETION_FILES` 509, `POST_DELETION_LINES` 145731, `CANONICAL_CPP` 157 ✓.
- ABI `NEXIOS_ABI_MINOR 0 → 1` (L18, L41, L182) ✓; `UNTYPED_RETURN = 111`, `MAX_SYSCALL = 112` (L38, L181) ✓.
- B1 → B2/B3 → B4 → C1 → C2 staged sequence under Q-5 = B, profile rows `PENDING:WP2` until C2, one new `CONFIG_MEM_MGR_APPS` row in B1 (L16, L172, L215-218) ✓.
- Death donation: **single** hook inside `latch_task_death`, self-claiming `donate_on_death(dead)`, never gated on the `note_death_cause` CAS (L137, L156, L194, L256) ✓.
- INV-811-10 ring-full retention with typed `MEM_RETURN_SLOT_FULL` + occupancy-8 co-assertion (L164, L240) ✓.
- `FRAME_CREATE` (63) permanent retirement to `sys_unimplemented`, never knob-gated (L22, L205, L266) ✓.
- No BRK/rlimits freeze-deny under `CONFIG_MEM_MGR_APPS=0` (L22, L212, L262) ✓.
- Q-4 = B keeps §8.3 gate 4 IPC-queue delta 0 and `ipc.cpp` delta 0 (L110, L290) ✓.
- 3-arch parity (INV-811-8, 2×3 matrix, `mm_usermgr_arch_parity`), test sanctity (L151, L231, L248), SIL 3 gates (L251, L263) ✓.

### 5. Header / history / retrieval dispositions
- `Revision: r4` (L3); audit history includes the r4 rejection with report path (L4); revision log entry 11 records the r4 fixes (L25); STATUS `READY FOR B1 IMPLEMENTATION` (L6); RETRIEVAL DISPOSITIONS intact (L27-34) ✓.

## Verification evidence
- Files read: `audits/plan-811-wp2-stage-bc.md` (all 308 lines), `audits/report-20270101T122709Z-plan-811-wp2-stage-bc-r4.md` (all 65 lines), `tools/meson/check_footprint.py` (1-140, 180-354), `src/kernel/task/boot_sdf.hpp` (160-324), `userspace/mem-mgr-pd.c` (20-44), `tools/meson/tests/test_mem_mgr_wire_parity.py` (140-186), `tools/meson/footprint-manifest.txt` (row greps), `.clang-format` (ColumnLimit 80), `src/kernel/test/test_mm_usermgr.cpp` (165-195), `src/kernel/ipc/death_notify.cpp` (grep), `src/kernel/task/boot_sdf.cpp` (magic writes grep).
- Commands: `git branch --show-current` (`main`), `wc -l` over all §A/§B/§C/§D files, `ls` on the three new TU paths (absent → baseline-0 valid), `date -u`, greps for magic literals / `death_notify` / manifest rows.
- Limitations: GitHub MCP not queried in this lane (owner decisions read from the plan/r4 record; no change since r4). No source/test writes. No patches generated (`audits/rejected_plan.diff` not written — out of this round's write scope; exact corrections inline above).

## DECISION: REJECTED
