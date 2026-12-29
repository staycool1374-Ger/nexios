#!/usr/bin/env python3
"""Unified context-compression wrapper for the NexIOS tooling workflow.

Wraps the two packages declared in requirements.txt:

  * densely      -- lossless, sha256-verified text compression (2x-8x fewer
                    tokens; byte-exact round trip).
  * supercompress -- query-aware lossy context trimming under a token budget.

Install dependencies into the repo-local virtualenv:

    python3 -m venv .venv
    .venv/bin/pip install -r requirements.txt

CLI:

    .venv/bin/python tools/context_tools.py compress FILE [-o OUT.dense]
    .venv/bin/python tools/context_tools.py decompress FILE.dense [-o OUT]
    .venv/bin/python tools/context_tools.py trim FILE "question" [-o OUT]
    .venv/bin/python tools/context_tools.py roundtrip FILE

Importable API:

    from context_tools import (
        lossless_compress,
        lossless_decompress,
        trim_context,
    )
"""

from __future__ import annotations

import argparse
import importlib
import sys
from pathlib import Path
from typing import Any


class MissingDependencyError(RuntimeError):
    """Raised when an optional compression backend is not installed."""


def _load(module: str) -> Any:
    try:
        return importlib.import_module(module)
    except ImportError as exc:
        raise MissingDependencyError(
            f"missing Python package '{module}'; run "
            "`.venv/bin/pip install -r requirements.txt`"
        ) from exc


def lossless_compress(
    text: str,
    *,
    backend: str = "lzma",
    preset: int | None = None,
    alphabet: str = "o200k",
    verify: bool = True,
) -> str:
    """Compress text losslessly with densely.

    When verify is true (default), the payload is round-tripped before being
    returned so callers never receive a payload that fails to decode exactly.
    """
    densely = _load("densely")
    payload = densely.compress(
        text, backend=backend, preset=preset, alphabet=alphabet
    )
    if verify and densely.decompress(payload) != text:
        raise RuntimeError("densely round-trip verification failed")
    return payload


def token_count(text: str) -> int:
    """Count text tokens with densely's o200k tokenizer."""
    densely = _load("densely")
    return int(densely.ntok(text))


def lossless_decompress(payload: str) -> str:
    """Decompress a densely payload, raising ValueError on integrity errors."""
    densely = _load("densely")
    try:
        return densely.decompress(payload)
    except ValueError:
        raise
    except Exception as exc:
        raise ValueError(f"invalid densely payload: {exc}") from exc


def trim_context(
    text: str,
    question: str,
    *,
    budget_ratio: float = 0.35,
    checkpoint: str | None = None,
) -> Any:
    """Trim context for a question with supercompress (local CPU policy).

    Returns the library's CompressResult (compressed_text, token counts,
    kept_line_ratio, policy_name, ...).
    """
    supercompress = _load("supercompress")
    return supercompress.compress_context(
        text,
        question,
        budget_ratio=budget_ratio,
        checkpoint=checkpoint,
    )


def _read_text(path: str) -> str:
    if path == "-":
        return sys.stdin.read()
    return Path(path).read_text(encoding="utf-8")


def _write_text(path: str, text: str) -> None:
    if path == "-":
        sys.stdout.write(text)
        return
    Path(path).write_text(text, encoding="utf-8")


def _cmd_compress(args: argparse.Namespace) -> int:
    text = _read_text(args.input)
    payload = lossless_compress(
        text,
        backend=args.backend,
        preset=args.preset,
        alphabet=args.alphabet,
    )
    if args.output:
        out = args.output
    elif args.input == "-":
        out = "-"
    else:
        out = args.input + ".dense"
    _write_text(out, payload)
    if out != "-":
        print(
            f"compressed {len(text)} chars -> {len(payload)} chars ({out})",
            file=sys.stderr,
        )
    return 0


def _cmd_decompress(args: argparse.Namespace) -> int:
    payload = _read_text(args.input)
    text = lossless_decompress(payload)
    out = args.output or "-"
    _write_text(out, text)
    if out != "-":
        print(f"restored {len(text)} chars ({out})", file=sys.stderr)
    return 0


def _cmd_trim(args: argparse.Namespace) -> int:
    text = _read_text(args.input)
    result = trim_context(
        text,
        args.question,
        budget_ratio=args.budget_ratio,
        checkpoint=args.checkpoint,
    )
    out = args.output or "-"
    _write_text(out, result.compressed_text)
    print(
        f"policy={result.policy_name} tokens={result.original_tokens}->"
        f"{result.kept_tokens} kept_lines={result.kept_line_ratio:.2f}",
        file=sys.stderr,
    )
    return 0


def _cmd_roundtrip(args: argparse.Namespace) -> int:
    text = _read_text(args.input)
    payload = lossless_compress(text, backend=args.backend)
    restored = lossless_decompress(payload)
    if restored != text:
        raise RuntimeError("round-trip mismatch")
    ratio = len(text) / max(1, len(payload))
    print(
        f"ok: {len(text)} chars -> {len(payload)} chars "
        f"({ratio:.2f}x), sha256 verified"
    )
    return 0


def _build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Context compression wrapper (densely + supercompress)"
    )
    sub = parser.add_subparsers(dest="command", required=True)

    p_compress = sub.add_parser(
        "compress", help="losslessly compress text with densely"
    )
    p_compress.add_argument("input", help="input text file, or - for stdin")
    p_compress.add_argument("-o", "--output", help="output .dense path")
    p_compress.add_argument(
        "--backend", choices=("lzma", "neural"), default="lzma"
    )
    p_compress.add_argument("--preset", type=int, default=None)
    p_compress.add_argument("--alphabet", default="o200k")
    p_compress.set_defaults(func=_cmd_compress)

    p_decompress = sub.add_parser(
        "decompress", help="restore a densely payload byte-for-byte"
    )
    p_decompress.add_argument("input", help="payload file, or - for stdin")
    p_decompress.add_argument("-o", "--output", help="output text path")
    p_decompress.set_defaults(func=_cmd_decompress)

    p_trim = sub.add_parser(
        "trim", help="query-aware context trimming with supercompress"
    )
    p_trim.add_argument("input", help="input context file, or - for stdin")
    p_trim.add_argument("question", help="question used to rank lines")
    p_trim.add_argument("-o", "--output", help="output text path")
    p_trim.add_argument("--budget-ratio", type=float, default=0.35)
    p_trim.add_argument("--checkpoint", default=None)
    p_trim.set_defaults(func=_cmd_trim)

    p_roundtrip = sub.add_parser(
        "roundtrip", help="verify lossless round trip and print ratio"
    )
    p_roundtrip.add_argument("input", help="input text file, or - for stdin")
    p_roundtrip.add_argument(
        "--backend", choices=("lzma", "neural"), default="lzma"
    )
    p_roundtrip.set_defaults(func=_cmd_roundtrip)
    return parser


def main(argv: list[str] | None = None) -> int:
    args = _build_parser().parse_args(argv)
    try:
        return args.func(args)
    except (MissingDependencyError, OSError, ValueError, RuntimeError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
