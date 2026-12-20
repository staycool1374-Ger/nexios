# Dynamic Test Coverage

> Status: **Phase B implemented** (function-level, 2026-09-06, issue #122).
> Phase A (line/branch level via real gcov) implemented 2026-09-14,
> issue #147 (single-class, cross-class merge, lcov HTML, BRDA column).

## 1. Why

Static guessing cannot tell which kernel code the test suite actually
executes.  NexIOS measures it dynamically: an instrumented kernel records
every function that is *entered* during a real QEMU boot of a real test
class; the host unions the per-class results and reports coverage per
subsystem.

## 2. How to run

```sh
meson setup build/meson-x86_64-cov --cross-file cross/x86_64-elf.txt -Darch=x86_64 -Dprofile_mode=coverage_func  # instrumented builddir, x86_64 only
meson compile coverage-build -C build/meson-x86_64-cov                 # build the instrumented kernel once
python3 tools/meson/qemu_test.py --arch x86_64 --build debug --class safe --builddir build/meson-x86_64-cov  # boot one class, capture its dump
meson compile coverage -C build/meson-x86_64-cov                      # run COVERAGE_CLASSES + report
```

Artifacts (under the coverage builddir, e.g. `build/meson-x86_64-cov/`):

| Path | Content |
|---|---|
| `<cov>/coverage/<class>/serial.raw` | serial capture of one class run |
| `<cov>/coverage/<class>/kernel.elf` | ELF of that run (addresses shift per relink) |
| `<cov>/coverage/report.md` | per-area / per-file tables, 0 % files |
| `<cov>/coverage/report.html` | same data as HTML |

Tunables: `COVERAGE_CLASSES`, `COVERAGE_MAX_FUNCS` (default 16384),
`COVERAGE_TIMEOUT` (default 300 s), `COVERAGE_EXCLUDES`.

Build flags (`COVERAGE_FLAGS`, x86_64 only):

```
-g -Og -fno-inline -fno-inline-functions -fno-omit-frame-pointer
-DCONFIG_DEBUG -DCONFIG_COVERAGE
-DCONFIG_COVERAGE_MAX_FUNCS=<n>
-finstrument-functions
-finstrument-functions-exclude-file-list=src/kernel/gcov/,gcov_handler.cpp
```

No `-flto`: LTO renumbers and inlines functions and would break
address → symbol attribution.

## 3. Kernel side (`src/kernel/gcov/gcov_handler.cpp`)

`__cyg_profile_func_enter()` registers the entered function in a bounded
open-addressing table (`MAX_FUNCS` entries, `2 × MAX_FUNCS` slots, linear
probe bound 32) — O(1), no allocation, no locks, safe in IRQ context.
Registration *is* the coverage signal; a function appears in the dump if and
only if it was entered.

Table-full or probe exhaustion is **fail-closed**: the entry is dropped and
counted (`dropped_funcs`), never mis-attributed to another index.  The host
tool refuses to merge a run with `dropped > 0`.

Dump frame (little-endian, emitted by `gcov_flush_to_serial()` from
`shutdown_kernel()` **before** the ACPI sleep write, with interrupts
disabled):

```
"\n@@COVBEGIN@@\n"
"FUNC"  u32 count
count × (u64 addr, u8 called)      // called == 1 (wire compatibility)
"STAT"  u32 registered  u32 dropped  u32 checksum
"END!"
"\n@@COVEND@@\n"
```

`checksum` is the wrapping u32 sum of the count, entry, registered and
dropped bytes.  A stalled UART emits `@@COVABORT@@` instead of the end
sentinel; the host rejects such a capture.  All serial polls are bounded.

### 3.1 Test seam (issue #717)

`kernel::GcovHandler` (singleton, no allocation) owns the instrumentation
bitmask and the serial-capture/status seam:

| Bit | Consumed by | Supported in |
|---|---|---|
| `INSTRUMENT_FUNCTION_ENTRY` | `__cyg_profile_func_enter` | every build |
| `INSTRUMENT_SERIAL_DUMP` | `gcov_flush_to_serial` | x86_64 |
| `INSTRUMENT_GCDA_REGISTER` | `__gcov_init`, `gcov_run_ctors` | x86_64 + `CONFIG_GCOV_LINE` |
| `INSTRUMENT_GCDA_DUMP` | `gcov_line_dump_to_serial` | x86_64 + `CONFIG_GCOV_LINE` |

The default mask equals `supported_instrument_mask()` (all compiled paths
enabled), so existing callers are unaffected.  `gcov_instrument(mask,
enabled)` / `gcov_instrument_mask()` are the free-function wrappers; bits
outside the supported mask are ignored.  All mask accesses are relaxed
atomics (the entry hook can run in IRQ context).

Capture: `capture_begin(buffer, size)` arms a one-shot capture of the next
serial coverage dump (FUNC or GCDA); it disarms on a null buffer OR zero
size.  While armed the dump performs **no COM1 port I/O** - bytes go into
the buffer - and the capture is always consumed on dump exit, even when a
gate bit skips the body.  A full buffer is a stalled sink: the dump takes
its existing abort path (`@@COVABORT@@` / `@@GCDAABORT@@`).  `capture_end()`
disarms (pointer/capacity cleared) and `capture_length()` keeps the last
captured byte count.  Capture and status are single-context test state -
never touched from an ISR, never reentrant.

Status: `last_func_flush_status()` / `last_gcda_flush_status()` return a
`GcovFlushStatus`.  `attempted`/`ok`/`aborted`/`captured`/`byte_count` are
always meaningful; `checksum` (the wire STAT checksum field), `registered`
and `dropped` are authoritative **iff `ok`** (an aborted frame has a
partial checksum by construction; the GCDA `ctors_seen`/`ctors_invoked`
STAT fields are wire-only and not mirrored in the struct).
`snapshot_reset()` restores the default mask, disarms the capture and
clears both statuses (test isolation / cleanup).

The wire format above is unchanged, and uncaptured output is byte-identical.

## 4. Host side (`tools/coverage_report.py`)

1. Parse every `serial.raw`, validate both sentinels and the checksum.
2. Resolve executed addresses against that class' own ELF (`nm`).
3. Union the results by *(source file, function name)* — relinking shifts
   addresses, so names are the stable identity. Itanium ABI duplicate
   variants are collapsed before unioning: C1/C2 constructors count as one
   entry (C1), D0/D1/D2 destructors as one (D1). The base-object/deleting
   twins are never entered for classes that are never used as bases
   (e.g. `CheckedPtr<T>`), so counting them would inflate the denominator
   with permanently uncoverable entries (issue #142).
4. Build the universe of functions with `nm` and attribute every function to
   a source file with a single batched `addr2line` call per class.
5. Report per area (`src/kernel/<area>`, `src/lib`, …), per file, worst
   first, plus the largest absolute gaps and the list of 0 % files.

Test code (`src/kernel/test/**`) is reported separately and excluded from
the headline kernel figure.  `src/kernel/gcov/**` is deliberately excluded
from instrumentation, so it always shows 0 %.

`src/lib/fdt/*` is scoped out of the denominator on x86 (issue #183): the
FDT library is reachable only through the AARCH64/RISCV64 boot-DTB
consumer (`kernel.cpp`), so its functions are permanently uncoverable on
x86 test boots, which never carry a DTB.  The exclusion is report-side
only (`tools/coverage_report.py` `COVERAGE_SCOPED_OUT`,
`tools/gcov_line_report.py` source filter + lcov `--exclude`) —
instrumentation is kept, so raw dumps still record entries.  The library
is measured instead by the boot-independent static-blob `lib_fdt_*` unit
tests (`basic_lib` class).  The live boot-DTB handoff on non-x86 arches is
gated separately: `aarch64_boot_dtb_pointer` takes its DTB-present branch
once ARM bring-up (#28) provides a real DTB at boot.

## 5. Known limitations (Phase B)

- Function granularity only — no line, branch or call-count data.
- Instrumented runs use deeper stacks (`CONFIG_COVERAGE` doubles the stack
  tiers); timing-sensitive classes (`*_hrt`, `wcet*`, `*latency*`,
  `bench_*`) are excluded from the default class list.
- Assembly stubs, ISR entry paths and the boot loader are not attributed.
- `meson compile coverage-build` wipes and rebuilds the coverage builddir,
  which removes **previous captures**.

## 6. Phase A (implemented, issue #147)

Single-class line coverage works end to end (`meson setup` with
`-Dprofile_mode=coverage_line`, `meson compile coverage-build`,
`python3 tools/meson/qemu_test.py --arch x86_64 --class <c> --builddir <cov-builddir>`, `python3
tools/gcov_line_report.py --dir <cov-builddir>/coverage --out <cov-builddir>/coverage`):
framed+checksummed dump over COM1, host reconstruction next to the
`.gcno`s, `x86_64-elf-gcov` text parse as the authoritative numbers
(`line-report.md`), plus `lcov`/`genhtml` best-effort HTML.

Cross-class merge works with plain `x86_64-elf-gcov-tool merge` — NO
gcfn record needed (verified: identical basenames merge with exact
counter sums).  The earlier Skip-all was a tool quirk, not a stream
defect: gcov-tool 16.1 only processes TOP-LEVEL `*.gcda` files and
silently Skips anything in subdirectories.  Since per-class trees
mirror repo-relative paths (`build/...`), `merge_dirs()` folds each
relative leaf directory separately into a mirrored output tree
(per-file counter summation makes leaf folding byte-equivalent to a
recursive merge).  An empty merge is an ERROR (fail-loud fallback to
the first class).

lcov 2.4 vs gcov 16.1 end-line skew is handled with
`--ignore-errors mismatch,empty,source,path,inconsistent,unused`
(capture) and `--ignore-errors source,inconsistent` (genhtml); no
wrapper script needed.  `line-report.md` stays authoritative.

Branch coverage: `summarise_with_gcov()` runs `gcov -b` and reports a
`BrCoverage` column alongside lines (additive; line semantics
unchanged).
