# PLAN: #653 — x86_64 `bench` throughput/latency reds in shifting sets under TCG: numeric magnitude legs are sensors, not gates (docs + QE handoff, no kernel change)

**Issue:** #653 (open, `bug`, `severity:S2`, **not sil3-relevant**). **Lane:** dev (main), read-only on test code.
**Deliverable:** `audits/plan-653.md` + 2 docs hunks + one issue comment carrying the QE handoff spec and the owner decision brief. **Main-lane `src/` diff: NONE.**

**Objective.** Classify every red `bench` leg as wall / cycle / rendezvous / logic, convict or acquit the kernel, and hand the owner one decision with three implementable shapes. The lane facts are fixed: dev cannot edit `src/kernel/test/**`, TCG wall accuracy gates nothing (#384), and a shifting set is not a single defect.

**Scope in:** per-leg bound classification with file:line, mechanism verdict, docs taxonomy bullet, QE handoff spec, verification matrix, red-acceptance rule, rollback.
**Scope out:** any `src/kernel/**` hunk (production **or** test), `src/lib/test.*`, `tools/test-policy.tsv`, the runner/expect harness (#573), `initrd` configs, and issues #648-#652 / #654.

**Mechanism verdict (evidence-backed, no kernel defect convicted).**
1. `bench` is a TF_BENCH class, **debug-only** (`test_expected_counts.hpp:336` = 39/0/0) — no release leg, no release-matrix impact.
2. The four red tests carry **six numeric magnitude legs** plus a structural/logic set (table in INVARIANTS). Every observed red is a magnitude or a rendezvous-window leg; INV-1 makes the FAIL line the sole witness.
3. **Counter-rate asymmetry, not kernel cost.** `arch::Timer::raw_counter` is `rdtsc` on x86 (host-TSC rate, ~GHz) but `cntpct_el0` ` 62.5 MHz on aarch64 and `rdtime` ` 10 MHz on riscv64 (`ipc-baseline.md:129-131`, `deadline.md:200-207`). An absolute "100 cycles" / "100000 cycles" cap is therefore **~48x tighter in wall terms on x86 than on aarch64** for identical code — which is exactly why only x86 is red and aa64 is 39/39. The constant was never arch-portable.
4. **Already measured, already small.** The x86 `path_trace` red is documented at **step 107-112 vs 100** (`ipc-baseline.md:107`, #556 close-out) — a 7-12% margin miss, not an excess.
5. **TCG dilation is real and unbounded by host load.** Quiet-station hop cost is 2 ticks but 3.79 ms measured ns (`ipc-baseline.md:71`, TCG-1) ~= 1.9x dilation; a loaded host adds without limit, which is why the 4th slot rotates between `hop_latency` and `depth_sweep`.
6. **The stable trio is not "random".** `peer_crossing`, `pingpong_p99`, `path_trace` are red in **2/2** retained runs; only the 4th rotates. Two mechanisms, both test-side: (i) stably over-tight constants (counter-rate class, #3/#4), (ii) the rotating slot = a 500-iteration tick-yielded rendezvous window expiring under host load (`test_ipc_throughput.cpp:220`, `test_cs_bench.cpp:66`). That is a stronger reading than "host-random" and it drives two different handoff shapes.
7. **The one leg that margin cannot explain is `hop_latency`'s tick ceiling (:386) and slope gate (:410)** — post-M3 x86 medians are 0/0 and slope_x100 = 0 against a limit of 100 (`ipc-baseline.md:105-109`). A red there means ~6 ticks of median drift, i.e. a dispatch-starvation signal. **Pre-registered falsifier:** if Phase 0 puts that FAIL at `:386`, `:397` or `:410`, this verdict is withdrawn and #653 is re-scoped (not this cycle's shapes).

## AFFECTED FILES
- `audits/plan-653.md` — **new**; this artifact (the only dev-lane write besides the docs hunk).
- `docs/specs/ipc-baseline.md` — **the only main-lane edit.** (a) §3.3 bullet at `:52-54` gets a scoping clause: "no test asserts a numeric bound tighter than the wedge ceiling" is true **only of the MK-BASELINE rows**; the throughput/latency numeric legs elsewhere in `bench` are sensors and non-gating on a virtualized x86 guest (#653). (b) §6 "Threats to validity" (`:124-136`) gets three bullets: counter-rate asymmetry, the sensor-vs-gate taxonomy with the frozen leg lists, and the #653 record (shifting-set observation, measured magnitudes, and how #653 differs from #652 and from the M3 precedent). Docs only; zero behaviour.
- Obsidian `ipc-baseline` note (vault `jarvis`) — mirror the same paragraphs via `obsidian_edit_note` with the note's etag; frontmatter and `[[wikilinks]]` preserved (vault is authoritative for specs).
- QE-owned, **testbed branch only, never in a main diff** (test sanctity): `src/kernel/test/test_ipc_throughput.cpp` (`:106`, `:149`, `:189`, `:297`, and `:220` only in the rendezvous branch), `src/kernel/test/test_cs_bench.cpp` (`:164`, and `:66` only in the rendezvous branch), `src/kernel/test/bench_path_tracer.cpp` (`:79-80`), `src/kernel/test/bench_mk_ipc_baseline.cpp` (`:369` only in the rendezvous branch; `:386`/`:410` **never**), plus one new test-only header `src/kernel/test/bench_gates.hpp` if the owner picks the helper-based shape.
- **Explicitly not touched:** `src/kernel/**` production paths (nothing convicted), `src/kernel/test/**` by dev, `src/lib/test.hpp`/`.cpp`, `tools/test-policy.tsv`, `tools/meson/qemu_test.py`, `test_expected_counts.hpp`, `initrd`.

## INVARIANTS & CONCURRENCY BOUNDARIES

### Per-leg classification (the load-bearing table; every line re-read this session)
W = wall / gates nothing under virtualization (#384) · C = counter/cycle magnitude (host-rate scaled) · R = rendezvous window (tick budget) · S = structural/ordinal · L = logic (must hold everywhere — the falsifier set).

| Test | Leg | file:line | Class |
|---|---|---|---|
| `ipc_throughput_self_rate` | `per_s > 20000` | `test_ipc_throughput.cpp:106` | W (msgs/s = d-cycles / boot-calibrated Hz) |
| `ipc_throughput_self_rate` | `dt > 0` | `:95` | L |
| `ipc_throughput_size_sweep` | `avg < 100000` cyc/msg | `:149` | C |
| `ipc_throughput_size_sweep` | `out.data_size == k_sizes[s]` | `:143` | L |
| `ipc_throughput_depth_sweep` | prefill accepted | `:175-176` | L (isolation-sensitive) |
| `ipc_throughput_depth_sweep` | `drained == k_depths[d]` | `:184` | L |
| `ipc_throughput_depth_sweep` | `avg < 100000` cyc/msg | `:189` | C |
| `ipc_throughput_peer_crossing` | 500-window poll `assert(ok)` | `:220-227` | R (500 ticks `1000 Hz = 500 ms) |
| `ipc_throughput_peer_crossing` | reply type / send ok | `:244-245` | L |
| `ipc_throughput_peer_crossing` | TERMINATED x2, `completed == 20` | `:282-284` | L (liveness) |
| `ipc_throughput_peer_crossing` | `trips_s > 0` | `:297` | W (rate truncation: 0 iff d-t > 20*hz) |
| `cs_bench_task_pingpong_p99` | 500-window poll `assert(ok)` | `test_cs_bench.cpp:66-73` | R |
| `cs_bench_task_pingpong_p99` | `done == 100` | `:131` | L |
| `cs_bench_task_pingpong_p99` | `avg < 200000000` cyc | `:164-165` | C (100x margin: 66 ms `3 GHz) |
| `cs_bench_task_pingpong_p99` | `p99 >= mn && mx >= p99` | `:166` | S (sorted tautology) |
| `bench_path_trace_step_overhead` | `step_per < 100` | `bench_path_tracer.cpp:79` | C (**tightest**: 33 ns `3 GHz; measured 107-112) |
| `bench_path_trace_step_overhead` | `val_per < 100` | `:80` | C |
| `mk_baseline_hop_latency` | `run_chain` ok / trips exact | `bench_mk_ipc_baseline.cpp:369-370` | R / L |
| `mk_baseline_hop_latency` | percentile monotonicity | `:381-384` | S |
| `mk_baseline_hop_latency` | `p50 <= hops*8+8` | `:386` | S (tick-domain wedge ceiling — **stays**) |
| `mk_baseline_hop_latency` | `medians[3] >= medians[0]` | `:397` | S |
| `mk_baseline_hop_latency` | `armed_delta > 0`, `unmarked == 0` | `:408-409` | L (engagement proof) |
| `mk_baseline_hop_latency` | `slope_x100 < 100` | `:410` | S (M3 gate — **stays**) |

**Frozen sets.** *Sensors* (park-eligible, numeric magnitude only): `test_ipc_throughput.cpp:106,149,189,297`, `test_cs_bench.cpp:164`, `bench_path_tracer.cpp:79,80`. *Gates* (strict on every platform): every L row above, plus `:386`, `:397`, `:410` and `test_ipc_throughput.cpp:184`. **No shape below may move a gate into the sensor set.**

### Invariants that must survive
- **INV-1 (assert-order evidence).** `JARVIS_ASSERT` records `file:line` and **returns** (`test.hpp:325-333`; `test.cpp:102-104` prints `[TEST:FAIL] file:line: expr`). So a FAIL line names the **only** red leg and proves every earlier leg green. Phase 0 needs nothing but the retained logs.
- **INV-2 (logic legs are the falsifier).** A red on any L row is a functional/liveness defect, is **not** #653, and must be split out. A set repeating identically 3/3 on the identical binary is also not margin-acceptable (`hop_latency` `:386/:397/:410` falls here).
- **INV-3 (no invented constant).** No cap raise, no new tolerance, no ratio-to-baseline bound fitted today: run-to-run drift on the same tree is already 3-4 tests wide. Constants come from N>=3 station measurements or an existing precedent, never from convenience (plan-652 INV-7).
- **INV-4 (verdict domain must be read).** `qemu_test.py:124-163` is KVM-first with silent TCG fallback; every arm quotes the `[qemu] KVM active` or the `staying on TCG` line, or the run is void.
- **INV-5 (lane discipline).** `git status --porcelain` on main after this cycle shows exactly `docs/specs/ipc-baseline.md` + `audits/`. No `src/` path. The QE spec is a comment, not a patch.
- **INV-6 (zero-kernel-diff => zero regression surface).** No `src/` change means a byte-identical kernel image; any remaining red is environmental or pre-existing (LEARNINGS #417(4)).
- **INV-7 (test-surface integrity).** A park keeps the test **registered** (count row stays 39, `test_expected_counts.hpp:336`), keeps its `Logger` line and its `terminate_and_drain2` teardown — so `ResourceTracker` deltas stay 0 and no class denominator changes.
- **Concurrency boundaries:** this cycle opens **no** lock window, no `IrqGuard` scope, no park domain, no allocation on an RT path. The two poll windows that may change (H2) run in task context under a tick budget, not inside a guarded/IRQ-off scope; the `hlt`-yielded loop is the existing shape and must not become a `pause` spin (that burns a TCG vCPU and makes the window less reliable).
- **Retrieval disposition.** graphify `query "bench throughput latency bound TSC"` -> bound sites in `test_ipc_throughput`/`test_cs_bench`/`bench_path_tracer`/`bench_mk_ipc_baseline` — **USED**. graphify `query "M3 slope gate parked unenforceable wall clock"` -> `audits/plan-556-hardening.md` (OQ-2), `ipc-baseline`, `wall_ms` — **USED** (precedent wording). Vault `search "slope"` -> `audits/plan-556-hardening.md` **USED** (OQ-2 + the S2 "TCG slope flakiness: median-difference gate, 3 greens" row); vault `search "bench throughput TCG wall slack"` and `"M3 slope gate parked ipc-baseline"` -> **0 matches, IGNORED with reason** (no vault note owns bench-bound doctrine; it lives in `docs/specs/ipc-baseline.md`, read in repo). Obsidian journal/bin hits — **IGNORED** (noise).

## STEP-BY-STEP CHANGES

> Lane split: steps 1-4 are dev (docs + bookkeeping only). Step 5 is the **QE handoff spec** — implemented on `testbed`, never in a `main` diff, no SIL 3 audit (test-only). Step 0 is free and blocking.

0. **Phase 0 (FREE, blocking, no build).** From the three retained station runs, grep `[TEST:FAIL]` and, per run, also capture the printed magnitudes: `THROUGHPUT`, `CS task<->task`, `[BENCH-PATH] step=`, `[MK-BASELINE] latency`, `slope_ticks_per_hop_x100`. Build one table: run x {FAIL file:line, measured vs bound, `[qemu]` accel line, host load}. Record it verbatim in the issue comment. **Branches:**
   - **P0-a** every FAIL line is in the *sensor* set -> verdict stands, proceed to step 1 with shape O1.
   - **P0-b** a FAIL is a rendezvous window (`:220`, `:66`, `:369`) -> still #653; shape O1 + H2 (budget), proceed.
   - **P0-c** a FAIL is an **L** row, or `:386`/`:397`/`:410`, or a set repeats identically 3/3 -> **STOP**. Do not file a park. Post the table and re-scope: an L row is a separate bug (split out, new issue); `:386`/`:410` is a dispatch-starvation investigation (candidate A1, scheduler hunt with a GDB/trace hypothesis per the bugfix sequence).
1. `docs/specs/ipc-baseline.md` §3.3 (`:52-54`): append one clause to the "TCG is non-normative" bullet — the "no numeric bound tighter than the wedge ceiling" statement is scoped to the MK-BASELINE rows; `bench`'s own throughput/latency numeric legs are **sensors** whose magnitudes are recorded and printed but are non-gating on a virtualized x86 guest (#653); see §6.
2. `docs/specs/ipc-baseline.md` §6 (`:124-136`), three bullets appended:
   - *Counter-rate asymmetry (#653):* `raw_counter` is `rdtsc` (host-TSC, ~GHz) on x86, `cntpct_el0` ` 62.5 MHz on aarch64, `rdtime` ` 10 MHz on riscv64, so an absolute cycle cap is ~48x tighter in wall terms on x86 and is **not arch-portable**; state that the caps were written against an x86 host-TSC calibration and that aarch64/riscv64 pass because their counters run slow, not because the code is faster.
   - *Sensor-vs-gate taxonomy (#653, frozen lists):* the six numeric magnitude legs are sensors; the structural/logic legs (exact accounting/completion, monotone percentiles, `p50 <= hops*8+8`, `slope_x100 < 100`, engagement counters) are gates on **every** platform. A sensor may never be promoted to a gate on a virtualized platform; a gate may never be demoted to a sensor.
   - *#653 vs the two precedents (do not conflate):* #652 exempts **KVM only** because there the host-TSC rate made the cap *tighter* on KVM while TCG kept teeth; #653 is the **inverse** — the reds are on the TCG guest, so a KVM-only discriminant would not fix them, and the mechanism (counter-rate + TCG dilation) is accelerator-agnostic. The M3 precedent (#556 OQ-2, `ipc-baseline.md` §5) parked the **numeric R-HW target** (owner-gated, one agreed machine, §3.4) while keeping the **structural** slope gate, and made that gate flake-resistant by comparing **medians within one run** instead of an absolute magnitude — the technique, not the constant.
3. Obsidian: `obsidian_edit_note` the `ipc-baseline` note with the same two hunks (etag-guarded, anchored at the matching headings), frontmatter/`[[wikilinks]]` byte-compatible.
4. Issue #653 comment (dev lane): the Phase-0 table, the mechanism verdict (INVARIANTS #3-#6 with file:line), the **DECISION BRIEF** (below), the QE handoff spec (step 5), the verification matrix and rollback. Keep the issue open until the chosen shape lands; file no new issue unless Phase 0 lands on P0-c.

### DECISION BRIEF (owner ask — one answer unblocks everything)

**OPTIONS**
- **O1 — vendor the park (RECOMMENDED for this cycle).** Hypervisor-gated, x86-gated telemetry-park of the six sensor legs; every gate leg strict on every platform. No new constant, no per-platform number, no kernel diff. Magnitudes stay printed (`Logger::warn` + the existing Logger lines). *Tradeoff:* virtualized platforms lose the absolute-cadence detector; bare metal (via the already owner-gated §3.4 R-HW recipe) and every structural leg keep teeth. Needs QE H1 (+ H2 if P0-b).
- **O2 — relative pin, M3-style.** Replace the absolute caps with **within-run differentials** (a co-measured empty-loop / one-hop reference in the same run), which cancels the host factor the slope gate already cancels. *Tradeoff:* restores virtualized teeth, but each leg needs new in-test calibration code and one measured margin; strictly more QE work than O1 and it cannot be specified without the N>=3 station numbers from Phase 0. **Deferred follow-up, not this cycle.**
- **O3 — accept red on station TCG** with a defined red-acceptance rule (TEST STRATEGY). *Tradeoff:* zero code, but the `bench` gate stops being a verdict and becomes an allow-list; acceptable only if the owner prefers no testbed churn this cycle.
- **A — kernel: make the bound hold.** **NOT VIABLE:** no excess is convicted — pre-existing across tips, aa64 39/39, x86 magnitudes at or 7-12% over the bound (not orders), and the shifting slot is a rendezvous window in the test, not a scheduler path. An un-convicted kernel change violates bugfix-sequence step 4 and INV-6.
- **NOT VIABLE (named so they are not re-proposed):** raising the caps globally (INV-3 invented constant); a KVM-only exemption (#652 direction — the station is TCG, so it would not fix); `expect_timeout`/`watchdog_stall` widening in `tools/test-policy.tsv` (the failures are assertions, not timeouts); `CONFIG_TICK_HZ` changes (perturbs every timing class); deleting the tests from the registry (INV-7).

**RECOMMENDATION: O1 + the steps 1-3 docs taxonomy.** It matches the precedent exactly — park the numeric, keep the structural — and it is the only shape that needs no number we have not measured.

5. **QE handoff spec (`testbed`, test-only, no audit):**
   - **H1 (sensor park, always part of O1).** New `src/kernel/test/bench_gates.hpp`: one inline `bench_numeric_gate(bool ok, const char *leg, uint64_t measured, uint64_t bound, const char *issue)` that (a) `record_success()` when `ok`, (b) emits `Logger::warn("<leg> measured=<n> bound=<n> - telemetry only on virtualized x86, #653")` when `!ok` **and** the guest is virtualized on x86, (c) `record_failure(file,line,...)` otherwise. Discriminant **inverted from #652**: `arch::cpuid(1).ecx & 0x80000000` (hypervisor present; `test_hr_clock.cpp:198-207` shape) and **not** `is_kvm()` (`test_shell_interaction.cpp:38-45`) — the affected domain here is any virtualized x86 guest. Wrap the whole gate in `#if defined(CONFIG_ARCH_X86_64)` with an unconditional assert on the `#else` path, so aarch64/riscv64 are byte-identical by construction (their counters are slow and they are green).
   - Replace exactly these calls with `bench_numeric_gate` (nothing else in those TUs): `test_ipc_throughput.cpp:106-108`, `:149-151`, `:189-191`, `:297`; `test_cs_bench.cpp:164-165`; `bench_path_tracer.cpp:79-80`. Keep every `Logger::info`/`raw_write` line and every preceding leg byte-identical; update each `// Expect:` doc-block to say "sensor on virtualized x86 (#653), bound on bare metal".
   - **H2 (only if Phase 0 = P0-b: a rendezvous window is red).** Replace the iteration-count poll bound with the existing tick-bounded helper (`test_sched_helpers.hpp:251-268`, `wait_until_yielding` is the shipped shape) and a budget sized from the station worst case (start at 2000 ticks = 2 s at 1000 Hz, N>=3 measured); same `hlt`-yielded semantics, no `pause` spin, no `IrqGuard`. Applies to `test_ipc_throughput.cpp:220`, `test_cs_bench.cpp:66`, and `bench_mk_ipc_baseline.cpp`'s `run_chain` wait only if that is the red line.
   - **H3 (hard stops).** Never touch `bench_mk_ipc_baseline.cpp:386,397,408-410`, `test_ipc_throughput.cpp:175-176,184`, `test_cs_bench.cpp:131,166`, or any L row in the table. A red there is escalated, not parked.
   - Count rows unchanged (`test_expected_counts.hpp:336` stays `39/0/0`); one history row per run per the mandatory rule.

## TEST STRATEGY
- **New tests:** none — nothing new is exposed; the stub-first rule does not apply (the handoff is an assertion *shape*). QE modifies six existing call sites in four TUs.
- **Verification matrix (identical binary within each row group; one history row per run):**

| # | Arch | Build | Class | Runs | Expected | Why |
|---|---|---|---|---|---|---|
| V0 | x86_64 | debug | `bench` (station, QE tip w/ H1(+H2)) | 3 | **39/0 each** | the #653 gate; quote the `[qemu]` accel line per run; all three must be green (this is a *shifting* red, so 2/3 green is not enough) |
| V1 | x86_64 | debug | `bench` (main tip, **no** QE change) | 2 | red in the observed sets (35-36/N) | #637 Phase-1 rule: a park that lands after the red evaporated proves nothing |
| V2 | aarch64 | debug | `bench` (QE tip) | 1 | 39/39 | parity proof that H1's `#if x86_64` leaves the off-x86 path byte-identical |
| V3 | riscv64 | debug | `bench` (QE tip) | 1 | 39/39 (`hop_latency` armed post-#641) | same |
| V4 | x86_64 | debug | `core_sched` | 1 | all green | only if H2 changes a shared helper (`test_sched_helpers.hpp`) |
- **Release legs:** none. `bench` is `39/0/0` in `test_expected_counts.hpp:336` — debug-only by design; the release matrix is unaffected.
- **Local Mac feasibility:** yes (class is ~10-25 s: per-test history rows run 88 ms-1.1 s, `bench-testhistory.txt:3,10-17`; default `expect_timeout` 120 s and `watchdog_stall` 220, `tools/test-policy.tsv:15-19`). But macOS runs **hvf**, not TCG, and the reds are host-rate/counter-rate calibrated -> a local green is **smoke only** and never substitutes for V0 (`deadline.md` §7 / #637 inversion). Run one local `--arch x86_64 --build debug --class bench` on the dev tip to record the control shape; if it is 39/39, say so on the issue and mark the station as authoritative.
- **Red-acceptance (only if the owner picks O3):** identical binary; **3 consecutive runs**; accept iff (a) every FAIL line is in the *sensor* set, (b) the FAIL sets are **not identical 3/3** (an identical set is not host-random -> escalate), (c) no measured magnitude is >= 10x its printed bound. Any L-gate FAIL, any `:386/:397/:410` FAIL, or (b)/(c) failing **voids** acceptance for that run.
- **Ownership:** V0/V2/V3 are the QE container's; V1 and the Mac smoke are the dev lane's read-only control. Dev never runs a testbed binary as a gate.

## SIL 3 / SAFETY RISKS
- [S1] Parking the sensor legs removes the only absolute-cadence detector on the platform where nearly all verification now happens, so a genuine 10x throughput regression would ride through green. — Mitigation: magnitudes stay printed on every run (`THROUGHPUT`/`CS`/`[BENCH-PATH]`/`[MK-BASELINE]` lines untouched), the bare-metal R-HW record stays the normative path (§3.4), every structural gate stays strict on all three arches, and the red-acceptance rule (b)/(c) plus the 10x escalation threshold turn the silent loss into a tripwire.
- [S1] A park that also relaxes a gate leg would mask a real rendezvous/accounting defect (exactly the class the peer-crossing completion asserts exist for). — Mitigation: the handoff spec freezes the gate set by file:line (H3) and the docs taxonomy bullet makes promotion/demotion a reviewable act, not an edit local to a test.
- [S2] "Host-random" asserted without a number (the #637 lesson). — Mitigation: Phase 0 is blocking and produces a per-run table (FAIL line, measured magnitude, accel domain, host load); the plan's own falsifier (INV-2, P0-c) withdraws the verdict if a gate leg or an identical 3/3 set appears.
- [S2] Silent TCG/KVM fallback relabels the verdict domain (`qemu_test.py:124-163`). — Mitigation: INV-4 — each V-row quotes the accel line or is void.
- [S2] Sensor park plus a rendezvous-budget raise (H2) could hide a genuine multi-second dispatch stall. — Mitigation: H2 only widens the *window*, never the assertion; the budget is derived from measured station data (INV-3), and `wait_for_termination_safe` (`test_sched_helpers.hpp:220-229`) stays loud via the class timeout/watchdog.
- [S3] Doc/spec drift between the §6 taxonomy and the QE edit. — Mitigation: land both in the same cycle, cross-reference #653 in both, mirror the docs into the vault note in the same commit cycle.
- [S3] Test-History discipline: a shifting-red class makes a bare "PASSED 39 FAILED 0" row misleading. — Mitigation: record the FAIL set / `STATUS:` in the row whenever a run is not fully green, so the next cycle can see the drift.

## OPEN QUESTIONS
- **Phase 0 input (blocking for the P0-a/b/c branch).** Dev cannot read `/home/arnold/qe573-re-bench*.log` (station-side). Either QE pastes the `[TEST:FAIL]` lines plus the five magnitude-line families for the three runs, or the owner authorises a copy. Steps 1-3 do not depend on it; step 5's H1/H2 split and the `hop_latency` verdict do.
- **Owner decision (blocking for step 5 only): O1 (park, recommended) / O2 (relative pin, deferred) / O3 (accept red + allow-list).** Default if no answer: O1 + steps 1-3 land, step 5 is posted as a spec and the issue stays open in the QE lane.
