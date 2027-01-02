# QE coordination handoff — #811 Stage C1 production prerequisites

DEV tree: `main` `00101cfcf` (merged `origin/testbed` B3/B4/C1 test pins,
station history `/dat/testhistory/dev811-c1-merged-main-station.log`, 782/0;
`79b93d89d` B3+B4 audit APPROVED `audits/report-20270101T232748Z-code-811-b3b4.md`).
Owner direction (`#811` comment `8307915040`): **DEV pickup for C1/C2; resolve
production-side C1 items and coordinate with QE pins before C2.**

All three production-side C1 items below require QE test-side pin changes
first (they are pinned to the Stage B behavior in the current tree). DEV will
implement the kernel/PD changes immediately after QE lands the coordinated
pins in the same cycle; no unilateral ABI/wire break is made here.

## 1. Ring-epoch resync (B3 follow-up, `audits/qe-811-b34-handoff.md` item 2)

- **Problem:** `drain_gifts()` (`userspace/mem-mgr-pd.c:388-407`) detects a
  kernel `snapshot_reset()` ring rewind only via `cur > tail`. If a reset
  rewinds `gift_tail` to 0 and exactly one new gift is published before the
  next RPC, `cur == tail` and the descriptor is ignored.
- **Proposed production fix (zero wire-layout change):** kernel
  `mem_mgr_return::snapshot_reset()` increments `gift_head` as a monotonic
  ring epoch (header field at offset 2104, currently always 0 and unused by
  kernel; `gift_tail`/`gift_count` still reset to 0). PD stores
  `g_gift_epoch`; on `epoch != g_gift_epoch` it resets `g_gift_cursor`,
  `g_folded_count`/`g_folded_cursor`, `g_quarantine` and `g_unclaimed` before
  draining. PD remains read-only on `g_map`.
- **QE pin changes required:** `test_mm_usermgr_snapshot_quiesce:802`
  `JARVIS_ASSERT_EQ(0U, page->gift_head)` → epoch monotonic (`>= 1`, or
  capture-before/after `== before + 1`); `gift_tail == 0` and
  `gift_count == 0` stay. Offsets in `test_mm_usermgr.cpp:158-163` and
  `test_mem_mgr_wire_parity.py:225-226` unchanged.

## 2. Receipt-slot / ring-head lifetime (audit F-note 5, before C2)

- **Problem:** kernel `g_slots[4]`, `page->gift_tail` and `page->gift_count`
  advance only on `install_gift` and are cleared only by `snapshot_reset()`;
  there is no production release/head-advance path (plan r4 step 5a expects
  the PD to release `gift_head` after drain). After 4 installs per boot the
  donation path returns `MEM_RETURN_SLOT_FULL` regardless of manager drain —
  affects INV-811-10 retry and `mm_usermgr_death_reclaim` full-slot semantics.
- **Owner/QE decision required:** pick the drain-ack carrier —
  (a) extend the composed `SYS_NOTIFY(0x4D02u, pulse)` route with a bounded
  "drained up to tail" cursor encoding (no syscall-slot growth, ABI minor
  unchanged), or (b) add a dedicated syscall slot 112 (ABI minor 1 → 2,
  golden surface regeneration). DEV recommends (a): no ABI churn, fail-closed
  badge authentication already in `syscall_handlers_sync.cpp:51-70`.
- **QE pins required after choice:** released-slot reuse across >4
  install/drain cycles with PMM delta 0; full-slot leg
  (`mm_usermgr_return_slot_full`) still typed `MEM_RETURN_SLOT_FULL` when the
  PD is genuinely stalled.

## 3. FREE-twice precedence (audit N1)

- **Problem:** `userspace/mem-mgr-pd.c` `MEM_OP_FREE` currently checks the
  live grant before the receipt, so FREE twice returns
  `MEM_ERR_NOT_YOURS`, while design §3.3/§10 say `MEM_ERR_STALE_RECEIPT`.
- **Proposed production fix:** move the receipt/unclaimed-match check ahead
  of the live-grant check (identity check stays first, one fold point stays
  intact, `MEM_ERR_PINNED` stays no-state-change).
- **QE pin changes required:** `test_mm_usermgr_free_stage_a_deny:399-403`
  `NOT_YOURS` → `STALE_RECEIPT` for FREE with no live grant + unmatched
  receipt; verify `NO_RECEIPT` on a live grant and `NOT_YOURS` for a
  foreign owner/identity remain unchanged.

## 4. C1 production flip prerequisites (plan steps 22–29)

Once items 1–3 pins land, DEV ships:
- step 22: `syscall.hpp:592,664` slot 63 → `&Syscall::sys_unimplemented`
  (permanent, never knob-gated; `FRAME_CREATE = 63` enum retained as retired);
- step 23: delete `sys_frame_create` in `syscall_handlers_shm.cpp:51-92`;
- step 24: `cap::retype` / `sys_cap_retype` arg3 child-handle destination
  (CNode install into composed app CSpace);
- step 25: slots 44–46 dispatch to the mem-mgr RPC for composed clients;
- steps 26–29: caller migration (`frame.cpp`, `carved_object.cpp`, ELF loader,
  VMM, task, IPC, proc-mgr app CSpace composition) with exact footprint
  deltas; then C2 release-profile flips (steps 30–34).

QE to land pins for `mm_usermgr_retype_only`, `mem_mgr_static_pools_leg`,
`mm_usermgr_app_reachability`, ABI golden slot-63 retirement and
`CAP_RETYPE` arg3 in the same cycle, then hand #811 back to DEV with
`./scripts/wait_station.sh 811 qe-station` green.
