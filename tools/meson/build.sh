#!/bin/sh
# Meson build entry point (issue #170 Phase 6): `make build` equivalent.
#
# Usage: tools/meson/build.sh [builddir] [--help]
#   - Runs tools/validate_style.py first (Errors>0 fails the gate; warnings pass).
#   - Wipes + reconfigures the builddir on .lto-mode/buildtype mismatch
#     (A2: never link mixed LTO objects; same rule as qemu_test.py).
#   - Then `meson compile` (which regenerates the backend if needed).
# With --help, prints the target table (mirrors `make help` scope).

set -u

ROOT="$(dirname "$0")/../.."
BUILD_DIR="${1:-build/meson-x86_64}"
if [ "${1:-}" = "--help" ] || [ "${2:-}" = "--help" ]; then
    cat <<'EOF'
NexIOS Meson build (issue #170). Canonical commands:
  meson setup build/meson-<arch> --cross-file cross/<arch>-elf.txt -Darch=<arch>
  tools/meson/build.sh [builddir]                 # style gate + compile (this script)
  meson compile -C <builddir> [target]            # rebuild (all targets incl. ISO, registry)
  meson test -C <builddir> --suite <arch>-debug   # QEMU suites (26 classes, use --no-rebuild after warm build)
  meson test -C <builddir> --suite host           # host parity tests (flags, registry, counts, policy, verdicts)
  meson test -C <builddir> --suite host test_flag_parity   # single host test
  meson test -C <builddir> 'qemu/x86_64/debug/<class>'     # single QEMU class
  meson configure <builddir> -Dtest_class=<class> # switch baked class (relinks on next build)
  meson configure <builddir> -Db_lto=false         # NO_LTO variant (full rebuild, never mix)
  python3 tools/meson/qemu_test.py --arch A --build B --class C   # single class, explicit
  python3 tools/meson/qemu_test.py --arch A --build B --dump-counts  # TCOUNT dump
  python3 tools/meson/gdb_run.py debug-test ...    # GDB panic surveillance (NO_LTO twin builddir)
EOF
    exit 0
fi

ARCH_GUESS="$(basename "$BUILD_DIR" | sed 's/^meson-//; s/-nolto$//; s/-release$//')"
echo "  BUILD  $BUILD_DIR"
if ! python3 "$ROOT/tools/validate_style.py" --quiet; then
    echo "STYLE GATE FAILED (Errors > 0)" >&2
    exit 1
fi
# Scheduler lock-discipline gate (issue #722, INV-SCHED-LOCK-BOUND): a new
# forbidden/unannotated call under SchedulerLockGuard fails the build.
# Baseline: audits/sched-lock-baseline-722.txt (tools/sched_lock_scan.py).
if ! python3 "$ROOT/tools/sched_lock_scan.py" --root "$ROOT" --gate \
        --baseline "$ROOT/audits/sched-lock-baseline-722.txt" >/dev/null; then
    echo "SCHED-LOCK GATE FAILED (new violation under SchedulerLockGuard)" >&2
    python3 "$ROOT/tools/sched_lock_scan.py" --root "$ROOT" --gate \
        --baseline "$ROOT/audits/sched-lock-baseline-722.txt" >&2 || true
    exit 1
fi
# Production footprint gate (#476 S5-A): all production source extensions
# under src/kernel (excluding test), src/services and src/programs are pinned
# in the baseline-anchored manifest with per-file/total ceilings and a legacy
# identity content scan. Fail closed on .inl/.inc absorption, forbidden dirs,
# manifest drift or ceiling overrun.
if ! python3 "$ROOT/tools/meson/check_footprint.py" --root "$ROOT" \
        --manifest "$ROOT/tools/meson/footprint-manifest.txt"; then
    echo "FOOTPRINT GATE FAILED (#476 S5-A production closure)" >&2
    exit 1
fi
MESON_BIN="$(command -v meson || true)"
if [ -z "$MESON_BIN" ]; then
    echo "ERROR: meson not found (pip install 'meson==1.12.0')" >&2
    exit 1
fi
if [ ! -f "$BUILD_DIR/build.ninja" ]; then
    echo "ERROR: $BUILD_DIR not configured (meson setup first)" >&2
    exit 1
fi
MODE_MARKER="$BUILD_DIR/.lto-mode-$ARCH_GUESS"
if [ -f "$MODE_MARKER" ]; then
    WANT_LTO="on"
    if "$MESON_BIN" introspect "$BUILD_DIR" --buildoptions 2>/dev/null | grep -q '"name": "b_lto"[^}]*"value": false'; then
        WANT_LTO="off"
    fi
    if ! grep -q "^lto=$WANT_LTO " "$MODE_MARKER" 2>/dev/null; then
        echo "[HOST] .lto-mode mismatch — wiping $BUILD_DIR and reconfiguring"
        rm -rf "$BUILD_DIR"
        echo "ERROR: wiped stale builddir; re-run meson setup, then $0" >&2
        exit 2
    fi
fi
# Test-TU drift self-heal (issue #657): test sources are discovered at
# configure time, so a builddir configured before a test TU landed
# links a stale set (undefined register_*_tests). Reconfigure once on
# drift, fail loud if it persists. Never wipe here — the LTO marker
# above stays the only wipe trigger.
DRIFT_OUT="$(python3 "$ROOT/tools/meson/test_tu_drift.py" "$BUILD_DIR" 2>&1)"
DRIFT_RC=$?
if [ "$DRIFT_RC" -eq 3 ]; then
    echo "[HOST] test TU set drift ($BUILD_DIR): reconfiguring"
    echo "$DRIFT_OUT" | head -n 11
    "$MESON_BIN" setup "$BUILD_DIR" --reconfigure
    DRIFT_OUT2="$(python3 "$ROOT/tools/meson/test_tu_drift.py" "$BUILD_DIR" 2>&1)"
    if [ $? -ne 0 ]; then
        echo "[HOST] test TU drift persists after reconfigure:" >&2
        echo "$DRIFT_OUT2" | head -n 11 >&2
        echo "Remedy: meson setup $BUILD_DIR --reconfigure, then $0" >&2
        exit 3
    fi
elif [ "$DRIFT_RC" -ne 0 ]; then
    echo "$DRIFT_OUT" >&2
    exit "$DRIFT_RC"
fi
"$MESON_BIN" compile -C "$BUILD_DIR"
COMPILE_RC=$?
if [ "$COMPILE_RC" -ne 0 ]; then
    exit "$COMPILE_RC"
fi
# Kernel FP-freedom tripwire (issue #661, INV-GATE-LIVE): the linked image
# must contain no FP/SIMD outside the save/restore primitives. Runs
# post-link on every build (all arches, all builddirs — the flag is
# arch-gated but the gate is universal). Fail-closed: any gate failure
# fails the build. riscv64 rides --mode fail (premise evidenced clean
# pre-change); a firing gate flips it to warn + a scoped follow-up.
case "$ARCH_GUESS" in
    x86_64*) GATE_ARCH=x86_64 ;;
    aarch64*) GATE_ARCH=aarch64 ;;
    riscv64*) GATE_ARCH=riscv64 ;;
    *) GATE_ARCH="" ;;
esac
if [ -n "$GATE_ARCH" ]; then
    python3 "$ROOT/tools/meson/check_no_kernel_fp.py" \
        --objects-dir "$BUILD_DIR" --arch "$GATE_ARCH" --mode fail
    GATE_RC=$?
    if [ "$GATE_RC" -ne 0 ]; then
        echo "[HOST] kernel FP-freedom gate FAILED ($GATE_ARCH rc=$GATE_RC)" >&2
        exit "$GATE_RC"
    fi
fi
exit 0
