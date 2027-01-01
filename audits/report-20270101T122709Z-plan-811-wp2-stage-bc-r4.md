# PLAN AUDIT r4 (confirmation) — #811 WP2 Stage B+C (SIL 3)

- **Report:** `audits/report-20270101T122709Z-plan-811-wp2-stage-bc-r4.md`
- **Plan under audit:** `audits/plan-811-wp2-stage-bc.md` (working-tree revision after `22261d00e`; header still `Revision: r3`)
- **Prior audit:** `audits/report-20261231T162447Z-plan-811-wp2-stage-bc-r3.md` — `APPROVED (BLOCKED ON OWNER DECISION Q-4, Q-5)`
- **Owner decision record:** #811 comment 8280913177 — **Q-4 = B**, **Q-5 = B** (read via `gh issue view 811 --comments`; MCP unreachable from this lane — recorded limitation)
- **Branch:** `main` @ `b9dec9071` (plan uncommitted, 14+/12− vs HEAD)
- **Mode:** read-only on source/test. Only this report was written (no `audits/rejected_plan.diff` — per this round's write scope; exact remediation is inline below).

## DECISION: REJECTED

The owner decisions are recorded **faithfully and consistently**, and **no r3-verified fact regressed**. The plan is rejected on one narrow, newly-binding consequence of Q-4 = Option B: **B1 now requires a `MemMapPage` v2 wire layout, and the plan neither names a B1 step for it nor pays for it in the exact-delta footprint accounting, nor assigns the coupled B1 partner updates (PD `MEM_MAP_MAGIC`, QE wire-parity pin).** With `boot_sdf.hpp` at 433/433 (zero headroom) and its +8 delta fully itemized, DEV cannot implement B1 as approved without breaching the plan's own exact-delta rule ("a file that overshoots its stated delta returns to plan revision").

---

## 1. Owner decisions recorded faithfully? — YES

Verified verbatim against #811 comment 8280913177:

| Item | Owner comment | Plan | Verdict |
|---|---|---|---|
| Q-4 = B | read-only descriptor ring in reserved `MemMapPage` v2 tail + existing `Notify` doorbell; gate-4 IPC queue delta literally 0; no new kernel-origin send primitive; wire version bump + parity pin in B1 | header L7; step 5 (L175); step 12 (L184); risk [S2] L259; §DECISION 1 L274-289; `ipc.cpp` row L109 = `0 (Q-4 option A not selected; …)` | FAITHFUL |
| Q-5 = B | staged B1 → B2/B3 → B4 → C1 → C2 in #811, own code audit + 3-arch gate per increment, profile rows `PENDING:WP2` until C2, #811 DoD unchanged | header L8; increments at L166-215; per-increment audit L246; 2×3 matrix L223-224; `PENDING:WP2` rows L48 | FAITHFUL |
| no lingering block | — | no normative "BLOCKED ON OWNER DECISION" (only audit-history line L4 quoting the r3 verdict — correct as history); no Option-A dual-path in any normative step (only the negative rationale at L109 and the preserved decision record L284-289) | CLEAN |

## 2. r3-verified facts — NO REGRESSION

- Footprint arithmetic unchanged and correct: Σ(A)=572 (96+380+96); Σ(B)=179 (41+8+8+24+14+12+6+8+16+8+8+4+16+6); Σ(C)=178 (20+30+16+16+24+12+12+40+8); Σ=**929**; `ALLOWANCE_LINES` 9350→**10279** (8700+929+650); `TOTAL_CEILING` 145731+10279=**156010**; `POST_DELETION_FILES` 506→**509**; `POST_DELETION_LINES` stays **145731**; `CANONICAL_CPP` 155→**157**.
- ABI `NEXIOS_ABI_MINOR 0→1` (L177); `UNTYPED_RETURN = 111`, `MAX_SYSCALL = 112` (L176, test leg `mm_usermgr_abi_surface` L241).
- B1..C2 sequence intact (B1 steps 1-10, B2 11-14, B3 15+, B4 L195, C1 L199, C2 L209).
- Death-donation hook single-site inside `latch_task_death` (step 15, risk [S1] L252, `mm_usermgr_death_split_path` incl. pre-recorded-cause path).
- Ring-full retention INV-811-10 (retain + typed `MEM_RETURN_SLOT_FULL` + dry latch + occupancy-8 co-assertion).
- `FRAME_CREATE` (63) permanent retirement to `sys_unimplemented`, never knob-gated (L22, L200); BRK/rlimits **not** freeze-denied under `CONFIG_MEM_MGR_APPS=0` (L22).
- Cross-arch parity (§TEST STRATEGY `mm_usermgr_arch_parity`, 2×3 matrix), test sanctity (QE owns `src/kernel/test/**`, `tools/meson/tests/**`; DEV stub names only), SIL 3 gates (plan audit → per-increment code audit → 2×3 before profile flip).

## 3. B1 readiness — BLOCKED (findings)

### F-1 [BLOCKING] `MemMapPage` v2 tail layout has no defining step and no footprint line
Q-4 = Option B is now binding, and the plan's own decision record (L284) specifies the v2 tail exactly: `gift_head`, `gift_tail`, `GiftDesc[CONFIG_MEM_MGR_RETURN_SLOTS + CONFIG_MEM_MGR_DONATION_RING]` with an explicit client/death origin tag and a death batch count, ACQUIRE/RELEASE on the counters, `static_assert(sizeof(MemMapPage) <= 4096)`. But:
- The wire struct lives in `src/kernel/task/boot_sdf.hpp` (`MemMapPage` at `:256-270`, `kMemMapMagic` at `:268`; wire structs are pinned there per plan L11) and is **433/433** — zero headroom, manifest `boot_sdf.hpp 433 0 433`.
- §B row L74 allocates **delta 8** to `boot_sdf.hpp`, fully itemized (knob-driven reserved-slot terms + identity `static_assert` 4→6 lines + `static_assert(CONFIG_MEM_MGR_DONATION_RING <= 8)`), **0 lines for the v2 tail**.
- No B1 step (1-10) defines the `MemMapPage` v2 tail / `GiftDesc` struct / the size-offset `static_assert`. Step 5 (L175) only *writes* "the Option B `MemMapPage` v2 descriptor-ring write" — it presupposes the layout exists. AFFECTED FILES (L133) and the §B row contradict the risk row L259 ("B1 implements the v2 wire layout").
- Feasibility is fine (current layout: 2104 B of a 4096 B page — 1992 B free, ample for 12 descriptors), so this is purely a step/accounting defect, not a design flaw.

### F-2 [BLOCKING, coupled to F-1] Wire-version bump carrier + B1 partner updates unassigned
The plan's stated "`MemMapPage` v2 wire bump + QE parity pin in B1" (L7) has no step, and the coupled edits are unlisted:
- `src/libc`-independent PD constant `MEM_MAP_MAGIC 0x4D454D51UL` at `userspace/mem-mgr-pd.c:30`, enforced at `:169-170` (`map_ready()` rejects any other magic). If B1 bumps the kernel magic, **B1 must also bump the PD constant** (ungated userspace) or the PD will refuse the map page between B1 and B2 — the plan's first PD touchpoint is step 12 (B2). Alternatively the version must ride a new tail `version` field with the magic unchanged. The plan must say which; it currently says neither.
- QE-owned pin `tools/meson/tests/test_mem_mgr_wire_parity.py:168-170` hard-pins `kMemMapMagic == 0x4D454D51u` and `MEM_MAP_MAGIC 0x4D454D51UL`; the B1 parity-pin handoff item (fields the pin must assert: `MemMapPage` v2 size/offset, `gift_head`/`gift_tail` offsets, descriptor size/origin/batch) is absent from §TEST STRATEGY (L230-243) and from the B1 increment. Existing kernel test `src/kernel/test/test_mm_usermgr.cpp:179` compares against `sdf::kMemMapMagic` (self-referential, no QE change needed) — no action there.

## Required remediation (exact, minimal — for planner; apply as r4)

1. **New B1 step (e.g. 5a) in `src/kernel/task/boot_sdf.hpp`:** define the `MemMapPage` v2 tail — `struct MemGiftDesc { uint64_t handle; uint64_t gen; uint32_t slot; uint32_t origin; uint32_t batch; }` (or exact field set), `gift_head`/`gift_tail` (u32) + origin tag/batch in the page, `static_assert` on `sizeof(MemGiftDesc)` and on `offsetof(...) + sizeof(tail) <= CONFIG_PAGE_SIZE`, ACQUIRE/RELEASE comment on the counters, and the version carrier (magic bump `kMemMapMagic` v1→v2 token **or** explicit tail `version` field).
2. **State the version carrier and the B1 partner edit:** either bump `userspace/mem-mgr-pd.c:30` `MEM_MAP_MAGIC` in B1 (ungated, 1 line) or keep the magic and version via the tail field; add the corresponding QE handoff item to §TEST STRATEGY B1: update `tools/meson/tests/test_mem_mgr_wire_parity.py:168-170` to pin the v2 magic/version + tail offsets/`MemGiftDesc` size (QE-owned; DEV must not edit it).
3. **Re-account the footprint exactly (no placeholders):** `boot_sdf.hpp` row L74 delta 8 → **N** (illustrative N = 22 for ~14 added lines: `MemGiftDesc` ~6 + tail fields ~4 + asserts ~3 + version constant ~1), new ceiling `433 + N`; add the same change to AFFECTED FILES L133; recompute Σ(B) = 179 − 8 + N, Σ = 572 + Σ(B) + 178, `ALLOWANCE_LINES` = 9350 + Σ, `TOTAL_CEILING` = 145731 + `ALLOWANCE_LINES` (illustrative for N = 22: Σ(B)=193, Σ=943, `ALLOWANCE_LINES`=10293, `TOTAL_CEILING`=156024). Planner computes N from the exact line count.
4. **Bump the header:** `Revision: r4`, append this report to the Audit history (L3-4), and restate STATUS as `READY FOR B1 IMPLEMENTATION` only after items 1-3 are in.

## Advisory (non-blocking)
- **W-1** (carried from r3): revision header still `r3`; bump with the r4 edit above.
- **W-2:** §B `death_notify.cpp` row L85 rationale ("Option B descriptor-ring origin bit") is plausible but the origin bit is set by the ring writer (`mem_mgr_return`), not by `death_notify.cpp`; if that file ends up needing 0 lines, leave it untouched (ceiling is an allowance, arithmetic still holds). Clarify only if the edit is actually required for death-origin tagging.

## Verification evidence (this audit)
- Files read: `audits/plan-811-wp2-stage-bc.md` (header L1-10; footprint §A-§E L52-123; affected files L133-146; steps L166-215; test strategy L218-246; risks L250-291), `audits/report-20261231T162447Z-plan-811-wp2-stage-bc-r3.md`, `git diff HEAD -- audits/plan-811-wp2-stage-bc.md` (14+/12−), `src/kernel/task/boot_sdf.hpp:240-300`, `src/kernel/task/boot_sdf.cpp:1581-1645` (magic writes), `userspace/mem-mgr-pd.c:30,165-170`, `tools/meson/tests/test_mem_mgr_wire_parity.py:160-180`, `src/kernel/test/test_mm_usermgr.cpp:174-186`, `tools/meson/footprint-manifest.txt:408-409`.
- Patches applied: none. Limitation: GitHub MCP unavailable in this lane; owner comment retrieved via `gh` CLI (same body).

## DECISION: REJECTED
