# Plan — #191 DEV remainder: M5 spec-doc completion (§8.7 gaps)
# (planner v1, 2026-12-01)

## Deliverable (docs-only, in-place extension, no new file)
Extend repo docs/specs/microkernel-transition.md §8.7 in place (placement:
extend, don't fork — the four gaps are named inside §8.7 already; a new
file would be the 4th home for the same content and orphan inbound links
§9.3 row, M5/M12 ledger rows, transition-table row 101; §8.6/§8.8 size
precedent supports ~85 lines). No other section edited.

1. §8.7 item 1: append two labelled paragraphs (existing text byte-identical):
   - Static format (INV-MK-2): role-indexed tables in task/boot_sdf.{hpp,cpp};
     PdRole (kPdRoleCount = SYNC_SRV+1 = 17, SUPERVISOR=15); per-role
     CapSpec[kMaxCapsPerRole] (=CONFIG_DRIVER_PD_MAX_CAPS) + RowBounds
     record (ceilings max_caps/object_budget/untyped_quota/death_watches +
     declared demand declared_caps/channels/watches/untyped); readers
     sdf_role_restart_class / sdf_role_failsafe / sdf_role_channels; two
     fail-closed checks with typed SdfError and nothing minted:
     sdf_check_bounds (per-row, pre-install) and sdf_check_composition
     (composed vs §7.3 bounds: CAP_MAX_UNTYPED 64, CAP_MAX_DEATH_WATCHES 32,
     CSLOT_COUNT 64 per CNode + restart class per role + fail-safe per
     Critical/Restartable). SUPERVISOR row: policy-only (sdf_policy_only,
     no IRQ/MSIX/MMIO/DMA), zero caps, object_budget 256 (Q7),
     death_watches = declared_watches = CONFIG_MAX_DAEMONS (16),
     declared_channels = 1 (DEATH_NOTIFY), declared_untyped = 0,
     restart class Critical.
   - Boot derivation: last enabled TaskDef in task/taskdefs.cpp
     ({"supervisor", KERNEL, true, supervisor::main}, prio 30, period 0),
     appended AFTER every SPORADIC_SERVER row (daemon set complete at first
     reconcile; earlier PIDs stable: vfsd 2, iocd 3, ...). Prio 30 highest
     SDF (max row 20, harness 10, ceiling 127); period 0 = aperiodic,
     no-deadline I-4-exempt, one deliberate KERNEL exception to the
     sporadic-server parameter rule. Wake sources: death pulse (DeathNotify
     poke at M1 funnel), R-MEM pulse (mem_pressure::pulse_for), tick-tail
     poke (supervisor::service_pending from scheduler_tick.cpp). Row exists
     only under CONFIG_SUPERVISOR (debug 1 / release 0); at 0 the table is
     row-for-row pre-#191 and entry points are inline no-ops. kSupervisorPriority = 30 mirrors table.
2. §8.7 item 3: delete trailing TBD sentence
   ("Restart policy per SDF row... (values TBD at API freeze)."), append in
   order: (a) restart-policy table (M5 interim, landed): one decision pass
   per wake (service_pass), single authority INV-S1 (owns_restart true =>
   tick tail skips daemon::restart_stale_daemons; CONFIG_SUPERVISOR=0 =>
   daemon_mgr drives unchanged); Critical stale => withhold + WARN +
   DAEMON+15 + denied++ (Q12 fail-safe is M12, never silent);
   Restartable stale => daemon::restart_index(i) (single mutator, INV-S2);
   OK => epoch++/g_server_epoch[role]++/slot epoch/restarts/
   last_observed_tick + DAEMON+18; failed => WARN + DAEMON+16 + denied++;
   bound MAX_RESTART_COUNT=10 flat no-backoff + DAEMON+7 (interim counter is
   DaemonEntry::restart_count; supervisor per-role restarts is its own).
   Accounting in per-role ServerRecord via supervisor::record(role) — the
   only restart accounting at M5, QE's assert surface. Still owed: per-role
   max restarts + backoff, full revoke-then-retype path, Q12 fail-safe /
   reboot-loop drive (M12). (b) item-2/D4 scope clarification (revoke is
   M12; M5 disposes own slots only, no other-holder revoke). (c)
   client-rebind contract: published per role+restart (server_epoch, slot
   epoch, last_observed_tick, endpoint pid+generation); clients SHALL treat
   epoch bump as rebind trigger (row re-minted, old authority stale);
   rebind re-derives via sdf_rebind (fresh all-or-nothing mints, typed
   refusals) + per-role on_restart_fn (pd_rebind_role -> pd_on_restart);
   stale (pid,generation) fails closed at IPC + scheduler lookup; no rebind
   without epoch change. #515 shares the trigger (policy cache invalidated
   by epoch bump + owner death). Death observation: one DEATH_NOTIFY watch
   per PD (bound §7.3/§10 D8), syscalls 66-68, drained via 35/DEATH_RECV to
   exhaustion per wake (id+gen+cause+tick); stop authority N2/100 N3/101
   from compose-minted TcbCap, never watch slots (Q9).
3. §8.7 item 5: replace body with landed/planned split (M5 landed: class
   supervisor 8 tests incl. sup_composition_holds, sup_sdf_rows_declared,
   sup_epoch_monotonic, sup_slot_empty_after_boundary,
   sup_refresh_fail_closed, failsafe x3; mk_death_visible_bounded under
   load; cap_broker_live; M12 planned: srv_supervisor loop + counts +
   backoff + Q12 + reboot guard). Fixes stale srv_supervisor-as-landed cite
   (actual M5 class is supervisor; srv_supervisor is M12 per plan doc + §13.3).
4. No change to lines 101 (row correct), 861/994/1001 (§8.7 item 3 refs),
   964 (planned table), §13.3/4 lists. §15 ledger uncommitted-row untouched
   (integration-owned; flagged in issue comment).

## Invariants
Zero production code (no src/lib/userspace/nexios_config/tools/test edits;
no concurrency change). Doc-accuracy: every normative claim names its
symbol; claim without symbol = defect. No §8.7.N decimal subsections, no ####
(audit precedent); labelled paragraphs only. Items keep numbers+order.
M5-only scope; M12 marked future. INV-S* referenced, never redefined.

## Validation
Symbol-existence grep list (fix text not code on miss); no §8.7.N hits;
exactly 3 §8.7-item-3 refs; cited §§ exist. supervisor 8/8 + cap_broker 6/6
x86_64 debug (claims true); check-style 0; 3-arch build smoke. Audit
evidence: git diff main -- docs/specs/microkernel-transition.md >
audits/pending_spec_191.diff. Docs-only SIL 3 audit; on APPROVED mirror to
vault (§8.7 block content-identical) + graphify update + §8.7 block diff empty.

## Risks
S2: claim without symbol = false audit evidence (mit: symbol grep proof).
S2: landed/planned conflation (mit: explicit split + Still-owed sentence).
S2: §8.7.N headings repeat (mit: grep). S2: policy copy fork with §9.3
(mit: mechanism/accounting only, defer membership to §9.3). S3: interim/
full ambiguity (mit: explicit scope paragraph). S3: repo/vault drift (mit:
same-cycle mirror + diff). S3: §15 ledger stale (out of diff; flagged).
