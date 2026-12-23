#!/usr/bin/env python3
"""Host parity test for the #476 S5-A footprint gate (negative + clean cases).

Registered in tests/meson.build as host/test_footprint_gate.
"""
from __future__ import annotations

import importlib.util
import re
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve()
REPO = HERE.parents[3]
TOOL = REPO / "tools" / "meson" / "check_footprint.py"


def load_tool():
    spec = importlib.util.spec_from_file_location("check_footprint", TOOL)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


CF = load_tool()


def write_manifest(path: Path, rows: list[tuple[str, int, int]]) -> None:
    lines = ["# synthetic manifest"]
    for rel, base, delta in rows:
        lines.append(f"{rel} {base} {delta} {base + delta}")
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def make_tree(base: Path, files: dict[str, str], rows: list[tuple[str, int, int]] | None = None):
    for rel, content in files.items():
        p = base / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(content, encoding="utf-8")
    man = base / "manifest.txt"
    if rows is None:
        rows = []
        for rel, content in files.items():
            n = content.count("\n")
            rows.append((rel, n, 0))
    write_manifest(man, rows)
    return man


def run_check(base: Path, man: Path, **kw):
    return CF.check_tree(base, man, **kw)


def expect(name: str, errors: list[str], needle: str | None = None) -> None:
    assert errors, f"{name}: expected rejection, got clean"
    if needle is not None:
        assert any(needle in e for e in errors), (
            f"{name}: expected {needle!r} in {errors}"
        )
    print(f"  PASS reject {name}")


def test_synthetic() -> None:
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        man = make_tree(root, {"src/kernel/a.cpp": "int a;\n"})
        errs, stats = run_check(
            root, man, expected_files=1, total_ceiling=1, canonical_cpp=1
        )
        assert not errs, errs
        print("  PASS synthetic clean tree accepted")

    # .inl / .inc absorption rejected
    for ext in ("inl", "inc"):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            man = make_tree(
                root,
                {"src/kernel/a.cpp": "int a;\n", f"src/kernel/b.{ext}": "x\n"},
            )
            errs, _ = run_check(
                root, man, expected_files=2, total_ceiling=10, canonical_cpp=1
            )
            expect(f"synthetic .{ext}", errs, "forbidden absorbed source")

    # forbidden dir file rejected
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        man = make_tree(root, {"src/kernel/a.cpp": "int a;\n"})
        (root / "src/kernel/vfs").mkdir(parents=True)
        (root / "src/kernel/vfs/vfs.cpp").write_text("int v;\n")
        errs, _ = run_check(
            root, man, expected_files=1, total_ceiling=5, canonical_cpp=1
        )
        expect("forbidden dir", errs, "forbidden legacy directory")

    # manifest missing/extra rejected
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        man = make_tree(root, {"src/kernel/a.cpp": "int a;\n"})
        (root / "src/kernel/extra.cpp").write_text("int e;\n")
        errs, _ = run_check(
            root, man, expected_files=2, total_ceiling=5, canonical_cpp=2
        )
        expect("extra file", errs, "missing from manifest")
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        man = make_tree(
            root,
            {"src/kernel/a.cpp": "int a;\n"},
            rows=[("src/kernel/a.cpp", 1, 0), ("src/kernel/ghost.cpp", 1, 0)],
        )
        errs, _ = run_check(
            root, man, expected_files=1, total_ceiling=5, canonical_cpp=1
        )
        expect("missing manifest file", errs, "missing from tree")

    # per-file budget exceeded rejected
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        man = make_tree(
            root,
            {"src/kernel/a.cpp": "int a;\nint b;\n"},
            rows=[("src/kernel/a.cpp", 1, 0)],
        )
        errs, _ = run_check(
            root, man, expected_files=1, total_ceiling=5, canonical_cpp=1
        )
        expect("over per-file budget", errs, "over per-file ceiling")

    # total ceiling exceeded rejected
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        man = make_tree(
            root,
            {"src/kernel/a.cpp": "int a;\n", "src/kernel/b.hpp": "int b;\n"},
        )
        errs, _ = run_check(
            root, man, expected_files=2, total_ceiling=1, canonical_cpp=1
        )
        expect("total ceiling", errs, "total production lines")

    # retained discovery allowlist: fw_cfg probe names rejected elsewhere,
    # dma/programming identities rejected even inside the discovery home.
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        man = make_tree(root, {"src/kernel/a.cpp": "int fw_cfg_probe();\n"})
        errs, _ = run_check(root, man, expected_files=1,
                            total_ceiling=10, canonical_cpp=1)
        expect("fw_cfg outside discovery", errs, "legacy identity")
    for bad in ("int fw_cfg_dma_write();\n", "int virtio_map_mmio();\n"):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            man = make_tree(
                root,
                {"src/kernel/arch/boot_discovery.cpp": bad},
            )
            errs, _ = run_check(root, man, expected_files=1,
                                total_ceiling=10, canonical_cpp=0)
            expect("discovery programming ban", errs, "legacy identity")
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        man = make_tree(
            root,
            {"src/kernel/arch/boot_discovery.cpp":
             "int fw_cfg_probe();\nint fw_cfg_find_file();\n"},
        )
        errs, _ = run_check(root, man, expected_files=1,
                            total_ceiling=10, canonical_cpp=0)
        assert not errs, errs
        print("  PASS discovery allowlist accepts read-only probe names")

    # renamed-symbol re-home/absorbed legacy identity rejected
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        man = make_tree(
            root,
            {"src/kernel/a.cpp": "int fat32fs;\nvoid local_resolve();\n"},
        )
        errs, _ = run_check(
            root, man, expected_files=1, total_ceiling=10, canonical_cpp=1
        )
        expect("renamed symbol", errs, "legacy identity")

    # canonical .cpp count must match (header-only absorption is rejected by
    # exact manifest count and canonical .cpp count)
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        man = make_tree(root, {"src/kernel/a.hpp": "int a;\n"})
        errs, _ = run_check(
            root, man, expected_files=1, total_ceiling=5, canonical_cpp=1
        )
        expect("canonical cpp count", errs, "canonical production .cpp count")


def test_relocation_budget() -> None:
    # 5,439 moved lines + 300 adaptation = 5,739 <= 5,800; procfs rewrite
    # 1,022 <= 1,150; sums = 9,000; other pool <= 650.
    moved = 635 + 1436 + 1017 + 1651 + 517 + 183
    assert moved == 5439, moved
    assert moved + 300 <= 5800
    assert 1022 <= 1150
    assert sum(CF.EXPECTED_DELTAS.values()) == 8700
    assert 8700 + CF.OTHER_POOL_CEILING == CF.ALLOWANCE_LINES == 9350
    assert 145731 + 9350 == CF.TOTAL_CEILING == 155081
    # Manifest pins: every non-pinned file delta pool <= 650 and arithmetic
    # already validated by check_manifest_pins.
    entries, errs = CF.load_manifest(REPO / "tools/meson/footprint-manifest.txt")
    assert not errs, errs
    errs = CF.check_manifest_pins(entries)
    assert not errs, errs
    print("  PASS relocation budget arithmetic and manifest pins")


def strip_c_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    return text


def block_win_store_lines(text: str) -> list[tuple[int, str]]:
    code = strip_c_comments(text)
    hits: list[tuple[int, str]] = []
    patterns = [
        # subscript store: g_block_win_va[expr] =/op= / ++/--
        re.compile(
            r"\bg_block_win_va\s*\[[^\]]*\]\s*"
            r"(?:[+\-*/%&|^]?=|<<=|>>=|\+\+|--)"
        ),
        # pointer deref store: *g_block_win_va = / *(g_block_win_va + x) =
        re.compile(
            r"\*\s*\(?\s*g_block_win_va\b[^=;\n]*\)?\s*"
            r"(?:[+\-*/%&|^]?=|<<=|>>=|\+\+|--)"
        ),
        # member store: g_block_win_va->x = / .x =
        re.compile(r"\bg_block_win_va\s*(?:->|\.)[^=;\n]*[+\-*/%&|^]?="),
    ]
    for lineno, line in enumerate(code.splitlines(), 1):
        if any(p.search(line) for p in patterns):
            hits.append((lineno, line.strip()))
    return hits


def test_vfsd_block_window_source() -> None:
    vfsd = REPO / "userspace" / "vfsd.c"
    if not vfsd.exists():
        print("  SKIP userspace/vfsd.c absent")
        return
    text = vfsd.read_text(encoding="utf-8", errors="replace")
    hits = block_win_store_lines(text)
    assert not hits, f"store through g_block_win_va: {hits[:5]}"

    # The scanner MUST allow mapping/unmap assignments and reject stores.
    allow = "g_block_win_va = va;\ng_block_win_va = 0;\n"
    assert not block_win_store_lines(allow)
    assert block_win_store_lines("g_block_win_va[0] = 1;\n")
    assert block_win_store_lines("*g_block_win_va = 1;\n")
    assert block_win_store_lines("g_block_win_va[off] ^= 1;\n")
    print("  PASS vfsd block-window source boundary")


def main() -> int:
    print("test_footprint_gate:")
    test_relocation_budget()
    test_synthetic()
    test_vfsd_block_window_source()
    # Actual repository clean-tree check (must pass once S5-A is complete).
    errs, stats = CF.check_tree(
        REPO, REPO / "tools/meson/footprint-manifest.txt"
    )
    entries, merr = CF.load_manifest(REPO / "tools/meson/footprint-manifest.txt")
    errs = merr + CF.check_manifest_pins(entries) + errs
    assert not errs, "\n".join(errs[:30])
    assert stats["files"] == CF.POST_DELETION_FILES, stats
    assert stats["canonical_cpp"] == CF.CANONICAL_CPP, stats
    print(f"  PASS repository footprint clean: {stats}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
