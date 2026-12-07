# PLAN: #668 (supersedes plan-668 F12 routing) — make `Scheduler::terminate_err` a TOTAL entry: classify a caller-supplied TCB reference and refuse fail-closed instead of fail-stopping

**Issue:** #668 (S2, `sil3-relevant`, `kernel:scheduler`, milestone v0.6.1). **Lane:** dev (`main`), branch guard `git branch --show-current` must read `main`. **Tip at planning:** `5c708b572`. **Authorised scope change:** the operator WITHDREW the F12 test-side routing (a kernel panic is never a test-side class). This plan designs the **production** fix. No test-file edits (`src/kernel/test/**` is QE-owned); no implementation by this agent.

**Conviction carried in (E1/tempo evidence, not re-litigated here):** 2/6 LTO-KVM `core_sched` panics (after tests 110 and 115), TEMP return-address chain decoded, WARN demoted as incidental, nolto 0/8 and GDB-attached 0/14 (vehicle exhausted), TCG 0/7 + one related 116/117 assert-abort. Killer teardowns: `test_preemption.cpp:157 / :357 / :442` — `kernel::test::terminate_and_drain(*child)` then `Scheduler::terminate(*parent, 0)`. **The window is inside the helper:** `terminate_and_drain` ends with `drain_zombie_list()` (`test_sched_helpers.hpp:161-172`), which frees *every* zombie — including the woken prio-11 parent that dispatched on a KVM tick and self-terminated. The next statement passes the freed, 0xDD-poisoned TCB by reference into `terminate_err`, whose entry `ENSURE(validate_task_ptr(...))` (`scheduler_terminate.cpp:104`) fires.

**What is actually broken (the thesis of this plan).** There is **no production supplier to fix**: the parent is not a production task, the harness holds a raw `TaskControlBlock *` across a scheduling window, and the kernel publishes no lifetime guarantee for that pointer anywhere in code or spec — `docs/specs/zombie-list.md:393-400` (§7.4 "Direct pointer to terminated TCB") *asserts* the pointer stays safe, but only argues the idle/watchdog freers ("idle runs at prio 0", "watchdog only every 100 ticks"). It is silent about the synchronous-drain caller (§7.1), and `drain_zombie_list()` is exactly what the harness helper calls. The kernel-side defect is therefore a **non-total entry contract**: `terminate_err` accepts a reference it cannot validate as live and converts an unprovable caller-lifetime assumption into an unrecoverable kernel halt. The fix is at the funnel, not at a supplier.

## AFFECTED FILES
- `src/kernel/task/scheduler_terminate.cpp` — `terminate_err()` entry: replace the fail-stop `ENSURE` with a two-phase reference classification + typed fail-closed refusal; `terminate()` void wrapper: stop dereferencing `task.name`/`task.id` on the stale legs. Mutation body, lock scopes, ordering and `publish_task_death` remain byte-identical.
- `src/kernel/task/scheduler_integrity.hpp` / `.cpp` — new `sched_verify::TaskRefClass`, `TaskRefVerdict`, `pre_classify_task_ref()`, `classify_task_ref()`, `task_ref_class_error()`, `note_stale_task_ref()`, `stale_task_ref_count()` (QE seam). `validate_task_ptr()` stays unmodified and stays in use by the strict paths.
- `src/kernel/memory/mempool.hpp` / `.cpp` — new lock-free `MemPool::is_block_reclaimed(const void *)` (mirrors `is_block_pinned`); `find_owner_pool()` takes `const void *` so no `const_cast` is introduced (style rule `no_const_cast`).
- `src/kernel/task/scheduler_errors.hpp` — add `SCHED_ERR_STALE_REF = 29`; reuse the existing `SCHED_ERR_ZOMBIE = 8` for the "registered but already TERMINATED/REAPED" leg. Document why 15..28 stay unassigned (they are dmesg offsets, not error codes).
- `src/kernel/log/dmesg_catalog.hpp` — register `kDmesgBase_SCHED + 29` (WARN) in `kDmesgCatalog_SCHED` **and** add `case 29:` to `lookup_severity`'s SCHED arm (the two lists are hand-mirrored; a miss silently promotes the row to ERROR).
- `src/kernel/task/scheduler.hpp` — contract doc only on `terminate()` / `terminate_err()` (total entry; refusal classes; the precondition paragraph that says "task live" is replaced). No signature change, no member added.
- `docs/specs/zombie-list.md` — §7.4 corrected: replace the falsified "safe because idle/watchdog" argument with the enforced property (the funnel refuses a reclaimed/stale reference) and the residual (id+slot ABA). Documentation only.
- `audits/plan-668-fix.md` (this file), `audits/pending_patch.diff`, `audits/rejected_patch.diff`, `audits/report-<ts>-668-fix-plan.md`, `audits/report-<ts>-668-fix-code.md` — process artifacts.
- **NOT touched (deliberate):** `terminate_err_from_trap` (keeps its hard `ENSURE` — INV-668-4), `TaskControlBlock::try_claim_teardown`/`release_teardown_claim`, `release_zombie`, `drain_zombie_list`, `flush_zombies`, `cleanup_step[_try]`, `collect_zombie_child`, `reap_orphans`, `process_deferred_kills`, the tick tail, `src/lib/assert.hpp`, `src/kernel/test/**` (all of it), `prompts/*`.

## INVARIANTS & CONCURRENCY BOUNDARIES
- **INV-668-1 (no mutation on refusal).** Every refusal path returns **before** `charge_exec`, `dequeue_ready`, state writes, deadline removal, `release_zombie`, the reaper poke and `publish_task_death`. A refused call must leave `all_tasks_`, `id_table_`, `deadline_list_`, the ready/EDF queues, `zombie_head_/tail_/count_`, the deferred-kill slots and `ResourceTracker` accounting **bit-identical**. Audit point: every refusal `return` sits textually above the first mutation and above the first lock take.
- **INV-668-2 (no new lock edge in the lock graph).** The classification takes **no lock**: `is_block_reclaimed` is a lock-free `find_owner_pool` + bitmap read (the exact shape of `MemPool::is_block_pinned`, `mempool.cpp:385-395`); `find_task` is the documented lock-free id-table read (`kill_declined` `scheduler_lifecycle.cpp:1145`, `wait_collect_spared` `:178` are the precedents). Phase 2 runs entirely inside the **existing** `SchedulerLockGuard scheduler_lock_` scope. Global→leaf order is therefore untouched, `release_zombie`'s leaf take is untouched, and `flush_zombies`' lock-free free stays legal: no leaf→global edge is created, so there is no take-reordering and no new deadlock proof obligation.
- **INV-668-3 (two-phase classification; the TOCTOU is closed where it matters).** Phase 1 (triage, before `IrqGuard`) is advisory only. Phase 2 (authoritative) re-classifies **under `scheduler_lock_`**, immediately before the first mutation. Rationale: the phase-1→lock gap is a real window (a cross-CPU terminate/flush can complete inside it); the phase-2→mutation gap is not, because every scheduler-side releaser (drain/flush/reap/collect/deferred-kill) either runs under this lock or only touches blocks already unlinked from the tables. A task that still IS the `id_table_` occupant is not on the zombie list and cannot be flushed.
- **INV-668-4 (fail-stop preserved, and re-homed where the precondition is provable).** `terminate_err_from_trap`'s `ENSURE(validate_task_ptr(&task, ...))` (`:262`) stays byte-identical: its references are kernel-derived (`t == syscall_task()` at `proc_svc.cpp:623-645`; the four arch fault legs) and a stale reference there IS kernel-state corruption. `release_zombie` (`:88`), `publish_task_death` (`:60`), `defer_kill` (`scheduler_lifecycle.cpp:1150`), `id_table_insert/remove` keep their `ENSURE`s. Only the funnel whose references arrive from *outside* the scheduler state machine loses its halt — replaced by an equally detecting, non-fatal, more informative classify+refuse (Annex B).
- **INV-668-5 (no dereference on the strongest leg; bounded reads elsewhere).** The `kReclaimed` leg (the actual #668 shape) is decided **without touching the block** (pool bitmap). All other legs are reached only for blocks inside a pool class or a kernel heap arena; `magic` is at **offset 0** (`task.hpp:457`), which the MemPool free path overwrites with the free-list link (`mempool.cpp:222-223`) — so `magic != TCB_MAGIC` is what a reclaimed block reads **in release too**, independent of the `CONFIG_DEBUG` 0xDD fill (`mempool.cpp:218-220`). The read is a plain load from permanently-mapped memory (pool data is `phys + arch::HHDM_OFFSET`, `mempool.cpp:97`), never a pointer-chase, never a write. **The decision is debug/release identical; only the logged magic value differs.**
- **INV-668-6 (identity, not magic, is the liveness proof).** `kLive` requires `magic == TCB_MAGIC` **and** `find_task(task.id) == &task` **and** `state` neither TERMINATED nor REAPED. IDs are monotonic and never reused (`alloc_id`, `scheduler_id_table.cpp:72-94`), so "the registry occupant for its own id is this pointer" is the strongest identity a bare pointer can support — used correctly per `destroy()`'s precedent (`task.cpp:3522-3529`: magic 0/0xDD are legitimate entry states, no `ENSURE`).
- **INV-668-7 (reclaimed-block refusal is triage-grade, not accounting-grade).** `is_block_reclaimed` is read lock-free; a racing free/alloc can produce a stale verdict in a window where the same block is already being torn down by two parties. Both directions are safe: a false "reclaimed" refuses a terminate (caller keeps a live task — fail-closed, observable); a false "not reclaimed" is caught by phase 2. It is **never** used to decide a free.
- **INV-668-8 (bounded, allocation-free, no logging in the classifier).** O(9) pool walk + one `is_kernel_pointer` compare + up to `ID_TABLE_SIZE` (80) probes (`id_table_find` is already bounded, `scheduler_id_table.cpp:114-130`); no allocation, no lock, no `Logger` call, no serial emit (trap/ISR-safe by construction, same rule as `validate_trap_frame`). Observability lives in `note_stale_task_ref` (dmesg SPSC push + `Logger::warn`; precedent: the REMOTE_CURRENT refusal leg `scheduler_terminate.cpp:113-121`).
- **INV-668-9 (test sanctity).** No `src/kernel/test/**` path in `pending_patch.diff`; `test_expected_counts.hpp` unchanged; `core_sched` stays pinned at **135** for x86_64 debug (`test_expected_counts.hpp:310`). Harness-appended `*-testhistory.txt` rows are working-tree artifacts excluded from the patch.
- **INV-668-10 (cross-arch parity is executable, not aspirational).** The change is arch-neutral C++ (no asm, no arch header). `core_sched` is **x86_64-only** (`{135, 0, 0}`, `test_expected_counts.hpp:310`) — so it cannot be the parity vehicle. Parity is: build/link all three arches **plus** `scheduler_core` (43/43/43) and `scheduler_zombie` (6/6/6) on aarch64 and riscv64 TCG, and the x86_64 locus class `scheduler_preemption` (13, x86_64-only) on the KVM station.
- **INV-668-11 (evidence identity + positive-evidence rule).** Every gate run records tip, builddir, ISO sha256, serial-log sha256, the `[qemu] KVM active (/dev/kvm)` line, loadavg and exactly one history row. A rate alone is **not** proof of the fix: at the measured 2/6 (p≈0.33) a clean 8-run campaign still leaves ≈4% false-green probability (0.67^8). The gate therefore also requires **positive evidence that the new refusal leg executed** (latch counter / serial row / the deterministic QE test in TEST STRATEGY).
- **INV-668-12 (row discipline / count truth).** `qemu_test.py` owns the rows; a panic run records `PASSED: 0 FAILED: 0 … STATUS: PANIC`. `CONFIG_DEBUG_IPC_SCHED` must be verified **off** before the rate gate (`src/kernel/debug/ipc_sched_trace.hpp` commented out) so the trace engine is not a confound.

## STEP-BY-STEP CHANGES

1. **`src/kernel/memory/mempool.hpp`** — change `find_owner_pool()` to `static bool find_owner_pool(const void *block, size_t &pool_idx_out, size_t &offset_out, size_t &block_idx_out);` and declare, directly after `is_block_pinned`:
```cpp
    /// @brief Lock-free probe: true when @p ptr is a block BASE inside an
    ///        initialised pool class AND that block is currently on its
    ///        class's free list (i.e. reclaimed by the pool).  Mirrors
    ///        is_block_pinned()'s lock-free shape (no mempool_lock_, one
    ///        bitmap read).  TRIAGE ONLY - never an accounting authority,
    ///        never used to decide a free (INV-668-7).  Never dereferences
    ///        @p ptr.
    [[nodiscard]] static bool is_block_reclaimed(const void *ptr) noexcept;
```
2. **`src/kernel/memory/mempool.cpp`** — adapt `find_owner_pool`'s body to `const void *` (a `static_cast<const uint8_t *>` walk compared against `pools_[i].data`), behaviour unchanged (it is the shared helper for free/free_err/contains/pin/unpin/is_block_pinned). Then, after `is_block_pinned` (`:385-395`):
```cpp
bool MemPool::is_block_reclaimed(const void *block) noexcept {
    if (!block) return false;
    size_t i = 0, offset = 0, block_idx = 0;
    if (!find_owner_pool(block, i, offset, block_idx)) return false;
    const auto &pool = pools_[i];
    if (offset % pool.block_size != 0 || block_idx >= pool.block_count) return false;
    return pool.is_block_freed(block_idx);   // block-base aligned only
}
```
No lock is taken (parity with the lock-free `is_block_pinned`). The alignment guard is mandatory so an interior pointer cannot index a foreign block.
3. **`src/kernel/task/scheduler_integrity.hpp`** — add the classifier API immediately after `validate_task_ptr` (`:81`):
```cpp
/// @brief Classification of a caller-supplied TCB reference (issue #668).
///        The order is load-bearing and bounded: address range, pool-
///        reclaimed, magic, registry identity, state.
enum class TaskRefClass : uint8_t {
    kLive = 0,        ///< registry occupant, non-terminal - safe to terminate
    kUnusable = 1,    ///< null / non-kernel address (block never touched)
    kReclaimed = 2,   ///< block base sits on its pool free list (never touched)
    kNoMagic = 3,     ///< magic != TCB_MAGIC on an allocated block
    kForeign = 4,     ///< magic ok, but not the registry occupant for its own id
    kDead = 5,        ///< TERMINATED / REAPED while still registered
};
struct TaskRefVerdict { TaskRefClass cls; uint64_t id; uint64_t magic; bool dereferenced; };
/// @brief Phase-1 triage (no registry read, no lock, no logging).
///        kLive here means "plausible", never a liveness proof.
[[nodiscard]] TaskRefClass pre_classify_task_ref(const TaskControlBlock *t) noexcept;
/// @brief Phase-2 authoritative classification.  MUST be called with
///        scheduler_lock_ held; never locks, allocates or logs.
[[nodiscard]] TaskRefVerdict classify_task_ref(const TaskControlBlock *t) noexcept;
/// @brief Map a non-live class to the scheduler error the funnel returns
///        (kDead -> SCHED_ERR_ZOMBIE, everything else -> SCHED_ERR_STALE_REF).
[[nodiscard]] errors::SchedulerError task_ref_class_error(const TaskRefVerdict &v) noexcept;
/// @brief WARN + dmesg SCHED+29 + latch.  Prints NO field of a block that
///        was not dereferenced (id 0 on the kReclaimed / kUnusable legs).
void note_stale_task_ref(const TaskRefVerdict &v, const char *site) noexcept;
/// @brief Refusal latch count (QE seam: drives the deterministic test).
uint64_t stale_task_ref_count() noexcept;
```
4. **`src/kernel/task/scheduler_integrity.cpp`** — implement in this exact order, with the TU-local latch beside the existing `g_live_root_tag_mismatch_count` (`:346-349`) and following its documented rationale:
```cpp
TaskRefClass pre_classify_task_ref(const TaskControlBlock *t) noexcept {
    if (t == nullptr || !TaskControlBlock::is_kernel_pointer(t))
        return TaskRefClass::kUnusable;
    if (MemPool::is_block_reclaimed(t)) return TaskRefClass::kReclaimed;  // no deref
    if (t->magic != TaskControlBlock::TCB_MAGIC) return TaskRefClass::kNoMagic;
    return TaskRefClass::kLive;                                          // plausible
}
TaskRefVerdict classify_task_ref(const TaskControlBlock *t) noexcept {
    TaskRefVerdict v{pre_classify_task_ref(t), 0, 0, false};
    if (v.cls != TaskRefClass::kLive) return v;
    v.dereferenced = true;
    v.magic = t->magic;
    v.id = t->id;
    if (Scheduler::find_task(v.id) != t) { v.cls = TaskRefClass::kForeign; return v; }
    if (t->state == TaskState::TERMINATED || t->state == TaskState::REAPED)
        v.cls = TaskRefClass::kDead;
    return v;
}
```
`note_stale_task_ref`: beat the latch (`__atomic_fetch_add`), `Logger::warn("sched: %s refused (stale ref cls=%u id=%lu)", site, (unsigned)v.cls, v.id)`, and `log::dmesg_push_sev(SCHED, kDmesgBase_SCHED + 29, LogSeverity::WARN, "Sched: terminate refused (stale task ref)", v.id)` — a literal label, never `task.name`.
5. **`src/kernel/task/scheduler_errors.hpp`** — append to the X-macro: `X(STALE_REF, 29, "Stale task reference (block reclaimed by the pool)")`, with a comment that codes 15..28 are dmesg offsets for gate records (`kDmesgCatalog_SCHED`) and must stay unassigned as error codes; 29 is the next free SCHED dmesg slot and carries this code 1:1.
6. **`src/kernel/log/dmesg_catalog.hpp`** — append `{ErrorSubsystem::SCHED, kDmesgBase_SCHED + 29, LogSeverity::WARN, "Sched: terminate refused (stale task ref)"}` to `kDmesgCatalog_SCHED` **and** `case 29:` to the SCHED arm of `lookup_severity` (`:516-534`). Both edits in one step — a missing severity arm defaults the row to ERROR.
7. **`src/kernel/task/scheduler_terminate.cpp` (`terminate_err`) — exact shape.** Replace the single line `ENSURE(validate_task_ptr(&task, "terminate_err"));` (`:104`) with the phase-1 gate, and insert the phase-2 gate as the **first** statement inside the existing `SchedulerLockGuard` scope (`:124-125`), before `charge_exec`:
```cpp
    // Issue #668: the entry is TOTAL for caller-supplied references.  The
    // old ENSURE assumed "a freed TCB reaching this funnel is impossible by
    // design"; that is false for any caller holding a raw TCB pointer across
    // a scheduling window (docs/specs/zombie-list.md 7.4 asserted otherwise
    // and #668 falsified it).  A reclaimed/foreign reference is not
    // corruption of scheduler state - refuse, mutate nothing.
    const sched_verify::TaskRefVerdict pre{
        sched_verify::pre_classify_task_ref(&task), 0, 0, false};
    if (pre.cls != sched_verify::TaskRefClass::kLive) {
        sched_verify::note_stale_task_ref(pre, "terminate_err");
        return sched_verify::task_ref_class_error(pre);
    }
    arch::IrqGuard irq_guard{};
    ... (is_current_on_any_cpu refusal leg unchanged) ...
    ENSURE(scheduler_lock_depth_own() == 0);
    {
        SchedulerLockGuard guard(scheduler_lock_);
        // Issue #668 phase 2: authoritative re-classification under the
        // global lock - closes the triage->mutate window (a cross-CPU
        // terminate+flush can complete between phase 1 and this take).
        const auto v = sched_verify::classify_task_ref(&task);
        if (v.cls != sched_verify::TaskRefClass::kLive) [[unlikely]] {
            sched_verify::note_stale_task_ref(v, "terminate_err/locked");
            return sched_verify::task_ref_class_error(v);   // zero mutation
        }
        charge_exec(task);
        ... body from here to the end of scope A byte-identical ...
    }
    ... scopes B, publish, return unchanged ...
```
The REMOTE_CURRENT leg keeps its position and its `task.id`/`task.name` payload: it is reachable only for a live target (a reclaimed block is refused before it).
8. **`src/kernel/task/scheduler_terminate.cpp` (`terminate`) — wrapper payload fix.** The wrapper currently pushes `task.name`/`task.id` into dmesg on **every** refusal (`:327-336`), a UAF read on the stale legs. Change to: keep the REMOTE_CURRENT row exactly as-is (target provably live); for `SCHED_ERR_STALE_REF` / `SCHED_ERR_ZOMBIE` emit **no** second row — `note_stale_task_ref` already latched WARN + SCHED+29 with a safe payload. Keep `Logger::warn("sched: terminate refused (err=%u)")` for all refusals (code only).
9. **`src/kernel/task/scheduler.hpp`** — documentation only on `terminate` (`:816-820`) and `terminate_err` (`:821-828`): both entries are **total** w.r.t. caller-supplied references; list the three refusal outcomes (`SCHED_ERR_REMOTE_CURRENT`, `SCHED_ERR_ZOMBIE`, `SCHED_ERR_STALE_REF`); state the zero-mutation guarantee and that callers treat a refusal as fail-closed (task still alive / already dead — no leak, no double release). Delete the sentence requiring callers to hold a live task.
10. **`docs/specs/zombie-list.md` §7.4** — replace the falsified "safe because idle/watchdog" bullets with (a) the enforced property (the funnel refuses a reclaimed/foreign reference; deterministic driver `stale_task_ref_count()`), (b) the residual (id+slot ABA after `reboot_from_table()` id reset — same documented-residual class as `wait_collect_spared`, `scheduler_lifecycle.cpp:179-185`), (c) the new caller rule: a direct pointer to a **terminated** TCB is safe only while unreleased; after any synchronous drain it must be re-derived (`find_task(id)`).
11. **Build + static gates.** `tools/meson/build.sh` for `x86_64`, `--arch aarch64`, `--arch riscv64`; `make check-style` → **Errors 0**; `--build release` x86_64 (no debug-only residue — the classifier has no `CONFIG_DEBUG` branch by construction). Then `git diff main -- <files> > audits/pending_patch.diff` and hand the **path** to the SIL 3 auditor (production paths ⇒ mandatory code audit).
12. **Comment + close-out.** Post on #668: the F12 withdrawal, this plan path, the Annex A branch analysis with reject reasons, the audit report path + `DECISION`, the rate table **plus** the refusal-latch evidence, and a QE handoff comment for the deterministic regression test. Cross-link #659 in one line (#659 is a late-class budget FAIL; #668 was a caller-held-reference class — separate root causes).

## TEST STRATEGY
- **New tests: none from the dev lane** (QE owns `src/kernel/test/**`). Hand off, stub-first, one deterministic red→green test — the **primary** verification, stronger than any rate gate:
  - `sched_terminate_refuses_reclaimed_ref` (class `scheduler_core` or `scheduler_zombie`, all arches): `t = create(empty,10,10)`; `add_task(*t)`; `terminate(*t,0)`; `drain_zombie_list()` (t is now reclaimed); then `JARVIS_ASSERT(Scheduler::terminate_err(*t, 0) == errors::SCHED_ERR_STALE_REF)`, `JARVIS_ASSERT(sched_verify::stale_task_ref_count() >= 1)`, and a zombie-count / `ResourceTracker` assertion that the refusal created no zombie. Pre-fix this is the #668 PANIC; post-fix a refusal with zero mutation.
  - `sched_terminate_refuses_dead_ref` (same class): `terminate_err` on a registered-but-TERMINATED task (before any drain) returns `SCHED_ERR_ZOMBIE` and does **not** re-append the corpse (`zombie_count_` unchanged across the call) — pins the second behaviour change (OPEN QUESTION Q2).
  - `sched_terminate_live_ref_still_succeeds` (regression guard): `terminate_err` on a live READY task returns `SCHED_ERR_OK` and the corpse is listed exactly once (protects against over-eager refusal).
- **Existing classes to run (one at a time, in order, 0 failures before moving on):**
  - `scheduler_preemption` (x86_64) **×20 KVM** — the locus class: 13 tests, contains all three convicted teardowns (`test_preemption.cpp:156-158 / :356-358 / :401-443`); 3 exposures per run at ~1 s, so it dominates `core_sched` on sensitivity per minute.
  - `core_sched` (x86_64 debug) **×8 KVM** — the aggregate rate gate the issue reports on; expect 135/0.
  - `scheduler_zombie` ×2, `scheduler_core` ×2, `core_task` ×1, `core_sync` ×1 — lifecycle/funnel neighbours (zombie list, release/reap, task lifecycle, the green control the issue itself cites).
  - `testrunner` ×1 — the harness teardown/admission paths exercise `terminate_err` heavily.
  - **Cross-arch (INV-668-10):** `scheduler_core` and `scheduler_zombie` ×1 each on **aarch64** and **riscv64** (TCG, debug) — both are 3-arch pinned classes; `core_sched` cannot be the vehicle (x86_64-only count).
  - Release: `--build release` x86_64 must build/link; run the release leg only if `tools/test-policy.tsv` includes the class, else record build-only evidence and say so.
- **Per-class timeouts:** `core_sched` last main-tree row ≈17.8 s ⇒ 45 s station cap; heavy group cap 250 s (`tools/test-policy.tsv:37`); `scheduler_core` from its rows (4.6-7.4 s) ×1.5; `scheduler_preemption` cap 60 s.
- **Gate rule (pre-registered; do not re-tune after seeing data):** PASS = (a) 0 panics in `scheduler_preemption` ×20 **and** `core_sched` ×8 on station KVM with the `[qemu] KVM active` line on every leg; **and** (b) positive refusal evidence (≥1 `SCHED+29` row / latch > 0 in the campaign, or the QE test above green); **and** (c) all neighbour classes 0 failures with `ResourceTracker` delta 0; **and** (d) 3-arch build/link + aarch64/riscv64 `scheduler_core`/`scheduler_zombie` green. A clean rate **alone** is explicitly insufficient (INV-668-11).
- **Negative controls:** (i) re-run the campaign with the two gate blocks temporarily removed (local revert, nothing committed) — must reproduce ≥1 panic at roughly the E1 rate, proving the gate and not the toolchain removed the panic; record ISO sha256 for both binaries and the exact command line. (ii) Confirm `CONFIG_DEBUG_IPC_SCHED` is off for every gate leg (INV-668-12).

## SIL 3 / SAFETY RISKS
- [S1] **Trading a fail-stop for silent tolerance.** The change removes the halt from the one funnel that produced it. — Mitigation: refusal is not tolerance — it mutates nothing, latches WARN + dmesg + counter, and the halt remains on every kernel-derived path (`terminate_err_from_trap`, `release_zombie`, `publish_task_death`, `defer_kill`, id-table admission). Annex B is the argument the auditor must accept or reject; the code audit must verify byte-identity of those five sites.
- [S1] **Over-refusal breaking a legitimate terminate** (caller believes a live task is dead ⇒ hang/leak). — Mitigation: `kLive` requires registry identity; each refusal class is paired with a deterministic test plus the neighbour sweep; refusal never frees, so the worst case is a kill that did not happen (observable, recoverable) instead of a double release.
- [S1] **A UAF read inside the classifier itself.** — Mitigation: the reclaimed leg never dereferences (pool bitmap, INV-668-5); all other reads are offset-0 loads from permanently-mapped pool/HHDM memory, no pointer chase, no writes — the same pattern `destroy()`, `is_valid()` and the flush magic-guards already rely on.
- [S1] **Double release avoided only by luck.** The old semantics let `terminate()` on a TERMINATED task re-append the corpse (documented hazard, `test_sched_helpers.hpp:155-160`). — Mitigation: the `kDead` → `SCHED_ERR_ZOMBIE` refusal removes that hazard; the regression test pins it; every production caller was swept for reliance on the old re-append (STEP 7-8, OPEN QUESTION Q2).
- [S2] **Lock-order regression.** — Mitigation: zero new lock edges (INV-668-2); the classifier is lock-free, phase 2 runs inside the pre-existing scope, `flush_zombies`/`release_zombie` untouched, so no leaf→global edge and no new deadlock obligation. The auditor greps the diff for any added `SchedulerLockGuard` / `SpinLockGuard` / `IrqSpinLockGuard` line: it must find none.
- [S2] **dmesg catalogue drift** (row registered, severity arm missing; or a code colliding with an existing SCHED offset). — Mitigation: STEP 5-6 assign 29 exactly once and mirror the severity arm; the audit greps `kDmesgBase_SCHED + 29` and `SCHED_ERR_STALE_REF` for a single definition each.
- [S2] **False-green rate gate** (p≈0.33 ⇒ 8 clean runs ≈ 4% false green). — Mitigation: INV-668-11 requires positive refusal evidence plus the deterministic QE test.
- [S2] **Scope creep into the free paths** (the tempting addition is a claim in `flush_zombies`, the only freer that skips `try_claim_teardown`). — Mitigation: declared out of scope with a proof it is unnecessary (flush pops-and-unlinks under the leaf, so no rival can reach the block); recorded as [S3] hardening below.
- [S3] `flush_zombies` is the one free path that does not consult the #409 claim (`scheduler_lifecycle.cpp:265-268`) — safe today by pop-unlink ordering; a future third freer would break the argument. Not this cycle's diff.
- [S3] `terminate_err` still releases `scheduler_lock_` before `publish_task_death` (`:189-194`), so a cross-CPU flush could reclaim the corpse between them. Pre-existing, orthogonal to #668, unobserved in every campaign so far — logged for a future cycle, **not** changed here.
- [S3] `is_block_reclaimed` is lock-free by design (INV-668-7); if a later change recycles a block without setting the pool bitmap, the pre-gate degrades to the magic test — still correct, one read more.

## OPEN QUESTIONS
- **Q1 (blocks Phase 2):** does the operator/auditor accept the **contract change** itself — `terminate_err` becoming total — as the sanctioned production fix, i.e. is Annex B (INV-1-prime) approved in principle before any code is written? plan-668's INV-1 forbade exactly this shape; the operator's correction re-opened it, but the audit bar must be set before implementation.
- **Q2 (blocks STEP 7's `kDead` leg):** should `terminate()` on a *registered but already TERMINATED* task refuse (`SCHED_ERR_ZOMBIE`, recommended — removes the documented re-append hazard) or keep the historical re-append? Refusal is strictly safer but is a visible semantic change; if any production caller relies on re-append it must be named and converted in the same patch.
- **Q3 (blocks diff scope):** should `terminate_err_from_trap` also become total in this cycle (uniformity), or keep its hard `ENSURE` (recommended: it is the fail-stop's remaining home and its references are kernel-derived)? Answering "both" grows the diff and removes the last funnel halt.
- **Q4 (blocks the QE handoff):** does QE accept the three deterministic tests in TEST STRATEGY as this cycle's `scheduler_core` / `scheduler_zombie` additions (and does the count table then move 43→46 / 6→9 on all three arches)?
- **Q5 (blocks the gate):** is the station free for one campaign (`scheduler_preemption` ×20 + `core_sched` ×8 + the negative control + neighbours ≈ 45-70 min), or does the dev lane hand the whole measurement to QE again?

---

# ANNEX A — BRANCH ANALYSIS (choose exactly one; reject reasons are part of the deliverable)

**B1 — CHOSEN — total funnel: two-phase reference classification + typed fail-closed refusal at `terminate_err` entry** (STEP 1-9).
Why it is the only branch that covers the *actual* failure: the free completes **before** the funnel is entered, inside the caller's own window (`terminate_and_drain`'s trailing `drain_zombie_list()`), so no funnel-internal protocol can retroactively protect anything. What the kernel *can* guarantee is that a reference it cannot prove live is never acted upon. Cost: two extra bounded reads per terminate, no lock, no allocation, no TCB layout change.

**B2 — REJECTED — extend the #409 `try_claim_teardown` protocol to `terminate()` / `terminate_err()` entry (claim-before-touch, fail-closed backoff when rival-owned, no leaked claims).** Evaluated in full because the brief names it as a candidate:
- **R1 (decisive, causal):** the claim serialises *concurrent* teardown. In #668 the winning teardown (self-terminate -> `release_zombie` -> drain-pop under the leaf -> `try_claim_teardown` -> `cleanup()` -> `MemPool::free`) is **already complete** when `terminate` is called. Claim-at-entry inspects a bool inside a block that has already been freed — it reads the very memory the ENSURE is complaining about.
- **R2 (semantic collision):** `teardown_claimed_` means "the holder will run the tail to completion **and free**" (`task.cpp:3490-3513`). `terminate_err` does **not** free — it `release_zombie`s into the list. A claim held across `terminate_err` makes every later drain/flush/collect see `claimed` and decline (`kill_declined` `:1142`, `collect_zombie_child:417-433`, `cleanup_step:503-506`), i.e. it leaks the corpse and can suppress a legitimate deferred kill. "No leaked claims" is not a detail of this branch — it is its default outcome.
- **R3 (no room for a second flag):** a distinct mutual-exclusion bit needs a new TCB byte; the x86_64 TCB has **zero spare bytes** and is `static_assert`ed against the 8192 pool class (`task.hpp` F21 — the same constraint `release_zombie:125-129` and `wait_collect_spared:179-185` cite for declining to add a generation field). Over-emitting the pool class is a memory-budget change, not a teardown fix.
- **R4 (cannot be extended to the freer that matters):** `flush_zombies` — the freer in #668's path — deliberately does not consult the claim at all (`scheduler_lifecycle.cpp:265-268`, pop-unlink ordering). Adding the take there means acquiring and releasing a claim inside the leaf scope and then freeing outside it, i.e. exactly the take-reordering the brief flags as needing deadlock analysis — for a branch that already fails on R1.
- **R5 (wrong question):** the panic is a *liveness-identity* question ("is this pointer still an occupancy?"), not an *ownership* question ("who runs the tail?"). #409 answers the latter; #668 needs the former.
- Verdict: **rejected — cannot fix the defect, and its natural extension introduces a leak class.** The #409 protocol stays exactly as it is (INV-668-4).

**B3 — REJECTED — tolerate `magic != TCB_MAGIC` only** (early-out on magic, no registry identity, no state filter). Rejected: it fixes the observed symptom but not the class — a **recycled** block reads a valid `TCB_MAGIC` and would be terminated as if it were the caller's task (wrong-task kill, the exact corruption the fail-stop existed to prevent); it also leaves the documented "re-append a TERMINATED corpse" hazard untouched. B1 is this branch plus the identity/state legs, for two extra compare-and-probe reads.

**B4 — REJECTED — defer or avoid the free instead of hardening the funnel** (quarantine freed TCBs for N ticks; skip `flush_zombies` while the harness owns lifecycle; recycle only after a grace period). Rejected with a proof, not a preference: the statement after the helper *is* a drain (`terminate_and_drain` ends in `drain_zombie_list()`), so suppressing the tick-tail flush merely moves the free one line earlier inside the same window; a quarantine delays poison but the funnel still receives a pointer that is no longer an occupancy (and the ENSURE would fire on the eventual poisoned read). It also adds unbounded retention to a bounded-resource system and perturbs the `zombie_count_` / `CONFIG_ZOMBIE_STARVATION_LIMIT` accounting that green classes assert on.

**B5 — REJECTED — refcount / handle table for TCB references** (every holder takes a ref; a referenced block cannot be freed). Correct in the abstract, rejected for this cycle: TCB size is fixed with zero spare bytes (R3), a hot-path atomic on every dispatch/queue operation violates the documented WCET envelope, and every caller site — including QE-owned test files this lane may not edit — would change. Recorded as the design-level alternative if a future cycle introduces a general handle API.

**B6 — REJECTED — suppress the woken parent's early dispatch** (keep the prio-11 parent from running before the harness, by policy or by bounding the wake). Rejected: it breaks the very property the killers test (the woken parent must run; `needs_switch()` and the switch-away arm are the subject), and it generalises to "no task may die between two harness statements", which is not enforceable. The window would simply move to the next raw-pointer consumer.

**B7 — WITHDRAWN by the operator — test-side guard** (`terminate_if_live` / `is_valid` at the three teardowns). A kernel panic is never a test-side class: the funnel's precondition is the kernel's to enforce. Retained only as advisory cleanup for QE (the §7.4 caller rule in STEP 10).

**B8 — REJECTED — leave the ENSURE and fix nothing** ("the harness is wrong"). Rejected: it leaves a production kernel that halts on a legally reachable lifecycle. A fail-stop that fires on a legal sequence is not a safety feature; it is an availability defect that also destroys the diagnostics, because the class never runs.

---

# ANNEX B — CONTRACT-CHANGE JUSTIFICATION (INV-1 -> INV-1-prime; what the auditor must adjudicate)

**Old INV-1 (plan-668):** `ENSURE(validate_task_ptr(&task, "terminate_err"))` is correct and must stay byte-identical, because "a freed/recycled TCB reaching a termination funnel is impossible by design" (CODING_STYLE 5.1). That premise is an **impossibility proof**, and #668 is its counterexample.

**INV-1-prime (proposed): fail-stop is required exactly where the kernel can *prove* the precondition, and is not permitted where it cannot.**
1. **Provable ⇒ halt stays.** References derived from kernel state (`current_task()`, the trapped-frame owner, an `id_table_` resolution taken under the lock, an admission path) keep their `ENSURE`s: `terminate_err_from_trap:262`, `release_zombie:88`, `publish_task_death:60`, `defer_kill:1150`, `id_table_insert/remove`. A stale reference there *is* protected-state inconsistency, so 5.1 fail-stop applies unchanged.
2. **Unprovable ⇒ detect and refuse.** A raw `TaskControlBlock *` supplied by a caller is not protected state: no scheduler table names it, the kernel holds no reference to it, and the kernel publishes no lifetime guarantee (`docs/specs/zombie-list.md` 7.4 asserted one; it is being corrected). Halting here expresses a *caller's* lifetime bug as an unrecoverable kernel halt, on a legal lifecycle, in the class under test.
3. **Refusal is not tolerance.** The property SIL 3 cares about is preserved: after the old `ENSURE` fired the system could not continue safely; after a refusal the state is *provably unchanged* (INV-668-1) and execution continues safely. Detector quality is not reduced — the same condition is caught with strictly more information (class + registry identity + latch count + dmesg row) and with **identical policy in both builds** (INV-668-5), so there is no `#ifdef` failure-policy divergence (CODING_STYLE 6).
4. **What we lose, stated plainly:** an undetected *kernel-internal* supplier of a stale reference would no longer halt a debug run. Mitigations: `stale_task_ref_count()` is a QE seam that green lifecycle classes assert as 0 — the pattern already used for `live_root_tag_mismatch_count()` (`scheduler_integrity.cpp:360-374`) — plus the WARN row, plus `destroy()`'s long-standing precedent that magic 0/0xDD are legitimate entry states rather than panics.
5. **The precedent that settles it:** `TaskControlBlock::destroy()` (`task.cpp:3522-3609`) already receives possibly-freed TCBs by design and triages them ("states 0/0xDD are legitimate entries") precisely because its `delete`-path callers cannot prove liveness. `terminate` is the same class of entry point and was simply never converted. This change makes the two funnels consistent instead of inventing a new posture.

---

# ANNEX C — RETRIEVAL DISPOSITIONS (audit check 7)

| Query | Result | Disposition |
|---|---|---|
| graphify `query_graph("scheduler terminate zombie flush_zombie teardown lifecycle TCB free path")` | 418-node BFS: `terminate`/`terminate_err` (`scheduler.hpp:819/826`), `release_zombie` (:1272), `flush_zombies` (:1313), `drain_zombie_list` (:1317), collect-family, `docs/specs/zombie-list.md` community | **USED** — produced the freer census the branch analysis depends on (four pop-and-claim freers vs `flush_zombies`). |
| graphify `query_graph("terminate_err ENSURE poisoned TCB fail-stop try_claim_teardown")` | `TaskControlBlock::try_claim_teardown` (`task.cpp:3480`→`:3500`) + `plan-607` INV-PUB-IRQ precedent nodes | **USED** — located the #409 protocol for the B2 evaluation and the plan-607 invariant style reused for INV-668-2/3. |
| graphify `shortest_path("Scheduler::terminate_err" → "MemPool::free")` | 4 hops via `find_task` / snapshot / `capture_pool_data` (graph edges are sparse here) | **PARTIALLY USED** — confirms no ledger edge between funnel and pool; the real chain (`terminate_err` -> `release_zombie` -> drain-pop -> `cleanup`+`MemPool::free`) was established by direct reads. |
| obsidian `search_vault("zombie")` (narrower queries returned 0) | `audits/deep-analysis-h2-ssdeadline-v0.3.9.md:45-72` (terminate -> release_zombie chain, zombie-list semantics) | **USED for the chain shape**, IGNORED as a verdict (pre-H2-closure document). |
| obsidian `search_vault("terminate_err ...")`, `("zombie list deferred cleanup")`, `("terminate refused stale reference")` | 0 matches each | **IGNORED as insufficient** — replaced by in-repo `docs/specs/zombie-list.md` 7.1-7.5, which is the authoritative source and is cited throughout. plan-668's vault hits (`design-review-564/590/593`) could not be re-resolved this session; their funnel contract was re-verified directly in code instead. |
| `grep` census of `Scheduler::terminate` / `terminate_err` / `terminate_err_from_trap` call sites | ~120 hits; production set = `kernel.cpp:1577/2368/2407/2468/2485/2499`, `syscall_handlers_misc.cpp:127`, `syscall_handlers_thread.cpp:178`, `syscall_handlers_debug.cpp:143/279/342/678`, `irq_thread.cpp:171/256`, `task.cpp:213`, `daemon_mgr.cpp:709`, `proc_svc.cpp:638` (trap leg) | **USED** — every production caller either already handles a non-OK return (`kernel.cpp:2373`, `daemon_mgr.cpp:709`) or passes a `current_task()`-derived reference; none relies on the re-append semantics (Q2 still asks for sign-off). |

---

# ANNEX D — RE-AUDIT DELTAS vs `plan-668` and `report-20261206-145144-668-plan-r1`

| # | Prior position | This cycle |
|---|---|---|
| D1 | plan-668 decision tree `F1 AND F12 ⇒ B4-tests`: STOP + QE handoff, zero production diff; the r1 deviation audit APPROVED that exit. | **WITHDRAWN by operator correction.** A kernel panic is never test-side, so F12 is removed from the tree and replaced by this production branch. The r1 approval of the F12 exit is superseded, not contradicted (its [S2] finding stands as history). |
| D2 | plan-668 INV-1: the `terminate_err` ENSURE and `scheduler_integrity.cpp:158-184` must be **byte-identical** in the patch; any weakening is an audit blocker (audit report 20261206-132236 checks 3 and 9 verify that). | **DELIBERATELY SUPERSEDED.** The ENSURE at `:104` changes; `validate_task_ptr` stays unmodified but is no longer called from `terminate_err`. The auditor adjudicates Annex B (INV-1-prime) instead of byte-identity, and verifies byte-identity of the five sites that keep the halt (INV-668-4). |
| D3 | r1 [S2]: H1→F12 conviction without the F2 backtrace is admissible only because the exit is zero-diff; "conviction without F2 is REJECTED for any production branch". | **The F2 gate does not apply to this branch — and this is the key re-audit argument:** no production supplier is convicted or modified. B1 makes the funnel total w.r.t. *every* stale-reference supplier, so its correctness does not depend on which caller (or which future caller) presents the reference. What the branch *does* require is different evidence: a red→green deterministic test plus the refusal latch (TEST STRATEGY). |
| D4 | INV-2 (Phase A zero production diff) and INV-3 (no breakpoint perturbation) governed the cycle. | **Not applicable** — this is a production cycle; INV-2/INV-3 are replaced by INV-668-9 (test sanctity) and INV-668-11 (evidence identity + positive-evidence rule). |
| D5 | INV-11 count truth: the dev-tree `core_sched` count is 135, not 137/139. | **Unchanged and re-verified in-tree** (`test_expected_counts.hpp:310`). If QE lands Q4's tests, the pin moves 135→138 on x86_64 in the **QE** lane, not here. |
| D6 | plan-668 step 11 used `core_sched` on aarch64/riscv64 as the parity vehicle. | **CORRECTED** — `core_sched` is x86_64-only (`{135,0,0}`), so it cannot be the vehicle; parity runs `scheduler_core` (43/43/43) and `scheduler_zombie` (6/6/6). Same conclusion (arch-neutral C++), executable evidence. |
| D7 | r1 [S3]: the WARN demotion to incidental is sound. | **Carried forward unchanged** — the WARN is not touched, claimed or re-investigated. |
| D8 | r1 [S3]: test-side wait-loop hardening (`wait_for_termination_safe`, `wait_point_reached`) is advisory and QE-owned. | **Carried forward unchanged** — this plan edits no test file; STEP 10 states the caller rule in the spec instead. |
| D9 | plan-668 left `docs/specs/zombie-list.md` untouched. | **NEW** — 7.4's safety argument is falsified by #668 and is corrected in the same patch (documenting an enforced property, not a behaviour change). |

---

# ANNEX E — exact sites touched, and the byte-identity list the code audit checks

**Touched:** `scheduler_terminate.cpp:104` (ENSURE → phase-1 gate), `:124-126` (phase-2 gate as the first statement in the lock scope), `:327-336` (wrapper dmesg payload); `scheduler_integrity.hpp` (new API after `:81`), `scheduler_integrity.cpp` (new implementation beside `:158-184`, latch beside `:346-374`); `mempool.hpp:252` / `mempool.cpp:385-395` (new probe) and `find_owner_pool` constness (`mempool.hpp:288`, `mempool.cpp:229`); `scheduler_errors.hpp:44`; `dmesg_catalog.hpp:355` and `:529`; `scheduler.hpp:816-828`; `docs/specs/zombie-list.md:393-400`.

**Proven-safe / untouched (byte-identity list):** `scheduler_terminate.cpp:60` (`publish_task_death` ENSURE), `:113-121` (REMOTE_CURRENT leg), `:143-194` (mutation + `release_zombie` + reaper poke ordering), `:207-232` (scope-B successor arm), `:262` (`terminate_err_from_trap` ENSURE); `scheduler_lifecycle.cpp:87-150` (`release_zombie`), `:190-270` (`flush_zombies`), `:271-372` (`drain_zombie_list`), `:381-449` (`collect_zombie_child`), `:450-565` (`cleanup_step[_try]`), `:1138-1263` (`kill_declined` / `defer_kill` / `process_deferred_kills`); `scheduler_tick.cpp:1224-1262` (tick tail); `task.cpp:3490-3613` (#409 claim + `destroy`).
