#!/usr/bin/env python3
"""Per-prefix test-history writer (issue #170; per-prefix layout 2026-11-29).

Usage:
    python3 tools/meson/test_history.py <history-file|auto[:<class-hint>]> "<row...>"

<row> is the AGENTS.md-format row:
    <YYYY-MM-DD HH:MM:SS> <test-class> PASSED: <n> FAILED: <n> TIME: <t>[ STATUS: ...]

Resolution:
- Explicit path: append there, no trim (scratch files, concurrency test).
- "auto" or "auto:<hint>": derive src/kernel/test/<prefix>-testhistory.txt
  from the row's test-class (hint = fallback), append under a mkdir lock
  co-located with the target file, then trim that exact class to its last
  5 rows. Never hand-edit history files around it.
"""

import os
import sys
import time
from collections import defaultdict
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
HISTORY_DIR = REPO / "src" / "kernel" / "test"

STALE_AFTER_SECONDS = 300
KEEP_PER_CLASS = 5


def prefix_for(test_class: str) -> str:
    """Prefix = class name up to the first '_' or '-' (whole name if none)."""
    for pos, ch in enumerate(test_class):
        if ch == "_" or ch == "-":
            return test_class[:pos] or test_class
    return test_class


def class_of(row: str):
    """Extract the test-class (3rd whitespace field); None when not a row."""
    parts = row.split()
    if len(parts) < 3:
        return None
    cls = parts[2]
    if not cls or "=" in cls:
        return None
    return cls


def history_path_for(test_class: str) -> Path:
    """Canonical per-prefix history file for a test class."""
    return HISTORY_DIR / ("%s-testhistory.txt" % prefix_for(test_class))


def resolve(history_arg: str, row: str) -> Path:
    """Map the <history-file|auto...> argument to a concrete path."""
    if history_arg == "auto":
        cls = class_of(row) or "misc"
        return history_path_for(cls)
    if history_arg.startswith("auto:"):
        hint = history_arg[5:]
        cls = class_of(row) or hint or "misc"
        return history_path_for(cls)
    return Path(history_arg)


def _acquire(directory: Path, timeout_secs: int = 60):
    """Spin on atomic mkdir until the lock is ours or stale."""
    deadline = time.monotonic() + timeout_secs
    while True:
        try:
            directory.mkdir(parents=False, exist_ok=False)
            return
        except FileExistsError:
            try:
                age = time.time() - directory.stat().st_mtime
            except FileNotFoundError:
                continue
            if age > STALE_AFTER_SECONDS:
                try:
                    directory.rmdir()
                except OSError:
                    pass
            if time.monotonic() > deadline:
                raise TimeoutError("history lock wedged: %s" % directory)
            time.sleep(0.05)


def _trim_to_last_five(path: Path):
    """Keep only the last KEEP_PER_CLASS rows per exact test class.

    Runs under the file's mkdir lock. Unparseable lines are preserved
    verbatim (never drop evidence we do not understand).
    """
    try:
        text = path.read_text(encoding="utf-8")
    except FileNotFoundError:
        return
    lines = text.splitlines()
    keep_idx = set()
    seen = defaultdict(list)
    for pos, line in enumerate(lines):
        if not line.strip():
            keep_idx.add(pos)
            continue
        cls = class_of(line)
        if cls is None:
            keep_idx.add(pos)
            continue
        seen[cls].append(pos)
    for positions in seen.values():
        for pos in positions[-KEEP_PER_CLASS:]:
            keep_idx.add(pos)
    if len(keep_idx) == len(lines):
        return
    trimmed = "\n".join(lines[pos] for pos in sorted(keep_idx))
    path.write_text(trimmed + "\n" if trimmed else "", encoding="utf-8")


def append_row(history_arg: str, row: str):
    """Append one row (no trailing newline required) atomically."""
    path = resolve(history_arg, row)
    if path.parent != Path("."):
        try:
            path.parent.mkdir(parents=True, exist_ok=True)
        except OSError:
            pass
    lock = path.parent / (path.name + ".lock")
    _acquire(lock)
    try:
        with open(path, "a", encoding="utf-8") as handle:
            handle.write(row if row.endswith("\n") else row + "\n")
        if path.name.endswith("-testhistory.txt"):
            _trim_to_last_five(path)
    finally:
        try:
            lock.rmdir()
        except OSError:
            pass


def main():
    """CLI: append one row to the resolved history file."""
    if len(sys.argv) != 3:
        print("usage: test_history.py <history-file|auto[:class]> <row>")
        return 2
    try:
        append_row(sys.argv[1], sys.argv[2])
    except (TimeoutError, OSError) as exc:
        print("history append FAILED: %s" % exc)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
