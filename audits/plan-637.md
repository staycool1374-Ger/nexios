# PLAN: #637 — park window/hold margin triage: KVM red on `lock_park_taken_under_contention:183` / `lock_park_at0_contention:715`

**Issue:** #637 (open, `bug`, milestone v0.6.1). **Lane:** dev (main). **Phase:** decision-support triage — **zero kernel code, zero test edits** in Phase 1. Issue state at planning: owner decision (c) **executed and disproven** by QE (identical fail tuple at hold=10 ticks *and* hold=window/4, fresh binaries, reverted control identical, testbed `89b8a432a..2e7e79eb8`, reverted) → issue re-opened for re-decision between (a) widen window / (b) margin-aware pins / (c) mechanism hunt. The approved `audits/plan-546-park-attribution.md` step-4 margin probe is **still unexecuted**.

## AFFECTED FILES

- `src/kernel/nexios_config.h` — **only if option W1 lands.** `:1307-1309` `#ifndef CONFIG_LOCK_PARK_MAX_ATTEMPTS` / `#define … 8` / `#endif`; range gate `:2006-2008` (`>= 1`). One-line default change (8→32 or probe-derived minimum). No code change in Phase 1.
- `docs/specs/irq-preemption-contract.md` — **only if W1 lands.** `:53-57` documents the bound literally as "≤ `CONFIG_LOCK_PARK_MAX_ATTEMPTS=8` × `CONFIG_LOCK_PARK_TICKS=2`"; the literal `=8` and the implied worst-case park latency must move with the default. Also the one-line cold-counter-scope note owed by `plan-546-park-attribution.md` S3 (`:53`).
- `src/kernel/sync/park_lock.cpp` — **only if option W3-instrumented is authorized** (dev-owned, `CONFIG_DEBUG`-gated, read-only measurement): `:296` `note_exhaustion()` signature + `:553-564` attempt loop local tick snapshot. No behavioral change permitted (`note_exhaustion` sits behind `#if defined(CONFIG_DEBUG)` at `:340-445`).
- `src/kernel/test/test_park_lock.cpp` — **READ-ONLY to dev (QE owns).** Reference only: `:77-106` `holder_entry` (hold = `10ULL*1e9/CONFIG_TICK_HZ` = **10 ticks**), `:108-123` `contender_entry`, `:144-193` T1 (pins `:178-188`), `:658-733` T2 (leg selector `:709-711`, pins `:715-719`), `:749-` `lock_park_at0_arm_block_wake_retry` (`:812` auto-adapts to W1).
- `src/kernel/sync/park_lock.hpp` — read-only reference for the QE pin shape: `:102` `lock_park_exhausted_count`, `:114` `lock_park_rearm_count`, `:120` `lock_park_if_clobber_count`.
- No file in `src/kernel/sync/spinlock*.{hpp,cpp}`, `timer_wheel.*`, `posix_time.cpp`, `scheduler_tick.cpp` is touched by any option in this plan.

## INVARIANTS & CONCURRENCY BOUNDARIES

- **INV-P1 (counter authority — new, audit-relevant).** `g_park_exhausted_count` has **exactly one writer**: `park_lock.cpp:565` ⇒ the `exh` pin is park-site-exclusive and hook-immune. `g_spin_fallback_count` has **three writers** (`:44` `note_denied`, `:453` `note_rearm_budget`, `:566` exhaustion) ⇒ the `fb` pin is **not** exclusive: `spin_contended_hook` reaches `:44` via `:744` silently. The issue's "zero hook markers" does **not** exclude a hook write to `fb`; the `exh=1` tuple is what proves genuine exhaustion. Any pin redesign must key on the single-writer counter.
- **INV-P2 (window budget arithmetic).** `park_ns` = 2 ms = **2 ticks**; ≤ 8 attempts = **16 ticks**; holder hold = **10 ticks** ⇒ **6-tick slack**. Loop exits early on `Acquired`; `ArmFailed` aborts.
- **INV-P3 (exhaustion is not a wedge).** After exhaustion the guard enters an unbounded-but-timer-alive re-arm loop; `CONFIG_LOCK_PARK_REARM_BUDGET=64` only emits a loud line, does not stop. Acquisition after exhaustion is legal — the test pins forbid it.
- **INV-P4 (no production behavior change in Phase 1).** Every Phase-1 action is a build-flag or log read. `CONFIG_LOCK_PARK_MAX_ATTEMPTS` is `#ifndef`-guarded with gate `>= 1`, so the probe is genuinely no-source-edit.
- **INV-P5 (single-vCPU narrows the mechanism space — new).** `qemu_test.py` adds `-smp 2` only for `smp_*` classes ⇒ `core_sync` runs **1 vCPU**, so cross-CPU wake deferral cannot explain the holder's wake. Residual: tick delivery, clock-domain dilation, wake absorption.
- **INV-P6 (KVM-only evidence).** Failing KVM init silently degrades to TCG. Every probe run must show KVM active, or the arm is void.
- **INV-P7 (probe isolation).** `config_defs` persists in a builddir silently into later runs. Arms need **separate builddirs**; the default `build/meson-x86_64` is never reconfigured.
- **INV-P8 (evidence capture).** Logdir keys on checkout tag only ⇒ per-run host-side redirect mandatory (LEARNINGS #46: file-grade or it didn't happen).
- **INV-P9 (test sanctity).** No `src/kernel/test/` path in `git status` for any dev change; pin edits are QE handoff.
- **INV-P10 (host serialization).** QE container `qe-station` must be idle for the whole arm sequence (load logged per run, no concurrent suite).
- **Retrieval disposition:** graphify `query "lock park contention attempts holder margin park_lock"` + `"LockPark guard park window attempts exhausted count wheel wake timer"` → `sync/park_lock.cpp` / `park_window` / `note_*` / `timer_wheel` / `scheduler_tick` nodes — **USED** (writer map + park_window shape); vault (`audits/plan-546.md`, `audits/report-20261126-546B-plan-r2.md`, `audits/pending_patch_qe_m2.diff`) — **USED** (prior attribution doctrine + unexecuted step-4 probe); obsidian transaction-bin hits **IGNORED** (noise).

## STEP-BY-STEP CHANGES

0. **Retrieval record (check-7, post on #637 before any command).** Graphify queries + dispositions above; vault USED/IGNORED as noted. Plus INV-P1 (single-writer `exh`), INV-P5 (single vCPU), QE's identical-tuple experiment closed the ratio option.

1. **Phase 0 — free numeric re-read of the existing station logs (no build, no station mutation).** From the three failing postB logs, extract `now=`, `take_tick=`, `h_state=`, `h_sleep=`, `h_in_rq=`, `w_state=`, `w_in_rq=`, `deny=`, `park_n=`/`park_w=`. Compute `Δ = now − take_tick` per failing run. Record `[PARK-TEST] contention entry depth=` (must read `0`).
   - `Δ ≈ 16-20` with `h_sleep=1` ⇒ windows expired on time, holder still armed/not dispatched at exhaustion (**wake/dispatch class**, W3 or W2). `Δ ≫ 20` ⇒ each window's own wake is late (**tick/clock class**). `Δ < 16` ⇒ clock runs fast. QE's disproven ratio arm already biases toward the first reading — this step converts bias into a number.

2. **Phase 1 — station margin probe (approved step 4 of `plan-546-park-attribution.md`), on a private checkout.** §2b transport, key auth, **never** touch the QE checkout. Clone QE checkout locally on host → detach at main SHA → private container `nexios-dev637` (cpus=6, mem=18g, /dev/kvm, own mount) → safe.directory guard → two builddirs (`build/meson-park-ctl` clean, `build/meson-park-32` with `-Dconfig_defs=-DCONFIG_LOCK_PARK_MAX_ATTEMPTS=32`) → arm-identity grep proof both directions → interleaved CTL/P32 ×3 `core_sync` with per-run redirect + loadavg capture. Outcome table: P32 green ⇒ W1 viable (add dose-response 16 sub-step); P32 red same tuple ⇒ W1 dead, W2 and/or W3; CTL 3/3 green ⇒ stop, re-establish red; missing KVM line / high load / stall ⇒ discard position.

3. **Phase 1-close — dispose probe artifacts** (`docker rm -f nexios-dev637`, `rm -rf /home/arnold/dev637-main` — both task-created, named in issue comment before removal). Post run table + loads + tip SHA + Phase-0 `Δ` on #637 same session.

4. **DECISION BRIEF (operator call — nothing below starts first).** QE's experiment closed every test-side rescaling (hold=10 vs hold=window/4 identical tuple). "Leave the exact pins" dead by measurement (0/3 KVM).
   - **W1 — widen window budget** (`nexios_config.h:1308` 8→N + contract doc 53-57). Pro: pins hold everywhere incl. KVM, no QE change, 105/105 keeps teeth, one line, reversible. Con: documented bound weakens (16→64 ms worst-case park latency, RT/WCET), tunes against moving target (QE's no-baselines objection). Audit: plan + code audit with S1 bound-weakening note.
   - **W2 — margin-aware pins (QE, testbed).** T1/T2 assert hit-constraint keyed on single-writer `exh` + re-arm delta + escape/foreign==0 instead of exact-zero. Pro: smallest blast radius, no kernel diff, no audit, can be stronger than today on safety-relevant facts. Con: tolerance could mask future wake regression (mitigate: stricter on exh/re-arm/escape + W3 tracked with expiry).
   - **W3 — mechanism hunt.** DEBUG-only `park_t0`/elapsed instrumentation, then targeted wake/dispatch fix. Pro: only option yielding a real finding (4-tick sleep waking after >16 ticks = liveness defect). Con: unbounded, KVM-specific may not transfer (#384 bare-metal-only), second full audit chain if a fix lands.
   - **Not viable:** test-side ratio/rescaling (QE-disproven); leaving exact pins (0/3 red).
   - **Recommendation:** run step 2 first (already approved, no design commitment). P32 green ⇒ W1 (smallest sufficient N); P32 red ⇒ W2 now + W3 as tracked issue with Phase-0 `Δ` as hypothesis seed.

5. **W1 execution shape (only after operator picks W1).** Set N at `nexios_config.h:1308` (guard + gate untouched); update contract doc; add cold-counter-scope sentence; 3-arch builds + `core_sync` ×3 KVM + check-style Errors 0.

6. **W3 execution shape (only after operator picks W3).** DEBUG-only `park_t0` + elapsed param on `note_exhaustion`; `core_sync` ×3 KVM; elapsed ≈16-20 ⇒ wake/dispatch candidates, ≫20 ⇒ tick/clock candidates (listed in planner output).

## TEST STRATEGY

- **New tests:** none from dev in Phase 1 (test sanctity). No stub-first: measurement/decision task.
- **QE handoff (only under W2), exact assertion shape** — dev proposes, QE implements on testbed: T1 branch on `exh_d` (single-writer) with hit-constraint (`acquired`, `exh_d ≥ 1`, re-arm delta ≥ 1, escape/foreign == 0); T2 leg selector on `exh_d` instead of global last-writer-wins deny reason; doc-blocks rewritten with why; counts stay 105.
- **Classes:** `core_sync` (triage class, 3 interleaved per arm on station KVM); `synchronization_spinlock` ×1; `posix_time` only if Phase-0 Δ points at clock class; W1 only: `arch_aarch64`, `arch_riscv64`, `core_sync` ×3 KVM, `selftest`, `all` debug, check-style.
- One history row per class run; arm identity via redirect logs + issue table.

## SIL 3 / SAFETY RISKS

- [S1] W1 weakens a documented liveness bound (16→64 ms worst-case park latency). Mitigation: green probe + dose-response minimum; spec updated same commit; audit S1 note; `core_sync` ×3 KVM + deadline/all.
- [S1] W2 removes the only detector of a silently degraded park path. Mitigation: never bare tolerance — relaxed leg stricter on safety-relevant facts; W3 tracked with expiry.
- [S1] A real wall-clock/dispatch defect could be labelled "test margin" (Phase-0 Δ is the falsifier). Mitigation: step 1 numeric and mandatory; Δ convicting wake class ⇒ own S1 issue, #637 margins treated as symptom.
- [S2] Silent TCG fallback voids the probe. Mitigation: INV-P6 KVM-active line required per arm.
- [S2] `config_defs` persistence contaminates control (INV-P7). Mitigation: separate builddirs + grep proof both directions.
- [S2] Log overwrite destroys attribution (INV-P8). Mitigation: per-run redirect.
- [S2] Shared station host (INV-P10). Mitigation: qe-station idle, load capture, serial arms.
- [S3] Doc drift if any option lands without doc updates + owed counter-scope note.

## OPEN QUESTIONS

- Operator decision (blocking, step 4): W1 / W2 / W3 — and if W1, probe-derived minimum or fixed 32?
- Who executes step 2: dev-run on private checkout (this plan) or QE handoff note?
- Is the station window free now (~6 serialized core_sync runs + 2 builds, qe-station idle)?
- If Δ convicts the wake class, file the mechanism issue immediately rather than waiting for step 2?
- `<QE_CHECKOUT>` host path for qe-work3, and is host-side `git clone --local` acceptable vs GitHub-side clone?
