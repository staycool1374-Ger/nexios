# PLAN: test hooks — GcovHandler/gcov_instrument bitmask + bounded in-kernel serial capture for gcov flush (issue #717)

> Revision r2 (addresses audit `audits/report-20261215-235857-717-plan.md`): S2 fixed — zero-initialized status locals on all early-abort paths + explicit "authoritative iff `ok`" rule (FUNC and GCDA, docs and field comments); S3 fixed — dropped vacuous `Serial::write_count()` assert, atomic store in `snapshot_reset()`, `capture_begin` disarms on nullptr OR zero size, constexpr singleton ctor, QE `gcov_run_ctors()` non-idempotence warning, GCDA `ctors_seen`/`ctors_invoked` wire-only note, tightened verification wording and UART byte-identity evidence note. Scope unchanged (3 dev files; QE owns tests).

## AFFECTED FILES
- `src/kernel/gcov/gcov_handler.hpp` — add `kernel::GcovHandler` singleton API, `GcovFlushStatus`, instrument bit enum, free `gcov_instrument()` / `gcov_instrument_mask()` wrappers; existing `extern "C"` declarations unchanged.
- `src/kernel/gcov/gcov_handler.cpp` — implement handler (TU-local capture/status state + atomic bitmask), capture branch in `serial_put`/`gcda_put`, bit gates in `__cyg_profile_func_enter` / `__gcov_init` / `gcov_run_ctors` / both dump paths, status publication, and no-op stubs for all non-x86 / non-`CONFIG_GCOV_LINE` link configurations.
- `docs/specs/coverage.md` — add the test seam contract (bitmask bits/defaults/path wiring, capture semantics, status fields, off-x86/no-op rules); wire format sections unchanged.
- `src/kernel/test/test_isolate.cpp` (QE-owned, testbed branch — NOT part of dev diff) — follow-up hook: call `kernel::GcovHandler::instance().snapshot_reset()` in `snapshot_restore()` so a failed test cannot leave a capture/mask armed across test boundaries. No dev edit to any `src/kernel/test/**` file.
- `src/kernel/test/test_gcov.cpp` (QE-owned, testbed branch — NOT part of dev diff) — implement the three existing stubs per the QE test shape below.

## INVARIANTS & CONCURRENCY BOUNDARIES
- Existing UART wire contract is byte-identical when capture is inactive: `gcov_flush_to_serial()` emits exactly the current `@@COVBEGIN@@ … @@COVEND@@` frame and checksum; `gcov_line_dump_to_serial()` emits exactly the current `@@GCDABEGIN@@ … @@GCDAEND@@` frame/checksum; same bounded polls (`SERIAL_POLL_LIMIT == GCDA_POLL_LIMIT == 2000000`), same byte order, same abort sentinel on sink stall.
- Default behavior is preserved in every config: default instrument mask == `supported_instrument_mask()` (all compiled paths enabled), so every bit gate is a pass-through unless a caller explicitly clears a bit.
- Bitmask is all-or-nothing atomic (§11.6): `instrument_mask_` is read only with `__atomic_load_n(..., __ATOMIC_RELAXED)`, modified only with `__atomic_fetch_or/fetch_and(..., __ATOMIC_RELAXED)`, and reset in `snapshot_reset()` only with `__atomic_store_n(..., __ATOMIC_RELAXED)`; safe against `__cyg_profile_func_enter` running in IRQ context in instrumented builds. No plain member read/write.
- Capture/status are single-context state (test task configuring/calling a dump, or shutdown with IF=0). No lock/spinlock, no ISR access, no reentrant dump; document this in the header. File-static capture state is TU-local (no external linkage, not a cross-TU global).
- Capture is bounded and allocation-free: caller supplies buffer+size; append checks `length < capacity` before write; no `new/delete/malloc`; no exceptions/RTTI; no unbounded loop. Buffer full is a sink stall (returns false → existing abort path); no COM1 `inb/outb` while capture is active.
- Capture is one-shot: any dump invocation consumes/disarms an armed capture on exit (even when the gate bit skips the dump); `capture_end()` clears pointer+capacity; `capture_length()` retains the last captured byte count until next `capture_begin()`/`snapshot_reset()`. `capture_begin()` fails closed and disarms when `buffer == nullptr || size == 0` (either condition alone disarms).
- Status field validity: `attempted/ok/aborted/captured/byte_count` are always valid; `checksum/registered/dropped` are authoritative iff `ok == true`; on `aborted` only `attempted/captured/aborted/byte_count` are meaningful (FUNC AND GCDA; on GCDA a partial payload checksum accumulated before the stall is non-authoritative).
- `capture_active()` is checked before any UART poll; when false, the UART branch is the original code path verbatim.
- `GcovHandler::instance()` is a constant-initialized Meyers singleton: private `constexpr GcovHandler() noexcept` ctor with a constant member initializer, so the function-local static has no dynamic-init guard even under `-fno-threadsafe-statics` (same in-tree Meyers pattern as `DmesgService`/`KlogService`); deleted copy/move; no allocation/dynamic initialization on the hot entry hook.
- Debug/release parity: no `CONFIG_DEBUG` branches in any new logic; all gates/status/capture compiled identically in debug and release.
- Cross-arch parity: `GcovHandler` API, bitmask, capture control, status queries and `snapshot_reset()` are compiled and linkable on x86_64/aarch64/riscv64; flush/capture byte routing remains x86_64-only, non-x86 flush is a no-op with zeroed status. All four config combinations (`CONFIG_COVERAGE`, `CONFIG_PROFILING`, `CONFIG_GCOV_LINE`, none) compile and link: `gcov_line_dump_to_serial()` / `gcov_run_ctors()` get no-op stubs wherever the real `x86_64 && CONFIG_GCOV_LINE` definitions are absent.
- Instrumentation safety: no new allocation/BSS bloat beyond fixed status/capture words; helper methods reachable from `__cyg_profile_func_enter` / `__gcov_init` are defined in `src/kernel/gcov/gcov_handler.cpp` (excluded from `-finstrument-functions`) and carry the existing `no_instrument_function` / `no_profile_instrument_function` attributes so hook instrumentation cannot recurse.
- No changes to `src/lib/test.cpp`, `kernel.cpp`, or any existing caller: default mask keeps all current dump calls fully active.

## STEP-BY-STEP CHANGES

### API CONTRACT (exact, to be declared in `gcov_handler.hpp`)

```cpp
namespace kernel {

/// @brief Result/snapshot of one serial coverage dump invocation.
/// Field validity: attempted/ok/aborted/captured/byte_count are valid on every
/// path; checksum/registered/dropped are authoritative iff ok == true. On
/// aborted only attempted/captured/aborted/byte_count are meaningful (a
/// partial payload checksum accumulated before a stall is non-authoritative).
struct GcovFlushStatus {
    bool attempted = false;   // dump body entered (gate bit enabled)
    bool ok = false;          // end sentinel emitted, frame complete
    bool aborted = false;     // attempted && !ok (abort sentinel path taken)
    bool captured = false;    // bytes routed to caller capture buffer, not COM1
    uint32_t checksum = 0;    // wire STAT checksum; authoritative iff ok
    uint32_t byte_count = 0;  // bytes accepted by sink (capture or UART) in this dump
    uint32_t registered = 0;  // emitted STAT registered field; iff ok (funcs/TUs)
    uint32_t dropped = 0;     // emitted STAT dropped field; iff ok (funcs/TUs)
};

class GcovHandler {
  public:
    enum Bit : uint32_t {
        INSTRUMENT_FUNCTION_ENTRY = 1u << 0, // __cyg_profile_func_enter records
        INSTRUMENT_SERIAL_DUMP    = 1u << 1, // gcov_flush_to_serial emits FUNC frame
        INSTRUMENT_GCDA_REGISTER  = 1u << 2, // __gcov_init + gcov_run_ctors collect TUs
        INSTRUMENT_GCDA_DUMP      = 1u << 3, // gcov_line_dump_to_serial emits GCDA frame
    };

    static GcovHandler& instance() noexcept;

    /// Supported bits for this compile config:
    ///   x86_64 && CONFIG_GCOV_LINE: FUNCTION_ENTRY|SERIAL_DUMP|GCDA_REGISTER|GCDA_DUMP
    ///   x86_64 (all other):         FUNCTION_ENTRY|SERIAL_DUMP
    ///   non-x86_64:                 FUNCTION_ENTRY only
    static constexpr uint32_t supported_instrument_mask() noexcept;

    uint32_t instrument_mask() const noexcept;          // atomic relaxed load
    bool instrument_enabled(uint32_t bit) const noexcept;
    /// Set/clear bits; bits outside supported_instrument_mask() are ignored.
    /// Returns the resulting active mask.
    uint32_t set_instrument(uint32_t mask, bool enabled) noexcept;

    /// Arm a one-shot capture of the next serial coverage dump (FUNC or GCDA).
    /// Disarms if buffer == nullptr || size == 0 (either condition). Resets
    /// capture_length(); no UART writes while active.
    void capture_begin(uint8_t* buffer, size_t size) noexcept;
    /// Disarm capture (pointer/capacity cleared; capture_length retained).
    void capture_end() noexcept;
    bool capture_active() const noexcept;
    size_t capture_length() const noexcept;             // bytes stored by last capture
    /// Internal sink helper used by serial_put()/gcda_put(): returns false
    /// when capture is inactive or the buffer is full.
    bool capture_append(uint8_t byte) noexcept;

    GcovFlushStatus last_func_flush_status() const noexcept;
    GcovFlushStatus last_gcda_flush_status() const noexcept;
    /// Restore default mask, disarm capture, clear lengths and both statuses.
    /// Used by test isolation (QE test_isolate hook) and test cleanup.
    void snapshot_reset() noexcept;

  private:
    constexpr GcovHandler() noexcept
        : instrument_mask_(supported_instrument_mask()) {}
    GcovHandler(const GcovHandler&) = delete;
    GcovHandler& operator=(const GcovHandler&) = delete;
    uint32_t instrument_mask_;
};

/// Free-function bitmask API (issue #717): default enabled=true sets bits.
uint32_t gcov_instrument(uint32_t mask, bool enabled = true) noexcept;
uint32_t gcov_instrument_mask() noexcept;
} // namespace kernel
```

Defaults/meaning/path wiring:
- Defaults: `instrument_mask_ == supported_instrument_mask()` at construction; `snapshot_reset()` restores the same (atomic store). Existing runtime paths therefore behave exactly as today in every config.
- `INSTRUMENT_FUNCTION_ENTRY` (default on): consumed at top of `__cyg_profile_func_enter()`; when clear, return without calling `find_or_add_func()` and without incrementing `dropped_funcs`.
- `INSTRUMENT_SERIAL_DUMP` (default on, x86): consumed at start of `gcov_flush_to_serial()`; when clear, emit zero bytes, leave status `attempted=false`, consume/disarm capture, no COM1 I/O.
- `INSTRUMENT_GCDA_REGISTER` (default on only in x86+CONFIG_GCOV_LINE): consumed in `__gcov_init()`, `gcov_run_ctors()`; when clear both return without claiming slots/incrementing counters.
- `INSTRUMENT_GCDA_DUMP` (default on only in x86+CONFIG_GCOV_LINE): consumed at start of `gcov_line_dump_to_serial()`; when clear, emit zero bytes, status `attempted=false`, consume/disarm capture.

1. `src/kernel/gcov/gcov_handler.hpp`: include `<types.hpp>` (already); declare `GcovFlushStatus`, `GcovHandler` (exact API above), and free `gcov_instrument` / `gcov_instrument_mask` in `namespace kernel`. Keep the existing `extern "C"` block declarations unchanged. Add Doxygen comments to every public member/field (including the single-context, no-allocation, one-shot-capture and off-x86 no-op contracts).
2. `src/kernel/gcov/gcov_handler.cpp`: after the existing includes add TU-local `static` capture/status state (outside `extern "C"`, no external linkage): `uint8_t* g_capture_buffer`, `size_t g_capture_capacity`, `size_t g_capture_length`, `bool g_capture_active`, `uint32_t g_flush_byte_count`, `kernel::GcovFlushStatus g_func_flush_status`, `kernel::GcovFlushStatus g_gcda_flush_status` (all value-initialized). Add two TU-local guarded helpers: `begin_flush_sink()` (snapshot `capture_active()`, zero `g_flush_byte_count`, return snapshot) and `finish_flush_sink()` (if capture active call `GcovHandler::instance().capture_end()`). Define all `GcovHandler` member functions (and free wrappers) after the closing `}` of the existing `extern "C"` block, as a `namespace kernel { ... }` block, using atomic builtins for `instrument_mask_` (`__atomic_load_n` / `__atomic_fetch_or` / `__atomic_fetch_and` / `__atomic_store_n` in `snapshot_reset()`) and the TU statics for capture/status; implement `capture_begin` as `if (buffer == nullptr || size == 0) { capture_end(); g_capture_length = 0; return; }` before arming; annotate definitions called from instrumentation hooks with `__attribute__((no_instrument_function))`, and the `CONFIG_GCOV_LINE`-reachable helpers with `__attribute__((no_instrument_function))` / `__attribute__((no_profile_instrument_function))` following existing precedent. `instance()` returns a function-local `static GcovHandler handler{}`; the `constexpr` private ctor makes this constant-initialized (no heap, no dynamic-init guard).
3. `gcov_handler.cpp` — capture seam: in x86 `serial_put(uint8_t byte)`, first branch: `if (GcovHandler::instance().capture_active())` then `if (!capture_append(byte)) return false;` `++g_flush_byte_count; return true;`. On the existing UART success path add `++g_flush_byte_count;` before returning true; poll loop unchanged. In `gcda_put(uint8_t byte)` apply the same capture-active branch (append or fail) and increment `g_flush_byte_count` on UART success; keep `GCDA_POLL_LIMIT` loop verbatim. `serial_puts/u32/u64` and `gcda_puts/put_dec/dump_cb` need no signature change; overflow of capture returns false exactly like a stalled UART and propagates to the existing abort path.
4. `gcov_handler.cpp` — `__gcov_init` (inside `#if defined(CONFIG_GCOV_LINE)`): after the null check, return early when `!GcovHandler::instance().instrument_enabled(GcovHandler::INSTRUMENT_GCDA_REGISTER)`. Gate `gcov_run_ctors()` at entry with the same bit check (return before iterating `__ctors_start..__ctors_end`; do not alter ctors_seen/invoked when skipped). Gate `__cyg_profile_func_enter()` with `INSTRUMENT_FUNCTION_ENTRY` after `(void)caller`; leave `__cyg_profile_func_exit` unchanged.
5. `gcov_handler.cpp` — `gcov_flush_to_serial()` (x86): reset `g_func_flush_status = GcovFlushStatus{}`; call `const bool captured = begin_flush_sink()`; if `!instrument_enabled(INSTRUMENT_SERIAL_DUMP)` call `finish_flush_sink()` and return (status stays attempted=false, no bytes). Zero-initialize the status locals before any emission: `uint32_t wire_checksum = 0; uint32_t stat_registered = 0; uint32_t stat_dropped = 0;`. Otherwise set `attempted=true, captured=captured`, keep the existing framing/entry/STAT/END sequence byte-for-byte, and: assign `wire_checksum = checksum` immediately before the existing `serial_put_u32(checksum, checksum)` call (that call folds the field into the running accumulator; `wire_checksum` stays 0 if this point is never reached); assign `stat_registered` from the current `trailing` load and `stat_dropped` from the dropped load at the point those STAT fields are emitted, using the assigned locals for both emission and status; after the abort-sentinel attempt publish on both dump-attempt paths (success and abort — gate-skip already returned with the zeroed status reset above): `ok`, `aborted = !ok`, `checksum = wire_checksum`, `registered = stat_registered`, `dropped = stat_dropped`, `byte_count = g_flush_byte_count`, then call `finish_flush_sink()`. All published values are defined on early-abort paths (locals are 0), and the documented contract is: `checksum`/`registered`/`dropped` are authoritative iff `ok == true`; on `aborted` only `attempted/captured/aborted/byte_count` are meaningful. Never touch COM1 ports when capture is active.
6. `gcov_handler.cpp` — `gcov_line_dump_to_serial()` (x86+CONFIG_GCOV_LINE): at entry reset `g_gcda_flush_status = GcovFlushStatus{}`, call `const bool captured = begin_flush_sink()`, and zero-initialize the status locals before any emission: `uint32_t stat_checksum = 0; uint32_t stat_registered = 0; uint32_t stat_dropped = 0;`; if `!instrument_enabled(INSTRUMENT_GCDA_DUMP)` call `finish_flush_sink()` and return (zeroed status, attempted=false). Otherwise set `attempted=true, captured=captured`, keep the existing two-pass measure/send and framing byte-for-byte; assign `stat_checksum = checksum` when the STAT checksum field is emitted, `stat_registered = count` (clamped `gcov_info_count` emitted in STAT), `stat_dropped` from the `gcov_info_dropped` load emitted in STAT; publish on both dump-attempt paths (success and abort — gate-skip already returned with the zeroed status reset above): `ok`, `aborted = !ok`, `checksum = stat_checksum`, `registered = stat_registered`, `dropped = stat_dropped`, `byte_count = g_flush_byte_count`, and call `finish_flush_sink()` on every exit path. Partial-checksum rule: on an early abort before the STAT field, `stat_checksum` stays 0; if the abort happens mid-payload, `stat_checksum` is the partial payload sum accumulated so far and is non-authoritative — `checksum`/`registered`/`dropped` are authoritative iff `ok == true`, and on `aborted` only `attempted/captured/aborted/byte_count` are meaningful. Wire-only fields: GCDA STAT still emits `ctors_seen` and `ctors_invoked` (five colon fields: `tus:dropped:checksum:ctors_seen:ctors_invoked`); they are intentionally NOT mirrored in `GcovFlushStatus`. Note `++g_flush_byte_count` counts header/frame bytes emitted through `gcda_put` as well as payload bytes.
7. `gcov_handler.cpp` — configuration/arch completeness: in the non-x86 `#else` branch, make `gcov_flush_to_serial()` reset `g_func_flush_status = GcovFlushStatus{}`, zero `g_flush_byte_count`, and disarm any armed capture (call `capture_end()`; keep `g_capture_length`), then keep existing `(void)` casts; add no-op `gcov_line_dump_to_serial()` (resets `g_gcda_flush_status`, zeroes byte count, disarms capture) and `gcov_run_ctors()` (empty) so `CONFIG_GCOV_LINE` callers link on all arches. On x86 when `CONFIG_GCOV_LINE` is undefined, add the same no-op `gcov_line_dump_to_serial()` / `gcov_run_ctors()` stubs in the `#else` of the existing `CONFIG_GCOV_LINE` block so all config combinations link. Ensure every new definition has C++ linkage (outside `extern "C"`) except the existing `extern "C"` entry points.
8. `src/kernel/gcov/gcov_handler.cpp`: add a file-header comment block documenting the bitmask defaults/wiring and capture seam (mirroring the wire-format comment style at lines 29-39); keep existing wire-format comment unchanged.
9. `docs/specs/coverage.md`: add a subsection under §3 ("Test seam — issue #717") documenting: `GcovHandler` singleton + bit values + per-config supported/default masks + which path consumes each bit; `gcov_instrument(mask, enabled)`/`gcov_instrument_mask()` clamping semantics; capture API + `capture_begin` nullptr-or-zero-size disarm + zero-UART-when-active + one-shot consume + buffer-full==sink-stall/abort semantics + `capture_length()`; status struct field meanings for FUNC and GCDA (FUNC checksum = exact wire STAT value before the self-fold; GCDA checksum = payload sum; `ctors_seen`/`ctors_invoked` are emitted on the wire but not mirrored in the status struct); the explicit validity rule (attempted/ok/aborted/captured/byte_count always valid; checksum/registered/dropped authoritative iff ok; on aborted only attempted/captured/aborted/byte_count meaningful, GCDA partial payload checksum non-authoritative); non-x86 no-op and `snapshot_reset()` isolation hook (atomic mask store); explicit statement that wire format and uncaptured output are unchanged.
10. Rollback: this change is a single commit touching only the three dev files above (plus QE test changes on `testbed`, never mixed into the dev commit). Rollback = `git revert <commit-sha>`; no build-file, linker, config, or caller changes are involved. If reverting manually, remove the `namespace kernel { GcovHandler ... }` block and TU statics from the .cpp, restore the original `serial_put`/`gcda_put` bodies and dump bodies, remove the bit checks from `__cyg_profile_func_enter`/`__gcov_init`/`gcov_run_ctors`, and restore the docs section; verify `logging_debug` plus the 3-arch build afterwards.

## TEST STRATEGY
- New dev tests: none (test files are QE-owned; `src/kernel/test/test_gcov.cpp` stubs remain untouched in the dev diff). Dev-visible testable seam is delivered first; QE implements the bodies on `testbed` per the shape below (no expected-count change for the dev commit; existing stub tests stay 4 on x86 `debug_gcov` / 49 `logging_debug`).
- Proposed QE test shape (not implemented by dev):
  - `gcov_handler_initialized`: assert `GcovHandler::instance().instrument_mask() == GcovHandler::supported_instrument_mask()`, `(mask & GcovHandler::INSTRUMENT_FUNCTION_ENTRY) != 0`, `!GcovHandler::instance().capture_active()`, and both last-status structs `attempted == false` initially; x86-only assertions may additionally check `INSTRUMENT_SERIAL_DUMP` is in the supported mask.
  - `gcov_instrument_updates_bitmask`: save `original = gcov_instrument_mask()`; call `gcov_instrument(bit, false)`, read `after_clear = gcov_instrument_mask()`; call `gcov_instrument(bit, true)`, read `after_set = gcov_instrument_mask()`; restore/snapshot_reset BEFORE assertions (cleanup-before-assert); assert bit cleared then set; on x86 also prove real wiring: clear `INSTRUMENT_SERIAL_DUMP`, arm a capture buffer, call `gcov_flush_to_serial()`, assert `last_func_flush_status().attempted == false && capture_length() == 0 && !capture_active()`, restore bit, re-arm/flush, assert `attempted == true`. Optionally assert an unsupported bit (e.g. `1u << 31`) is ignored/clamped.
  - `gcov_flush_outputs_data` (x86_64; on non-x86 assert capture API compiles/no-ops and flush status remains zeroed): `static uint8_t cap[512];` (sized for non-instrumented debug/release; instrumented builds can exceed capacity — QE should use a larger buffer or branch on `status.aborted`/capacity per the abort contract rather than failing spuriously); `capture_begin(cap, sizeof(cap))`; `gcov_flush_to_serial()`; `capture_end()`; read `const status = last_func_flush_status()`; assert `status.attempted && status.captured`, `capture_length() == status.byte_count` for non-abort; when `status.ok`: verify exact `"\n@@COVBEGIN@@\n" + "FUNC" + u32le(count) + count*(u64le addr + 0x01) + "STAT" + u32le(registered) + u32le(dropped) + u32le(checksum) + "END!" + "\n@@COVEND@@\n"`, assert `count == status.registered`, parsed `registered == status.registered`, `dropped == status.dropped`, recomputed wrapping u32 sum of count/entries/registered/dropped bytes == parsed checksum == `status.checksum`, and `status.aborted == false`; note `status.checksum/registered/dropped` are asserted only under `status.ok` (authoritative iff ok); the zero-UART proof is `capture_length() == status.byte_count` plus the exact parsed frame (raw COM1 `inb/outb` bypasses `Serial::write`, so no `Serial::write_count()` assertion is used). When capture overflowed (small buffer/tiny abort test): assert `!status.ok && status.aborted && status.byte_count == capacity`, `capture_length() == capacity`; on aborted paths do not interpret `checksum/registered/dropped`. Optionally add an explicit tiny-buffer abort test (QE updates `test_expected_counts.hpp` if adding tests). Under `#if defined(CONFIG_GCOV_LINE) && defined(CONFIG_ARCH_X86_64)` optionally exercise `gcov_run_ctors()` + `gcov_line_dump_to_serial()` with a capture buffer and assert `@@GCDABEGIN@@/@GCDAEND@@` framing/status checksum/TU count under `status.ok`; keep this QE-optional and header-guarded. WARNING: `gcov_run_ctors()` is non-idempotent — it double-registers every TU into `gcov_infos[]` and `gcda_alloc_cb`'s monotonic scratch `used` counter is never reset, consuming scratch the real shutdown dump needs. Run this optional GCDA check ONLY in a throwaway `CONFIG_GCOV_LINE` variant builddir; never assert on global `gcov_info_count` stability afterwards; never gate a release on it. (The FUNC dump path is read-only and has no such hazard; the ENTRY-bit toggle test is safe.)
  - QE follow-up: call `GcovHandler::instance().snapshot_reset()` from `snapshot_restore()` in `test_isolate.cpp` (and/or use cleanup-before-assert + `capture_end()`/mask restore) so a failed test cannot leave capture armed across tests; tests must not assert while capture remains armed.
- Existing test classes to run (per `tools/meson/qemu_test.py`, each appends its own test-history row automatically):
  - `python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class logging_debug` (contains `debug_gcov`; 49 tests) — proves defaults/stubs still green and no UART/serial regression.
  - `python3 tools/meson/qemu_test.py --arch x86_64 --build release --class logging_debug` — release parity.
  - `python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class configuration_build` — config/build sanity (10).
  - Off-x86 compile/link + class sanity: `configuration_build` (and `arch_aarch64` / `arch_riscv64` where builddirs exist) on aarch64 and riscv64 debug.
  - Host suite: `meson test -C <builddir> --suite host` (style/registry/counts/policy/flag parity; no flag changes) and `meson compile -C <builddir> check-style` (Errors must stay 0).
  - Build matrix (compile/link all config combinations; use dedicated throwaway builddirs so existing builddirs stay clean):
    - default debug + release on x86_64, debug on aarch64 and riscv64 via `tools/meson/build.sh <builddir>` (includes style + `check_no_kernel_fp.py` post-link gate).
    - `meson setup build/meson-x86_64-cfg-cov --cross-file cross/x86_64-elf.txt -Darch=x86_64 -Dprofile_mode=coverage_func -Dconfig_defs="-DCONFIG_COVERAGE"` → `meson compile -C ...` (compile+link is mandatory).
    - `... -Dprofile_mode=sampling -Dconfig_defs="-DCONFIG_PROFILING"` (compile+link mandatory).
    - `... -Dprofile_mode=gcov -Dconfig_defs="-DCONFIG_GCOV_LINE"` (compile+link mandatory; links libgcov; verifies `gcov_infos`/`__gcov_init`/`gcov_run_ctors`/`gcov_line_dump_to_serial` and capture/bits compile+link; `CONFIG_COVERAGE` variant separately per above).
    - Compile+link proof is mandatory for all four config combinations and all arches; executing `logging_debug` inside a config-variant builddir is best-effort only because the Meson coverage/profiling run_targets in `tests/meson.build` are placeholder `exit 2` stubs (no runnable coverage gate exists). UART byte-identity is established by code inspection of the verbatim inactive-capture branch + `logging_debug` green (and the QE exact-frame parse once landed), not by a pre/post UART byte-diff gate.
  - Expected-count hygiene: dev adds no tests, so `test_expected_counts.hpp` must not change in dev diff; QE updates it if new tests are added on `testbed`.

## SIL 3 / SAFETY RISKS
- [S1] Stale capture buffer pointer: if a test returns/fails while capture is armed, a later shutdown flush could write through a caller stack pointer that is no longer valid (memory corruption). — Mitigation: one-shot consume/disarm at every dump entry/exit (even when gate-skipped), `capture_end()` clears pointer+capacity while retaining length, `snapshot_reset()` clears state; QE test_isolate follow-up calls `snapshot_reset()` in `snapshot_restore()`, and QE test shape uses cleanup-before-assert/capture_end before assertions; do not merge QE tests without the reset wiring.
- [S1] UART wire contract divergence in coverage/profiling/shutdown paths: refactoring `serial_put`/`gcda_put` or status extraction could change emitted bytes/checksum and corrupt host coverage reports. — Mitigation: UART branch identical when capture is inactive (same poll loops/order, no extra port I/O; byte-identity established by inspection plus `logging_debug` green — no runnable pre/post UART byte-diff or host coverage-parser gate exists, acknowledged); wire checksum captured as the exact value written with `serial_put_u32(checksum, checksum)` (FUNC) and the payload sum (GCDA); no changes to `tools/coverage_report.py`/`tools/gcov_line_report.py`; capture-active path asserted via `capture_length() == status.byte_count` plus exact parsed frame (raw COM1 bypasses `Serial::write`, so `Serial::write_count()` is not used as evidence).
- [S2] Concurrent mask access: `__cyg_profile_func_enter` can run in IRQ context while a test task calls `gcov_instrument()`. — Mitigation: all mask reads/writes use relaxed atomics (`__atomic_load_n`/`__atomic_fetch_or`/`__atomic_fetch_and`, plus `__atomic_store_n` in `snapshot_reset()`), never plain accesses (§11.6); capture/status documented single-context and never touched by ISR paths.
- [S2] Config/arch link gaps: `gcov_line_dump_to_serial()`/`gcov_run_ctors()` currently have no definitions outside `x86_64 && CONFIG_GCOV_LINE`; `CONFIG_GCOV_LINE` on non-x86 or caller references could fail link. — Mitigation: add no-op stubs in both missing branches (non-x86 and x86-without-`CONFIG_GCOV_LINE`), keep all `GcovHandler` methods compiled unconditionally, and verify all four config combinations plus three arches build/link.
- [S2] Default-mask regression: clearing a bit in a config could silently disable coverage dumps and produce empty host reports. — Mitigation: default mask equals `supported_instrument_mask()` at construction and after `snapshot_reset()`; bit gates default pass-through; verify `gcov_handler_initialized` semantics and run `logging_debug` across debug/release/config variants.
- [S2] Capture overflow ambiguity: a too-small buffer could truncate silently if overflow were ignored. — Mitigation: full buffer returns false and follows the existing fail-closed abort path; status reports `ok/aborted/byte_count`; no partial frame is reported `ok`; QE test asserts both success and abort contracts.
- [S3] Instrumentation recursion/overhead: new helpers on the function-entry hook path could be instrumented in profiling/coverage builds. — Mitigation: all helpers live in `src/kernel/gcov/gcov_handler.cpp` (excluded from `-finstrument-functions`), definitions carry existing `no_instrument_function` / `no_profile_instrument_function` attributes; singleton is constant-initialized via `constexpr` ctor (no dynamic-init guard); no allocation, bounded loops, mitigates RT-path rule.
- [S3] Localization/state hygiene: new file-static capture/status state must not leak across tests or grow BSS. — Mitigation: TU-local statics, tiny fixed size, `snapshot_reset()` hook documented; no ResourceTracker/type additions needed (no kernel resource object allocated).
- [S3] Debug/release divergence: status/capture logic unconditionally compiled; no `CONFIG_DEBUG` conditionals added; verify both build types build and `logging_debug` passes.

## OPEN QUESTIONS
- none (process note: retrieval — graphify `query_graph`/"gcov flush serial capture gcov_handler GcovHandler instrument bitmask" and `shortest_path` gcov_flush_to_serial→serial capture used to map gcov_handler/meson/test-registry boundaries; obsidian vault `jarvis` `obsidian_search_vault` "gcov coverage" returned 0 matches, so repo `docs/specs/coverage.md` is authoritative; graph relationships were used for call sites, current file text for exact line-level plan).
