# #811 staged increment B2 — QE test-side handoff (Q-4=B / Q-5=B)

DEV production for B2 lands on `main` in `userspace/mem-mgr-pd.c` only (plan
`audits/plan-811-wp2-stage-bc.md` steps 11–14; code audit
`audits/report-20270101T*-code-811-b2.md`). **DEV did not edit any test file.**
All items below are QE-owned on `testbed`.

## What B2 production changed

- `userspace/mem-mgr-pd.c`: static `holes[4]`, `quarantine[4]`, `unclaimed[4]`,
  `g_folded[12]` receipt cache, monotonic `g_gift_cursor`, `g_fold_gen`, one-shot
  `g_dry_latched`; `drain_gifts()` reads the **read-only** Q-4=B v2 descriptor
  ring in `MemMapPage` tail (no write to `g_map`), dedupes by packed receipt,
  parks `origin=0` client gifts in `unclaimed[4]`, folds `origin=1` death
  donations on provenance alone, quarantines malformed descriptors, stops
  draining on unclaimed overflow and emits one supervisor `Notify` dry pulse
  (`0x4D454D5000000000ULL | 8`). Doorbell wake is the existing
  `sync::Notify` pulse — zero IPC-queue delta (§8.3 gate 4).
- `MEM_OP_FREE` now implements §3.3 step 2 (identity already checked by
  `resolve_identity`; live grant → well-formed receipt → drained unclaimed
  match → pinned `MEM_ERR_PINNED` no-state-change → watermark/hole fold →
  budget release → reply `status=0, phys, pages, arg=fold_gen`).
  `g_unclaimed` occupancy is computed live (audit F1), `g_folded` uses a
  monotonic 12-entry cursor (audit F2), receipts bind to `client_id` and
  folded failures stay retryable (audit F8). `MEM_OP_ALLOC` recycles hole
  remainders first. `BUDGET_SET` stays `MEM_ERR_POLICY`; C1-only ops stay
  `MEM_ERR_UNSUPPORTED`; `CONFIG_MEM_MGR_APPS` arm unchanged until C2.
- `src/kernel/syscall/syscall_handlers_sync.cpp` (+25 lines, named footprint
  delta): `SYS_NOTIFY` routes a `kMemPressurePulseBase` pulse addressed to
  the composed `MEM_PRESSURE_EP` badge (`0x4D02u`) from the live mem-mgr PD
  to `pd_registry::role_pid(PdRole::SUPERVISOR)`'s Notify — no hardcoded
  PID, no kernel-origin IPC item (audit F4).

## Mandatory QE test-side updates

1. `src/kernel/test/test_mm_usermgr.cpp:362-375` —
   `test_mm_usermgr_free_stage_a_deny`: the Stage-A pin
   `FREE -> MEM_ERR_UNSUPPORTED` is **obsolete** now that B2 enables FREE.
   Replace with the §3.3 wire-state pins (`MEM_ERR_NO_RECEIPT` for
   `arg==0`, `MEM_ERR_STALE_RECEIPT` for an unmatched receipt,
   `MEM_ERR_BUSY` on unclaimed overflow / pinned quarantine), keeping
   `BUDGET_SET -> MEM_ERR_POLICY`.
2. New B2 `mm_usermgr` legs (QE-owned names/counts):
   - client gift drain + `FREE{handle, receipt}` → `MEM_ERR_OK`,
     `rep.arg == fold_gen`, `rep.phys`/`rep.pages` valid, PMM free-page
     delta 0, client budget released, hole/watermark reused by `ALLOC`;
   - FREE twice → typed deny (current precedence checks the live grant
     first, so a released grant yields `MEM_ERR_NOT_YOURS`; §3.3 text says
     `MEM_ERR_STALE_RECEIPT` — QE to pin the agreed precedence, or DEV will
     align in the next increment); FREE with `arg==0` on a live grant →
     `MEM_ERR_NO_RECEIPT`; FREE with no drained gift → typed deny;
   - `origin=1` death donation folded on provenance alone (no receipt);
   - unclaimed overflow (5 client gifts) → stop draining, `MEM_ERR_BUSY`,
     one dry pulse; pinned grant FREE → `MEM_ERR_PINNED` with no state
     change (grant, budget and gift remain live until UNPIN in B4);
   - `snapshot_restore()` + `mem_mgr_return::snapshot_reset()` → PD
     `g_gift_cursor` and fold cache rewind cleanly (no ignored post-restore
     gifts).
3. `tools/meson/tests/test_footprint_gate.py:205-207` — B2 footprint pins:
   `sum(EXPECTED_DELTAS.values()) == 9250`, `9250 + 650 == ALLOWANCE_LINES
   == 9900`, `145731 + 9900 == TOTAL_CEILING == 155631` (B1 was
   `9225/9875/155606`). Until this lands the host footprint-gate test fails
   on its B1 pin.
4. `servers` timing race exposed during B2 development: x86_64 debug
   `fault_kill_clears_daemon_cell` intermittently failed with
   `[LEAK: PMM +13]` + `Tasks +1` (`qe_mk1` pid=21 still BLOCKED at check
   time, then `[SNAP:DAEMON] killing post-snapshot daemon pid=21` runs
   *after* the leak check). Stashing only `userspace/mem-mgr-pd.c` made
   `servers` 93/0; adding 8 KiB of unused BSS alone also stayed 93/0 —
   a daemon-restart/snapshot-ordering race, not B2 logic. Latest tree
   passes `servers` 93/0 locally; QE to harden `snapshot_restore()`
   (kill post-snapshot daemons before `ResourceTracker::check`, or settle
   the daemon restarter in `test_mk_death.cpp`) and re-verify on 3 arches.

## Verification gate (QE station `nexios-qe`)

- Host gates: `validate_style.py --severity error --quiet`,
  `check_footprint.py`, `test_footprint_gate.py`,
  `test_mem_mgr_wire_parity.py`, `check-config.py`.
- 2×3 matrix `mm_usermgr` (x86_64/aarch64/riscv64 × debug/release) + ON
  builddir (`-Dconfig_defs=-DCONFIG_MEM_MGR_SRV=1,-DCONFIG_MEM_MGR_BOOTSTRAP=1`)
  `mm_usermgr` on all 3 arches; `core_syscall`, `capability`, `elf_loader`,
  `selftest`, `servers`.
- Attach `./scripts/wait_station.sh 811 qe-station` and post the verdict
  before handing #811 back to DEV for B3/B4/C1/C2.
