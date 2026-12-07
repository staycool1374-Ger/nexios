# PLAN (r2): #672 — restore the late-corpse release path in `Scheduler::terminate_err` (TERMINATED-but-unreleased `sys_exit` corpse)

**r2 closure map (audit `report-2026-12-07T08-39-17Z-plan-672.md`, DECISION: REJECTED → resubmitted)**

- [S2] wake omitted on the late leg → **step 5/6** add `wake_waiting_parent` to the late leg (unconditional); **INV-672-2**, **SIL 3 S2** rewritten as closed-by-construction.
- [S2] `publish_task_death` gated → **step 6** now runs it **unconditionally** (idempotent ACTIVE→PENDING re-entry, `syscall_handlers_misc.cpp:108-109`, `scheduler_terminate.cpp:76`); the stale `!late_corpse` gate wording in AFFECTED FILES is corrected here.
- [S2] no retrieval artifacts → **## RETRIEVAL** filled with real `graphify` query/path outputs and `obsidian` searches, one disposition each.
- [S3] widening not scoped → **step 5** scopes the new branch to the **locked phase-2** gate only; phase-1 triage (`:110-115`) stays byte-identical (`pre_classify_task_ref` never returns `kDead`).
- [S3] QE-seam ambiguity → **step 5** states `note_stale_task_ref` **does not fire** on the late-corpse path (INFO latch only); QE test 1 asserts `stale_task_ref_count()` unchanged on the late path.

## AFFECTED FILES

- `src/kernel/task/scheduler_terminate.cpp` — `terminate_err` (:99-253): add the release-only **late-corpse** leg **inside the existing `SchedulerLockGuard` scope**, replacing only the locked re-classification block (:140-144); `publish_task_death` (:213) stays **unconditional** (no gate), it just receives the same call for both legs; scope A live-path body (:145-207), scope B (:218-251) and the void wrapper (:339-361) stay behaviourally untouched. Update the function doc to state the new third outcome.
- `src/kernel/task/scheduler_integrity.hpp` — declare `note_late_corpse_release(...)` + `late_corpse_release_count()` next to `note_stale_task_ref`/`stale_task_ref_count` (:113-117); amend the `TaskRefClass` / `task_ref_class_error` doc (:84-112) so `kDead` no longer reads as "funnel always refuses" and records the TERMINATED-vs-REAPED split.
- `src/kernel/task/scheduler_integrity.cpp` — add `g_late_corpse_release_count` to the existing anonymous namespace (:373-380) and implement the two helpers next to `note_stale_task_ref` (:414-426).
- `src/kernel/log/dmesg_catalog.hpp` — new `kDmesgBase_SCHED + 30` row (INFO) in `kDmesgCatalog_SCHED` (:329-358), `case 30: return LogSeverity::INFO;` in the `lookup_severity` SCHED arm (:518-537), both collision comments updated (:317-328, :513-517).
- `src/kernel/task/scheduler.hpp` — rewrite the `terminate()` / `terminate_err()` contracts (:816-837): third outcome (registered `TERMINATED` corpse → released + parent woken + death record re-entered, returns `SCHED_ERR_OK`) and the REAPED exclusion.
- `src/kernel/task/scheduler_errors.hpp` — comment only (:46-48): `SCHED_ERR_ZOMBIE` now means "registered but teardown-owned (REAPED)"; enum values/messages unchanged (no new code, no renumbering).
- `docs/specs/zombie-list.md` — §7.4 caller rule (:400-421) gains the late-corpse rule; §3.1 (`release_zombie`) gains the idempotency-backed late-release caller; §7 termination-paths table: `sys_exit` → "TERMINATED, released later by the funnel (release+wake+publish) or by the parent collect".
- `docs/specs/scheduler.md` — termination contract (~:240-250): third outcome + `terminate_err` totality table including the wake/publish re-entry guarantees.
- `docs/specs/microkernel-transition.md` — the `sys_exit` paragraph (~:980-1020): note that the self-exit corpse is released by the next `terminate_err` on that reference (or `reap_orphans`/parent collect in production) and that the death record + parent wake are re-entered harmlessly.

No test-tree file is edited by the dev lane.

## INVARIANTS & CONCURRENCY BOUNDARIES

- **INV-672-1 (verdict monotonicity, locked phase-2 only):** the late-corpse leg mutates only when the *authoritative* phase-2 verdict is `kDead` **and** `task.state == TaskState::TERMINATED`, i.e. magic valid, registry occupant identity holds (`find_task(id) == t`), block not pool-reclaimed. The widening exists **only** at `scheduler_terminate.cpp:140-144`; the phase-1 triage (`:110-115`) is byte-identical and can never take the branch (`pre_classify_task_ref` returns only `kUnusable`/`kReclaimed`/`kNoMagic`/`kLive`, `scheduler_integrity.cpp:187-195`). `kUnusable`/`kReclaimed`/`kNoMagic`/`kForeign` refusals stay byte-identical to #668; **`REAPED` stays refused** (`cleanup()` sets `REAPED` at `task.cpp:2973` before unregistering at ~`:3024`, so a REAPED-and-registered window is real and must not be touched).
- **INV-672-2 (first-writer ownership + idempotent re-entry):** the late leg performs **no** state/`exit_code`/admin-latch write, **no** `charge_exec`, **no** `thread_join_note_termination`, **no** `teardown_step(Terminate)`; death cause stays first-writer-wins via `note_death_cause`'s CAS (`:48-54`). It **does** call `wake_waiting_parent` and `publish_task_death` unconditionally, because both are idempotent re-entries: wake → `waiting_child_pid == 0` yields `NO_WAITER` and the `wait_collect_pending_` store is idempotent; publish → `DeathNotify::on_task_death` transitions ACTIVE→PENDING exactly once (`:74-77`), `note_death_cause` is CAS-first-writer, `release_on_death` is generation-guarded/idempotent (`:88-94`), matching the codebase's own contract `syscall_handlers_misc.cpp:108-109` ("the terminate_err leg below re-enters publish harmlessly"). No origin assumption is made about which funnel already published.
- **INV-672-3 (single release):** exactly one `release_zombie` call per corpse is effective — #614 membership guard under `zombie_lock_` (`scheduler_lifecycle.cpp:130-147`); re-release is a no-op, never a tail sever.
- **INV-672-4 (lock order unchanged):** the late-leg body runs inside the existing `SchedulerLockGuard guard(scheduler_lock_)`; `release_zombie` takes only `zombie_lock_` (global→leaf); `wake_waiting_parent` takes no global retake here (same call site shape as the live path `:180`). `publish_task_death` **must** run *after* the scope closes — it `ENSURE(scheduler_lock_depth_own() == 0)` (`:66`). No lock held across a reschedule.
- **INV-672-5 (drain safety for a current corpse):** scope B (:218-251) is unchanged and executes for the late leg too; a self-referenced TERMINATED current still gets a successor arm, and the drains spare `is_current_on_any_cpu`/pinned/`wait_collect_pending_` corpses.
- **INV-672-6 (no debug/release divergence):** the leg is unconditional; no `CONFIG_DEBUG` gating except the pre-existing `[H2-TERM6]` trace, which stays inside the live branch.
- **INV-672-7 (refusal-latch separation):** `note_stale_task_ref` (WARN + `SCHED+29` + `stale_task_ref_count`) fires **only** on genuine refusals; the late path latches `note_late_corpse_release` (INFO + `SCHED+30` + `late_corpse_release_count`) and never touches the refusal counter.
- **Cross-arch:** zero arch-conditional code, no asm, no syscall-table entry; the same TU compiles on x86_64/aarch64/riscv64.

## STEP-BY-STEP CHANGES

1. **Census before editing (read-only).** Record and keep working: `test_cap_pager.cpp:369`; `test_sched_helpers.hpp:161-190` (`terminate_and_drain`/`terminate_if_live` keep their `state != TERMINATED` pre-check — conservative, unchanged); `scheduler_lifecycle.cpp:1096-1099` (`cleanup_test_tasks`); `syscall_handlers_debug.cpp:143,279,342,678`; `syscall_handlers_misc.cpp:127`. Change none of them.
2. **`scheduler_integrity.hpp`:** after `stale_task_ref_count()` (:117) declare `void note_late_corpse_release(uint64_t id, const char *site) noexcept;` and `uint64_t late_corpse_release_count() noexcept;` — doc: legal teardown of a registered `TERMINATED` corpse, INFO latch only, never a WARN (not a fault); amend the `kDead` comment at :93 and the mapping note at :109-112.
3. **`scheduler_integrity.cpp`:** add `uint64_t g_late_corpse_release_count = 0;` to the anonymous namespace (:373-380); implement after `stale_task_ref_count()` (:426): `__atomic_fetch_add` + `log::dmesg_push_sev(ErrorSubsystem::SCHED, kDmesgBase_SCHED + 30, LogSeverity::INFO, "Sched: late corpse released", id)` + `(void)site;` (mirror `note_live_root_tag_mismatch` :391-401; **no `Logger::warn`** — the serial stream must stay clean for the QE/issue evidence).
4. **`dmesg_catalog.hpp`:** append the `+30` INFO row; add `case 30: return LogSeverity::INFO;` (otherwise the default yields ERROR); extend both collision comments. Grep for any other raw `kDmesgBase_SCHED + 30` push (LEARNINGS #62).
5. **`scheduler_terminate.cpp` — the leg (locked phase-2 ONLY).** Phase-1 triage `:110-115` is byte-identical (it can never yield `kDead`). Declare `bool late_corpse = false;` before the lock scope, then inside the held `SchedulerLockGuard`:
   - `const auto ref_verdict = sched_verify::classify_task_ref(&task);`
   - `late_corpse = (ref_verdict.cls == sched_verify::TaskRefClass::kDead) && (task.state == TaskState::TERMINATED);` (safe: `kDead` ⇒ `dereferenced == true`, magic + registry identity already proved under this lock; REAPED excluded by the state test)
   - `if (ref_verdict.cls != kLive && !late_corpse) [[unlikely]] { sched_verify::note_stale_task_ref(ref_verdict, "terminate_err/locked"); return sched_verify::task_ref_class_error(ref_verdict); }` (unchanged text/order)
   - `if (late_corpse) [[unlikely]] { sched_verify::note_late_corpse_release(ref_verdict.id, "terminate_err"); dequeue_ready(task); release_zombie(task); (void)Scheduler::wake_waiting_parent(task); if (task.id != 1) { if (auto *reaper = Scheduler::find_task(1)) reaper->notify.notify(1); } }`
   - `else { <existing :145-207 verbatim> }`
   Comments: **no `note_stale_task_ref` on the late path** (INV-672-7); release-before-wake order preserved (INV-593-2 — a woken parent must not find the corpse in `all_tasks_`); `dequeue_ready` is the `release_zombie` `ENSURE(!in_ready_queue_)` guard and is `try_unlink` miss-safe.
6. **`scheduler_terminate.cpp` — tail.** No publish gate: after the scope closes, `publish_task_death(task, cause);` runs for **both** legs (idempotent ACTIVE→PENDING re-entry; must stay outside the lock per its `ENSURE`). Scope B (:218-251) and `return errors::SCHED_ERR_OK;` (:252) unchanged — the late leg returns `SCHED_ERR_OK`. Void wrapper (:339-361) unchanged; it emits no refusal WARN for the late leg (this removes the `sched: terminate refused (err=8)` line the issue convicted).
7. **`scheduler_terminate.cpp` — comment only** at `terminate_err_from_trap` (:272-277): its caller contract still requires liveness (trap funnels prove it) and `release_zombie` is idempotent since #614. **`terminate_err_from_trap` is NOT widened in this cycle.**
8. **`scheduler.hpp` / `scheduler_errors.hpp`:** doc updates per AFFECTED FILES; no enum member added, no renumbering, no `SCHED+15..28` collision.
9. **Specs:** the three documentation edits listed in AFFECTED FILES; `zombie-list.md` §7.4 gains: *"a direct pointer to a TERMINATED, still-registered TCB is releasable by `terminate()`/`terminate_err()` (idempotent release-only leg, #672, which also re-enters the parent wake and the death publish); after a synchronous drain it is gone and must be re-derived."*
10. **Gates:** `clang-format` the touched `.cpp/.hpp`, `make check-style` → `Errors: 0`, then the 3-arch build/link.

## TEST STRATEGY

**New tests (QE lane, `testbed`; dev lane writes no test file).** Home `src/kernel/test/test_zombie_cleanup.cpp` (class `scheduler_zombie`, `register_zombie_cleanup_tests()` → `test_registry.cpp:411-414`). Teardown before asserts (cookbook rule 5), `test_isolate` snapshot/restore.

1. `terminate_late_corpse_releases` — fixture `create_forever_task`, capture `id`, `t->state = TaskState::TERMINATED;` (models `sys_exit`'s mark without `release_zombie`), record `late_corpse_release_count()` / `stale_task_ref_count()` bases. Asserts: `terminate_err(*t, 7) == SCHED_ERR_OK`; `late_corpse_release_count()` **+1**; `stale_task_ref_count()` **unchanged** (INV-672-7); `snapshot_zombies(buf, 4) == 1`; a second `terminate_err(*t, 7)` → `SCHED_ERR_STALE_REF` **and** `snapshot_zombies` still `1` (no double push); after `drain_zombie_list()` `!TaskControlBlock::is_valid(t)` and `ResourceTracker` delta `0`.
2. `terminate_reaped_corpse_refused` — live task, `t->state = TaskState::REAPED;`. Asserts: `terminate_err(*t, 0) == SCHED_ERR_ZOMBIE`; `late_corpse_release_count()` unchanged; `stale_task_ref_count()` **+1**; `snapshot_zombies == 0` (zero mutation). Then restore `state = READY` and `terminate_and_drain(*t)` so the fixture cannot leak.
3. `test_expected_counts.hpp`: `scheduler_zombie` row `6 → 8` (all three arch columns).

**Acceptance / regression (dev lane, one boot per class).** Primary `capability` x86_64 (208/1 → **209/0**), then `capability` on aarch64 and riscv64 (181/1 → **182/0**) — legal direct class runs on any arch (`tools/test-policy.tsv:52-53`); `capability` is not in `AARCH64_CLASSES`/`RISCV64_CLASSES` (`tools/meson/list_tests.py:29-43`), so these direct runs are the 3-arch evidence. Regressions x86_64 debug: `scheduler_zombie`, `core_task`, `core_sched`, `ipc` (death-notify + waitpid), `proc_elf`. Release leg: `--build release --class selftest` and `--build release --class capability`. Build/link parity same cycle: `tools/meson/build.sh --arch x86_64|aarch64|riscv64`. History rows append automatically; never hand-edit `TIME`. Genuine `FAIL` never retried; only zero-S-line stalls get one identical-binary retry. Station KVM x86_64 + TCG off-x86 with host/load recorded.

## SIL 3 / SAFETY RISKS

- **[S1] Mutation on a non-live verdict (UAF / double release).** — Gated on the authoritative verdict under `scheduler_lock_` (`kDead` ⇒ magic + registry identity) **and** `state == TERMINATED`; REAPED refused; other classes unreachable on this leg; release idempotent (#614); QE test 2 pins the fail-closed guard.
- **[S1] Double release severing the zombie tail.** — Single release under the global lock + membership guard; a concurrent second terminate reads `kForeign` (id unregistered) and mutates nothing; QE test 1 asserts `snapshot_zombies == 1` across the repeat.
- **[S1] Exit-status / death-cause corruption.** — No `exit_code`/admin-latch write on the late leg; `note_death_cause` stays first-writer-wins; publish re-entry is ACTIVE→PENDING exactly-once.
- **[S2] Late-waiter (parent-waitpid-after-scan) race — closed by construction (audit S2-a/b).** Unconditional `wake_waiting_parent` (no-waiter → `NO_WAITER`, harmless) + unconditional `publish_task_death` (exactly-once PENDING). No origin assumption, no `wait_collect_pending_` special-casing.
- **[S2] Current-corpse without an arm.** — Scope B untouched; drains spare current/pinned/wait-collect corpses.
- **[S2] Behaviour change beyond the reported test** (`cleanup_test_tasks` and every leftover-terminating test now release instead of silently skipping → teardown deltas can move downward). — Run the listed regression classes; investigate any delta change, never dismiss it (Rule B).
- **[S3] dmesg collision.** — `SCHED+30` is the next free slot; row + severity arm land together; grep for stray raw pushes.
- **[S3] Trap funnel still ENSURE-only** (`terminate_err_from_trap`) — out of scope, comment added, `release_zombie` re-entry already idempotent.
- **[S3] Stale comments** — kernel-side fixed in step 7; `test_sched_helpers.hpp:155-160` wording is a QE comment-only follow-up (dev lane must not edit test files).

## OPEN QUESTIONS

None blocking. (a) Late leg returns `SCHED_ERR_OK` (idempotent-terminate contract; keeps `terminate_and_drain`'s `OK || REMOTE_CURRENT` assert valid and silences the refusal WARN). (b) `terminate_err_from_trap` deliberately not widened.

## ROOT CAUSE (evidence)

`sys_exit` marks `TERMINATED`, publishes, and `switch_away_from_terminating` — never `release_zombie` (`syscall_handlers_misc.cpp:93-121`). The test's void `terminate` (`test_cap_pager.cpp:369`) reaches `terminate_err`, whose #668 locked phase-2 classification maps `TERMINATED` → `kDead` → `SCHED_ERR_ZOMBIE` with zero mutation. `drain_zombie_list` reaps nothing and `TaskControlBlock::cleanup()` — the only `PagerRegistry::drain_task` site, `task.cpp:3321` — never runs: `live_count()==1`, TCB + stacks + PML4 + CSpace un-freed (`Tasks +1`, `PMM +50`). No backstop covers it in-test (`reap_orphans` suppressed by `harness_owns_lifecycle()`; production reaps only dead-parent children, #221; `terminate_and_drain` skips `TERMINATED`). Pre-#668 the funnel released unconditionally → kernel funnel over-broad `kDead` refusal, not the test.

## OPTIONS

A (**recommended, adopted**): funnel release-only leg, returns `OK`, 0 syscall cost, no test edit, reverses as one commit.
B: new explicit API — forces a test edit (test sanctity) and leaves the leak as the default. Ruled out.
C: test-teardown only — masks a real leak; forbidden by the issue. Ruled out.
D: `drain_zombie_list` sweeps `TERMINATED` — duplicates `reap_orphans` ownership policy inside a no-global-lock function. Ruled out.
E: `sys_exit` self-release — rewrites waitpid/#221/#590/#593/#665 semantics. Ruled out (follow-up candidate only).

## CROSS-ARCH

Arch-neutral TUs; no `CONFIG_ARCH_*` branch, no asm, no trap-frame or syscall-table change → parity structural. Required same cycle: 3-arch build/link green **and** `--class capability` green on x86_64/aarch64/riscv64.

## RETRIEVAL (check-7 — real dispositions)

- `graphify query "terminate_err release_zombie sys_exit corpse lifecycle"` (BFS d2, 12 nodes: `terminate_err`, `release_zombie`, `sys_exit`, `plan-590`, `Lifecycle` + plan-590 sections) — **USED**: confirmed the release/wake neighbourhood this leg joins and supplied the #590 ("waitpid missed wake — fence pair + consumption precedence + owned corpse") precedent for the unconditional wake.
- `graphify path "sys_exit" "collect_zombie_child"` (5 hops via `Syscall/handle/syscall_task/waitpid`; ambiguous-source warning noted) — **USED**: confirmed the delivery gap between the `sys_exit` wake scan and `collect_zombie_child`'s zombie-list-only scan, i.e. the race the unconditional wake/publish closes.
- `graphify query "wake_waiting_parent wait_collect_pending_ lost wakeup"` (BFS d2, 17 nodes: `wake_waiting_parent`, `plan-586`, `report-642-plan-r2`) — **USED**: idempotent-wake precedent (plan-586 waitpid-reap-lost; report-642 REPLY_RECV post-BLOCKED lost wakeup) for re-entering the wake with no waiter.
- Earlier-session retrieval (inherited): `graphify query "scheduler terminate_err funnel classify_task_ref TERMINATED zombie release pager registration"` (458 nodes: `Scheduler`, `terminate`, `drain_zombie_list`, `pager_registry.cpp`, `ZombieList` spec) — **USED** for the funnel/drain/pager map; `graphify path "Scheduler" "pager registration"` → **no path** — **IGNORED-WHY**: unrelated community, no contract implied either way.
- Obsidian vault `jarvis`: `terminate unreleased corpse release_zombie sys_exit` and `pager registry drain task teardown` → **0 matches each** — **disposition**: no prior vault precautions exist for this subsystem; the in-repo specs (`zombie-list.md` §3.1/§7.4, `scheduler.md` §termination, `microkernel-transition.md` §sys_exit) are the written precautions and are cited in AFFECTED FILES/INVARIANTS.
- Auditor's own evidence reads in `report-2026-12-07T08-39-17Z-plan-672.md` (`scheduler_terminate.cpp` :45-361; `scheduler_integrity.{hpp,cpp}`; `scheduler_lifecycle.cpp` :87-150/:381-449/:752-824; `scheduler_queue.cpp` :558-576; `ready_queue_manager.cpp` :121-149; `syscall_handlers_misc.cpp` :89-213; `dmesg_catalog.hpp`; `scheduler.hpp` :816-854) — **USED** as supporting precedents for the `try_unlink` miss-safe dequeue, the wake/publish re-entry contract, and the `SCHED+30` free slot.
