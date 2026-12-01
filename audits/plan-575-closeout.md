# PLAN: Issue #575 close-out — R-MEM warning path verified in-tree; fail-safe drive half stays on #634; no residual production code

## Retrieval record (check-7)

| Query | Disposition |
|---|---|
| graphify query "mem_pressure latch warning supervisor notify trip site" | **USED** — Notify/set_task_ready/wait nodes confirm the poke is a scheduler wakeup (no lock); no mem_pressure node in graph (predates #575) → files read as well |
| graphify query "mem_pressure … supervisor mem-mgr exhaustion" | **USED** — MemPool/mempool.hpp nodes located the POOL_EMPTY trip surface |
| graphify query "PMM freeze is_frozen STATIC_POOLS_ONLY freeze call site" | **IGNORED** — malloc/calloc noise, zero PMM-freeze edges; replaced by direct read of taskdefs.cpp:1014-1016 |
| obsidian "mem_pressure" | **USED** — audits/design-193-memmgr.md §7.1 (WARN-1 ≤2-tick contract, MEM_PRESSURE_WATCH/RECV = 105/106) + audits/plan-191-515-supervisor-m5.md (slot poke discipline) |
| obsidian "M12 supervisor drive" | 0 hits (gap noted; covered by #634 body + docs/specs/oom-rt.md:129-134) |
| obsidian read audits/report-20261127-575-inc2-code.md | **USED** — three S3 findings still open in-tree (plain vs __atomic reads under Leaf lock; "page counts" comment wording) |
| obsidian read audits/plan-639-closeout.md | **USED** — shape/template for a no-code closeout plan |

## AFFECTED FILES
- **None — production code: no change.** mem_pressure.{hpp,cpp}, mem_pressure_notify.{hpp,cpp}, pmm.{hpp,cpp}, mempool.cpp, untyped_handover.cpp, buffer_pool.cpp, syscall_handlers_mem.cpp, daemon/supervisor.{hpp,cpp}, scheduler_tick.cpp, dmesg_catalog.hpp verified as-is; this plan edits none.
- **None — test tree: no change.** src/kernel/test/** is QE-owned and READ-ONLY; hand-offs below, no edits.
- `audits/plan-575-closeout.md` — **new**, this plan (the only artifact the dev lane authors).

## INVARIANTS & CONCURRENCY BOUNDARIES
- **INV-1 (lock-free latch)** — latch() takes no lock, allocates nothing, never panics (pure __atomic_* + one dmesg_push_sev). Callable inside pmm_lock_/mempool_lock_/OOM windows.
- **INV-2 (poke path holds no locks)** — service_pending() runs in the tick tail after scheduler_lock_ release; only lock is the Leaf-rank g_supervisor_lock_ for register/reset.
- **INV-3 (one-shot authority)** — static latch authoritative; exactly one PMM+4 winner row per boot. Production never clears; clear()/snapshot_reset() are test seams only.
- **INV-4 (rate limit)** — subsystem rows budgeted 1-per-64 ordinals; fixed dmesg ring overwrite-oldest bounds the log.
- **INV-5 (no-supervisor retention)** — resolve-then-take keeps pending armed when nobody resolves; never dropped for absent supervisor.
- **INV-6 (post-freeze waterline)** — baseline is first-tick free_memory() after is_frozen(); freeze lands at composition end, threshold live in default config. Window-bytes↔window-bytes only (INV-PMM-1 #639).
- **INV-S1 (single restart authority)** — supervisor owns restarts while owns_restart(); tick tail must not double-drive.
- **INV-S11 (observation-only sink)** — service_pass copies the record, bumps pressure_count, emits one DAEMON+20 WARN, deliberately drives nothing.
- **Test-history discipline** — one row per invocation via sanctioned harness; no manual edits.

## STEP-BY-STEP CHANGES

**1. Verification table (read-only).** Every scope item confirmed at HEAD 87d1c4ff.

Exhaustion → warning record: latch primitive (mem_pressure.cpp:21-45) LANDED; zero-alloc/pre-allocated slot (statics :11-19, fixed ring dmesg.hpp:344-398, row catalog dmesg_catalog.hpp:287-288) LANDED; threshold policy + range (nexios_config.h:325-329, :1544-1546) LANDED; waterline trip (mem_pressure_notify.cpp:83-100) LANDED; tick-tail drive no lock (scheduler_tick.cpp:1236-1239) LANDED; rate-limited latch (latch_notable %64 :51-53; budgeted sites pmm.cpp:53-58, buffer_pool.cpp:382-389/399-406, untyped_handover.cpp:47-52) LANDED.
Supervisor Notify: single-slot registry (mem_pressure_notify.cpp:38-61, seam :63-81 #640) LANDED; pulse/poke/stamp (:101-135) LANDED; production registration + wake loop (supervisor.cpp:342-371) LANDED.
RECV record: PressureRecord 32-B + record()/observed_tick() LANDED; syscall faces WATCH(105)/RECV(106) SMAP-safe LANDED; observation arm (supervisor.cpp:262-277, DAEMON+20) LANDED code (see risk R2 re test coverage); ≤2-tick bound (scheduler_tick.cpp:1239 + notify :133-134; assert test_mem_handover.cpp:1220-1229) LANDED.
Supervisor fail-safe drive (SDF rows): ABSENT BY DESIGN (observation-only, deferred to #634) — M12-DEFERRED → #634 (OPEN). SDF row machinery landed declaration-only (SUPERVISOR=15, kPdRoleCount==17, sdf_role_failsafe bit-only, per-row compose refusal + TASK+24 with M12 marker). Spec boundary oom-rt.md:129-134 scopes it OUT. QE pin failsafe_two_phase_drive stays PASS stub until M12.
Zero-alloc warn path from OOM legs: OOM handler exhausted after pmm_lock_ release (pmm.cpp:414-429) LANDED; frozen-deny legs (:49-60) LANDED; budget-deny funnel (11 sites :37-42) LANDED; MemPool class exhaustion (:105-111, :399-404) LANDED; BufferPool both legs (:376-391, :392-407) LANDED; handover table capped (untyped_handover.cpp:41-54) LANDED.
QE tests: latch-once/no-duplicates (test_mem_handover.cpp:494-534) LANDED; row budget (:962-985) LANDED; trip legs (:760, :852, :918, :556) LANDED; waterline real-drain (:1013, :1415) LANDED; supervisor observes within bound (:1140-1229) LANDED; slot fail-closed/takeover/RECV/seam (:1260, :1358, :1579, test_supervisor.cpp:100-125, test_isolate.cpp:527/1326/1965) LANDED; INV-S11 sink contract (:1610-1626) PASS STUB with STALE blocker note (declared supervisor.hpp:90, accessor :118 via #640 a9ac0c73c) — QE RESIDUAL (test-only); pool-dry RECV face (:1519 real; :1557 stub by design → #635) LANDED/#635; expected counts + last green rows (supervisor 8, memory_pmm 11, mem_handover 20; mem 20/0, supervisor 8/0) LANDED.

**2. Verdict per scope item (no code).**
- Item (1) exhaustion/pressure → warning record: **LANDED**.
- Item (2) supervisor fail-safe drive: **M12-DEFERRED, owned by #634 (OPEN)**; explicitly out of #575 scope; no dev-lane residual.
- Item (3) zero-alloc warn path from OOM legs: **LANDED**.
- Item (4) QE tests: **LANDED**, with one test-only residual (4g: INV-S11 sink stub fill, blocker now stale via #640).

**3. Reconcile with #634 (no double-tracking).** State verbatim in closure: the fail-safe drive half lives in exactly one issue — #634 — and #575 claims none of it (#634 OPEN as #575 follow-up; oom-rt.md:129-134 boundary; supervisor observation-only docs; #634 declaration half already shipped 64d1accfd). Do not re-scope/edit/comment DoD on #634 beyond a single pointer comment. #635/#639 keep own residuals.

**4. Close-out gate on merged tree** (BRIEFING §6, one row per run, verbatim): mem_handover x86_64 → 20/0; supervisor x86_64 → 8/0; memory_pmm x86_64 → 31/0 (TCOUNT MISMATCH WARN-only, hand to QE); mem_handover aa64 + rv64 → 20/0 each (arch markers). Any red ⇒ no close; HALT + bugfix cycle.

**5. Push/evidence base (blocking, non-code).** Confirm HEAD == 87d1c4ff and every cited SHA reachable on origin/main (plan-time remote tip a968699291). Cite only origin-reachable SHAs; request explicit operator push approval if local-only.

**6. Closure-evidence comment on #575:** baseline ab792ec4f; landings 10aec6124 (Inc1), 1459b3eff (Inc2: WATCH/RECV 105/106, slot, poke, ≤2-tick), 158d0671d2 + a9ac0c73c (#640 seam + accessors), 64d1accfd (#634 declaration half); QE deltas fb2e87e10..b8a3f2344, merge 8a0893174; audits plan-575.md + report-20261127-575-plan.md + inc1/inc2-code (3 S3 dispositioned); scope verdicts (1 LANDED / 2 DEFERRED→#634 / 3 LANDED / 4 LANDED + QE residual); fresh gate rows; residual = zero production code; QE re-gate required before owner close; do not close from dev lane.

**7. Follow-ups (paperwork, no code).** S3 hardening issue (PMB free_pages_ non-atomic read from R-MEM tick tail, §11.6; Option A accessor vs B atomic conversion) — recommended over patch. S3 docs hygiene (byte-vs-page comment :91-92; plain/__atomic mixing :40-53 — open from inc2 audit). QE hand-off: fill mem_pressure_inv_s11_sink_contract via supervisor::task() + service_pass, assert copy/bump/DAEMON+20; remove stale blocker note.

**8. Optional residual code — only if auditor rules R3 must land (default: DO NOT implement).** pmm.hpp free_pages_snapshot() relaxed-load accessor; mem_pressure_notify.cpp:87/:95 use snapshot*PAGE_SIZE; preserve INV-1/2/6, no lock/alloc, arch-neutral. Test via watermark + trip legs. Full chain: revised plan-audit → code audit → style → 3-arch mem_handover/supervisor/memory_pmm.

## TEST STRATEGY
- New tests: none (QE-owned, merged; one open QE stub in step 7).
- Classes: mem_handover (x86_64+aa64+rv64 — whole R-MEM face), supervisor x86_64, memory_pmm x86_64.
- Rationale: newest rows are today's greens but off-arch R-MEM rows absent; close-out needs own rows.
- History discipline: auto-append; arch markers; no-summary ⇒ block closure.
- Style: no code change ⇒ no check-style gate; step-8 re-enters plan→audit if implemented.

## SIL 3 / SAFETY RISKS
- [S1] Closing on unowned residual (drive half in title) — mitigation: verbatim transfer + #634 pointer + spec boundary; or keep #575 OPEN (Q1).
- [S1] Citing stub passes as sink coverage — closure must name covered (pulse+≤2-tick) vs uncovered (sink internals) arms separately; QE fill in step 7.
- [S1] Unpushed SHAs — mitigation: step 5 gating + explicit push approval.
- [S2] Non-atomic free_pages_ read from tick tail (§11.6) — stale-by-one-tick outcome; mitigation: step 7 issue or step 8.
- [S2] Exactly-once ack-free pulse (supervisor dying in window loses pulse) — deliberate one-shot (Q12-A); restate in closure.
- [S2] pressure_count global replicated onto all 17 slots — future per-role misread; header-noted + step-7 flag option.
- [S3] Open inc2 S3s in-tree — carried to step 7.
- [S3] Waterline post-freeze only — record in closure.
- [S3] Threshold-pct semantics (1 = 1% consumed) — note in follow-up.

## OPEN QUESTIONS
- Q1 (owner, blocking): close #575 now by reference to #634, or keep OPEN until #634 lands? (QE 11-28 NOT-closeable listed #634/#635 open; all other blockers resolved.)
- Q2: S3 read as follow-up issue (recommended) or Option A this cycle (full chain + 3-arch matrix)?
- Q3 (QE): INV-S11 sink stub fill now or deferred to #634?
- Q4 (process): confirm 87d1c4ff on origin/main; push approval if local-only.
- Q5 (owner): retitle #575 / add blocked-by-#634 relation?
