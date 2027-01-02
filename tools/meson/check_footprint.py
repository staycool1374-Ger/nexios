#!/usr/bin/env python3
"""Production kernel footprint gate for #476 S5-A.

This gate makes the legacy-directory closure real: it counts ALL production
source extensions under src/kernel (excluding src/kernel/test), src/services
and src/programs, rejects any .inl/.inc absorption, pins the exact manifest
of expected production files (anchored at the c461e514f baseline), and
enforces absolute per-file/total line ceilings plus a content scan for legacy
engine/driver/terminal identities.

Run:
  python3 tools/meson/check_footprint.py --root . \
      --manifest tools/meson/footprint-manifest.txt
"""
from __future__ import annotations

import argparse
import os
import re
import sys
from pathlib import Path

EXTS = {".cpp", ".cc", ".cxx", ".hpp", ".h", ".inl", ".inc", ".S", ".asm"}
ROOT_DIRS = ("src/kernel", "src/services", "src/programs")
FORBIDDEN_DIRS = (
    "src/kernel/vfs",
    "src/kernel/driver",
    "src/kernel/term",
    "src/kernel/console",
    "src/services/terminal",
    "src/programs/demo",
)

# Pinned contract (see audits/plan-476-S5-A.md).
# 501 pinned S5-A manifest files plus 5 #770 dedicated *_path.hpp
# registries (baseline-0 rows); legacy 573-73 arithmetic was already off by
# one against the anchored manifest and is kept for historical context.
BASELINE_FILES = 573
BASELINE_LINES = 168480
DELETED_FILES = 73
DELETED_LINES = 22749
POST_DELETION_FILES = 509
POST_DELETION_LINES = 145731
ALLOWANCE_LINES = 9973
TOTAL_CEILING = 155704
CANONICAL_CPP = 157
EXPECTED_DELTAS = {
    "src/kernel/ipc/ipc.cpp": 5800,
    "src/kernel/ipc/pd_registry.cpp": 450,
    "src/kernel/cap/cap.cpp": 450,
    "src/kernel/proc/proc_svc.cpp": 1150,
    "src/kernel/task/boot_sdf.cpp": 300,
    "src/kernel/log/console_tx.cpp": 200,
    "src/kernel/arch/boot_discovery.cpp": 350,
    # #811 B1 — named deltas (+525)
    "src/kernel/cap/cap_types.hpp": 4,
    "src/kernel/memory/mem_mgr_return.cpp": 353,
    "src/kernel/memory/mem_mgr_return.hpp": 77,
    "src/kernel/nexios_config.h": 41,
    "src/kernel/syscall/syscall.hpp": 8,
    "src/kernel/syscall/syscall_handlers_sync.cpp": 36,
    "src/kernel/syscall/syscall_handlers_untyped.cpp": 68,
    "src/kernel/task/boot_sdf.hpp": 15,
    "src/kernel/task/scheduler_terminate.cpp": 7,
    "src/kernel/task/taskdefs.cpp": 14,
}
OTHER_POOL_CEILING = 650

# Explicit retained-client symbol allowlist: these identifiers may live in the
# named S4 homes; the legacy identities below are never allowed.
RETAINED_HOMES = {
    "src/kernel/ipc/ipc.cpp",
    "src/kernel/ipc/pd_registry.cpp",
    "src/kernel/cap/cap.cpp",
    "src/kernel/proc/proc_svc.cpp",
}
RETAINED_SYMBOLS = re.compile(
    r"(?:\bvfs_srv_[A-Za-z0-9_]*\b|\bvfs_client::[A-Za-z0-9_]+"
    r"|\bvfs_channel_client::[A-Za-z0-9_]+|\bvfs_route::[A-Za-z0-9_]+"
    r"|\bvfs_chan::[A-Za-z0-9_]+|\bblock_srv::[A-Za-z0-9_]+"
    r"|\bprocfs_srv::[A-Za-z0-9_]+|\bdriver_client::[A-Za-z0-9_]+"
    r"|\biocd::[A-Za-z0-9_]+|\bprocfs_render_path\b"
    r"|\bprocfs_lookup\b|\bprocfs_readdir\b|\bfd_[A-Za-z0-9_]+\b)"
)

# Retained boot discovery home (#476 S5-A r6/r7): read-only fw_cfg probe
# names are allowed only in the discovery TU and its declarations header.
RETAINED_DISCOVERY_FILES = {
    "src/kernel/arch/boot_discovery.cpp",
    "src/kernel/arch/hal/fw_cfg.hpp",
}
RETAINED_DISCOVERY_SYMBOLS = {
    "fw_cfg_probe",
    "fw_cfg_find_file",
    "fw_cfg_virt",
    "fw_cfg_be16",
    "fw_cfg_be32",
    "fw_cfg_be64",
}
FW_CFG_TOKEN = re.compile(r"\bfw_cfg_[A-Za-z0-9_]*\b")

# Forbidden legacy identities (renamed variants included).
LEGACY_IDENTITIES = [
    (re.compile(r"\bfw_cfg_dma_"), "fw_cfg_dma_"),
    (re.compile(r"\bvirtio_map_mmio\b"), "virtio_map_mmio"),
    (re.compile(r"\bVnodeOps\b"), "VnodeOps"),
    (re.compile(r"\bVnode::"), "Vnode::"),
    (re.compile(r"\bstruct\s+Vnode\b"), "struct Vnode"),
    (re.compile(r"\bTerminal::"), "Terminal::"),
    (re.compile(r"\bFramebuffer::"), "Framebuffer::"),
    (re.compile(r"\bDriverRegistry::"), "DriverRegistry::"),
    (re.compile(r"\burc::emit\b"), "urc::emit"),
    (re.compile(r"\bterm_srv_"), "term_srv_"),
    (re.compile(r"\bfat32_mount\b"), "fat32_mount"),
    (re.compile(r"\bfat32fs\b"), "fat32fs"),
    (re.compile(r"\bahci_"), "ahci_"),
    (re.compile(r"\bata_pio_"), "ata_pio_"),
    (re.compile(r"\bvirtio_blk_"), "virtio_blk_"),
    (re.compile(r"\bvirtio_net_"), "virtio_net_"),
    (re.compile(r"\bvirtio_gpu_"), "virtio_gpu_"),
    (re.compile(r"\bramfb_"), "ramfb_"),
    (re.compile(r"\bfw_cfg_"), "fw_cfg_"),
    (re.compile(r"\bfb_backing_"), "fb_backing_"),
    (re.compile(r"\bvfs_backend_io::"), "vfs_backend_io::"),
    (re.compile(r"\blocal_resolve\b"), "local_resolve"),
]


def count_lines(path: Path) -> int:
    return path.read_bytes().count(b"\n")


def strip_comments(text: str) -> str:
    """Remove // and /* */ comments while keeping line numbering."""
    out: list[str] = []
    i = 0
    n = len(text)
    in_line = False
    in_block = False
    in_str: str | None = None
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if in_line:
            if c == "\n":
                in_line = False
                out.append(c)
            else:
                out.append(" ")
            i += 1
            continue
        if in_block:
            if c == "*" and nxt == "/":
                in_block = False
                out.append("  ")
                i += 2
            else:
                out.append("\n" if c == "\n" else " ")
                i += 1
            continue
        if in_str is not None:
            out.append(c)
            if c == "\\":
                if i + 1 < n:
                    out.append(nxt)
                    i += 2
                    continue
            elif c == in_str:
                in_str = None
            i += 1
            continue
        if c == "/" and nxt == "/":
            in_line = True
            out.append("  ")
            i += 2
            continue
        if c == "/" and nxt == "*":
            in_block = True
            out.append("  ")
            i += 2
            continue
        if c in ('"', "'"):
            in_str = c
        out.append(c)
        i += 1
    return "".join(out)


def scan_production(root: Path) -> dict[str, int]:
    found: dict[str, int] = {}
    for base in ROOT_DIRS:
        bpath = root / base
        if not bpath.exists():
            continue
        for dirpath, _dirs, files in os.walk(bpath):
            rel_dir = Path(dirpath).relative_to(root).as_posix()
            if rel_dir == "src/kernel/test" or rel_dir.startswith(
                "src/kernel/test/"
            ):
                continue
            for f in files:
                if Path(f).suffix in EXTS:
                    rel = (Path(rel_dir) / f).as_posix()
                    found[rel] = count_lines(root / rel)
    return found


def load_manifest(manifest: Path) -> tuple[dict[str, tuple[int, int, int]], list[str]]:
    errors: list[str] = []
    entries: dict[str, tuple[int, int, int]] = {}
    if not manifest.exists():
        return entries, [f"manifest missing: {manifest}"]
    for lineno, raw in enumerate(
        manifest.read_text(encoding="utf-8").splitlines(), 1
    ):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split()
        if len(parts) != 4:
            errors.append(f"manifest:{lineno}: malformed row: {raw!r}")
            continue
        path = parts[0]
        try:
            baseline, delta, ceiling = (
                int(parts[1]),
                int(parts[2]),
                int(parts[3]),
            )
        except ValueError:
            errors.append(f"manifest:{lineno}: non-integer counts: {raw!r}")
            continue
        if path in entries:
            errors.append(f"manifest:{lineno}: duplicate path {path}")
            continue
        if baseline < 0 or delta < 0 or ceiling != baseline + delta:
            errors.append(
                f"manifest:{lineno}: bad arithmetic {path}: "
                f"{baseline}+{delta}!={ceiling}"
            )
        entries[path] = (baseline, delta, ceiling)
    return entries, errors


def check_manifest_pins(entries: dict[str, tuple[int, int, int]]) -> list[str]:
    errors: list[str] = []
    if len(entries) != POST_DELETION_FILES:
        errors.append(
            f"manifest has {len(entries)} files, expected {POST_DELETION_FILES}"
        )
    baseline_lines = sum(v[0] for v in entries.values())
    delta_lines = sum(v[1] for v in entries.values())
    ceiling_lines = sum(v[2] for v in entries.values())
    if baseline_lines != POST_DELETION_LINES:
        errors.append(
            f"manifest baseline lines {baseline_lines}, "
            f"expected {POST_DELETION_LINES}"
        )
    if delta_lines != ALLOWANCE_LINES:
        errors.append(
            f"manifest delta lines {delta_lines}, expected {ALLOWANCE_LINES}"
        )
    if ceiling_lines != TOTAL_CEILING:
        errors.append(
            f"manifest ceiling lines {ceiling_lines}, expected {TOTAL_CEILING}"
        )
    named = 0
    other = 0
    for path, (_b, d, _c) in entries.items():
        if path in EXPECTED_DELTAS:
            named += 1
            if d != EXPECTED_DELTAS[path]:
                errors.append(
                    f"manifest pin mismatch {path}: delta {d}, "
                    f"expected {EXPECTED_DELTAS[path]}"
                )
        else:
            other += d
    if named != len(EXPECTED_DELTAS):
        errors.append(
            f"manifest missing pinned named delta file(s): "
            f"{sorted(set(EXPECTED_DELTAS) - set(entries))}"
        )
    if other > OTHER_POOL_CEILING:
        errors.append(
            f"manifest other-file deltas {other} exceed pool "
            f"{OTHER_POOL_CEILING}"
        )
    return errors


def check_tree(
    root: Path,
    manifest_path: Path,
    *,
    expected_files: int = POST_DELETION_FILES,
    total_ceiling: int = TOTAL_CEILING,
    canonical_cpp: int = CANONICAL_CPP,
) -> tuple[list[str], dict[str, int]]:
    errors: list[str] = []
    found = scan_production(root)
    entries, merr = load_manifest(manifest_path)
    errors.extend(merr)

    # Forbidden directories must be gone.
    for d in FORBIDDEN_DIRS:
        if (root / d).exists():
            errors.append(f"forbidden legacy directory exists: {d}")

    # No .inl/.inc absorption anywhere in production scope.
    for rel in sorted(found):
        if rel.endswith((".inl", ".inc")):
            errors.append(f"forbidden absorbed source: {rel}")

    # Exact manifest match.
    for rel in sorted(found):
        if rel not in entries:
            errors.append(f"production file missing from manifest: {rel}")
    for rel in sorted(entries):
        if rel not in found:
            errors.append(f"manifest file missing from tree: {rel}")

    # Per-file ceilings.
    total = 0
    for rel, lines in sorted(found.items()):
        total += lines
        if rel in entries:
            ceiling = entries[rel][2]
            if lines > ceiling:
                errors.append(
                    f"over per-file ceiling: {rel}: {lines} > {ceiling}"
                )

    if len(found) != expected_files:
        errors.append(
            f"production file count {len(found)}, expected {expected_files}"
        )
    if total > total_ceiling:
        errors.append(
            f"total production lines {total} > ceiling {total_ceiling}"
        )

    # Canonical production .cpp count (exclude tests and arch/).
    cpp = [
        rel
        for rel in found
        if rel.endswith(".cpp")
        and not rel.startswith("src/kernel/arch/")
    ]
    if len(cpp) != canonical_cpp:
        errors.append(
            f"canonical production .cpp count {len(cpp)}, "
            f"expected {canonical_cpp}"
        )

    # Legacy identity content scan.
    for rel in sorted(found):
        p = root / rel
        try:
            text = p.read_text(encoding="utf-8", errors="replace")
        except OSError as exc:
            errors.append(f"unreadable source {rel}: {exc}")
            continue
        code = strip_comments(text)
        for lineno, line in enumerate(code.splitlines(), 1):
            for pattern, label in LEGACY_IDENTITIES:
                if pattern.search(line):
                    # Retained discovery home: only the exact five
                    # read-only fw_cfg probe symbols are allowed.
                    if label == "fw_cfg_" and rel in RETAINED_DISCOVERY_FILES:
                        toks = FW_CFG_TOKEN.findall(line)
                        if toks and all(t in RETAINED_DISCOVERY_SYMBOLS
                                        for t in toks):
                            continue
                    # Allowed retained homes may still expose allowed client
                    # symbols; the legacy identity itself is only tolerated
                    # when the line also consists of an allowlisted client
                    # symbol (never engine/driver code).
                    if rel in RETAINED_HOMES and RETAINED_SYMBOLS.search(line):
                        # Explicitly reject the truly engine-only identity even
                        # if a retained symbol shares the line.
                        if label in ("local_resolve", "vfs_backend_io::"):
                            errors.append(
                                f"legacy identity {label} at {rel}:{lineno}"
                            )
                        continue
                    errors.append(f"legacy identity {label} at {rel}:{lineno}")

    stats = {
        "files": len(found),
        "lines": total,
        "canonical_cpp": len(cpp),
        "manifest_files": len(entries),
    }
    return errors, stats


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", default=".")
    ap.add_argument("--manifest", required=True)
    args = ap.parse_args(argv)
    root = Path(args.root).resolve()
    manifest = Path(args.manifest)
    if not manifest.is_absolute():
        manifest = root / manifest
    entries, _ = load_manifest(manifest)
    pin_errors = check_manifest_pins(entries)
    errors, stats = check_tree(root, manifest)
    errors = pin_errors + errors
    if errors:
        for e in errors:
            print(f"FOOTPRINT ERROR: {e}", file=sys.stderr)
        print(
            f"footprint gate FAILED: files={stats['files']} "
            f"lines={stats['lines']} canonical_cpp={stats['canonical_cpp']}",
            file=sys.stderr,
        )
        return 1
    print(
        f"footprint gate OK: files={stats['files']} "
        f"lines={stats['lines']} canonical_cpp={stats['canonical_cpp']}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
