#!/usr/bin/env python3
"""Test-TU drift probe (issue #657).

Usage:
    python3 tools/meson/test_tu_drift.py <builddir>

Compares the on-disk test TU set (src/kernel/test/*.cpp minus the five
FPU/SSE exclusions in src/meson.build:20-41) against the frozen
configure-time discovery (<builddir>/src/.test-file-list-<arch>).
A builddir configured before a test TU landed keeps compiling the old
set and fails at link with an undefined register_*_tests symbol — the
#657 shape. No side effects, no meson invocation, no exit contract on
the helpers (the CLI exits 0 clean / 3 drifted).
"""

import sys
from pathlib import Path

# Must match src/meson.build:20-41 exactly (single source of truth for
# the meson-side discovery; test_source_set.py carries its own
# make-vs-meson copy for a different comparison).
FPU_EXCLUDED = {
    "test_fpu.cpp",
    "test_fpu_clone.cpp",
    "test_fpu_multi.cpp",
    "test_fpu_sse.cpp",
    "test_fpu_xmm_all.cpp",
}

REPO = Path(__file__).resolve().parent.parent.parent


def on_disk_tus(repo=REPO):
    """Sorted absolute paths of the test TUs meson would discover."""
    test_dir = Path(repo) / "src" / "kernel" / "test"
    return sorted(
        str(p) for p in test_dir.glob("*.cpp")
        if p.name not in FPU_EXCLUDED
    )


def configured_tus(builddir):
    """Frozen TU list, or None when the builddir has no frozen list yet."""
    matches = sorted(Path(builddir).glob("src/.test-file-list-*"))
    if not matches:
        return None
    return sorted(
        line.strip() for line in matches[0].read_text(
            encoding="utf-8").splitlines()
        if line.strip()
    )


def drift(builddir, repo=REPO):
    """Return (missing, extra), both sorted.

    missing = on disk but not configured (the #657 link-break shape);
    extra = configured but deleted from disk. (None, []) when the
    builddir has no frozen list (fresh dir: setup writes it).
    """
    configured = configured_tus(builddir)
    if configured is None:
        return None, []
    disk = on_disk_tus(repo)
    disk_set = set(disk)
    conf_set = set(configured)
    return sorted(disk_set - conf_set), sorted(conf_set - disk_set)


def main(argv):
    """CLI: print drift, exit 0 clean / 3 drifted / 2 unusable."""
    if len(argv) != 2:
        print("usage: test_tu_drift.py <builddir>")
        return 2
    missing, extra = drift(argv[1])
    if missing is None:
        print("test TU drift: no frozen list (fresh builddir)")
        return 0
    if not missing and not extra:
        print("test TU drift: none")
        return 0
    print("test TU drift: %d missing, %d extra"
          % (len(missing), len(extra)))
    for name in (missing + extra)[:10]:
        print("  %s" % name)
    return 3


if __name__ == "__main__":
    sys.exit(main(sys.argv))
