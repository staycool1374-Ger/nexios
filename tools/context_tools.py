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
    .venv/bin/python tools/context_tools.py stats [--days N] [--agent ROLE] [--json]

Every compression/trim/expansion event is appended as JSONL to
`$NEXIOS_CONTEXT_LEDGER` (default `~/.local/state/nexios/context-metrics.jsonl`).

Importable API:

    from context_tools import (
        lossless_compress,
        lossless_decompress,
        trim_context,
    )
"""

from __future__ import annotations

import argparse
import datetime
import hashlib
import importlib
import json
import os
import sys
import time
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


def ledger_path() -> Path:
    """Path to the JSONL performance/metrics ledger."""
    override = os.environ.get("NEXIOS_CONTEXT_LEDGER")
    if override:
        return Path(override).expanduser()
    return Path.home() / ".local" / "state" / "nexios" / "context-metrics.jsonl"


def current_agent_role() -> str:
    return (
        os.environ.get("NEXIOS_AGENT_ROLE")
        or os.environ.get("NEXIOS_CONTEXT_AGENT")
        or "main"
    )


def record_event(
    kind: str,
    tool: str,
    *,
    original_tokens: int | None = None,
    output_tokens: int | None = None,
    saved_tokens: int | None = None,
    returned_tokens: int | None = None,
    original_chars: int | None = None,
    output_chars: int | None = None,
    source: str | None = None,
    label: str | None = None,
    artifact: str | None = None,
    sha256: str | None = None,
    duration_ms: float | None = None,
    agent: str | None = None,
    extra: dict[str, Any] | None = None,
    ledger: str | os.PathLike[str] | None = None,
) -> dict[str, Any]:
    """Append one performance/metrics event to the JSONL ledger.

    Logging never contains payload content; only paths/labels, token and
    char counts, hashes, policy metadata, timing, and role attribution.
    """
    record: dict[str, Any] = {
        "ts": datetime.datetime.now(datetime.timezone.utc).strftime(
            "%Y-%m-%dT%H:%M:%SZ"
        ),
        "kind": kind,
        "tool": tool,
        "agent": agent or current_agent_role(),
        "workspace": os.getcwd(),
    }
    optional = {
        "original_tokens": original_tokens,
        "output_tokens": output_tokens,
        "saved_tokens": saved_tokens,
        "returned_tokens": returned_tokens,
        "original_chars": original_chars,
        "output_chars": output_chars,
        "source": source,
        "label": label,
        "artifact": artifact,
        "sha256": sha256,
        "duration_ms": round(duration_ms, 3) if duration_ms is not None else None,
    }
    for key, value in optional.items():
        if value is not None:
            record[key] = value
    if extra:
        for key, value in extra.items():
            record.setdefault(key, value)

    path = Path(ledger).expanduser() if ledger else ledger_path()
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
        line = (
            json.dumps(record, ensure_ascii=False, separators=(",", ":"), sort_keys=True)
            + "\n"
        )
        with open(path, "a", encoding="utf-8") as handle:
            lock = None
            try:
                import fcntl

                fcntl.flock(handle.fileno(), fcntl.LOCK_EX)
                lock = fcntl
            except Exception:
                lock = None
            try:
                handle.write(line)
                handle.flush()
                os.fsync(handle.fileno())
            finally:
                if lock is not None:
                    lock.flock(handle.fileno(), lock.LOCK_UN)
    except OSError:
        # Metrics logging must never break the compression workflow.
        pass
    return record


def load_events(
    *,
    days: float = 0.0,
    agent: str = "",
    ledger: str | os.PathLike[str] | None = None,
) -> list[dict[str, Any]]:
    """Read ledger events, optionally filtered by age and agent role."""
    path = Path(ledger).expanduser() if ledger else ledger_path()
    if not path.is_file():
        return []
    cutoff = None
    if days and days > 0:
        cutoff = datetime.datetime.now(datetime.timezone.utc) - datetime.timedelta(
            days=days
        )
    events: list[dict[str, Any]] = []
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        line = line.strip()
        if not line:
            continue
        try:
            record = json.loads(line)
        except ValueError:
            continue
        if not isinstance(record, dict):
            continue
        if agent and record.get("agent") != agent:
            continue
        if cutoff is not None:
            raw_ts = str(record.get("ts", ""))
            try:
                ts = datetime.datetime.fromisoformat(raw_ts.replace("Z", "+00:00"))
            except ValueError:
                continue
            if ts < cutoff:
                continue
        events.append(record)
    return events


def _empty_bucket() -> dict[str, Any]:
    return {
        "events": 0,
        "original_tokens": 0,
        "output_tokens": 0,
        "saved_tokens": 0,
        "restored_tokens": 0,
        "net_saved_tokens": 0,
    }


def summarize_events(events: list[dict[str, Any]]) -> dict[str, Any]:
    """Aggregate ledger events into token-savings totals and breakdowns."""
    summary: dict[str, Any] = {
        "events": len(events),
        "counts": {
            "compress": 0,
            "trim": 0,
            "expand": 0,
            "search": 0,
            "other": 0,
        },
        "original_tokens": 0,
        "output_tokens": 0,
        "gross_saved_tokens": 0,
        "restored_tokens": 0,
        "net_saved_tokens": 0,
        "savings_pct": 0.0,
        "net_savings_pct": 0.0,
        "by_tool": {},
        "by_agent": {},
    }
    for record in events:
        kind = str(record.get("kind", "other"))
        if kind not in summary["counts"]:
            kind = "other"
        summary["counts"][kind] += 1
        tool = str(record.get("tool", "unknown"))
        agent = str(record.get("agent", "unknown"))
        for map_key, bucket_key in (("by_tool", tool), ("by_agent", agent)):
            bucket = summary[map_key].setdefault(bucket_key, _empty_bucket())
            bucket["events"] += 1
            if kind in ("compress", "trim"):
                original = int(record.get("original_tokens") or 0)
                output = int(record.get("output_tokens") or 0)
                saved = int(
                    record.get("saved_tokens")
                    if record.get("saved_tokens") is not None
                    else original - output
                )
                summary["original_tokens"] += original
                summary["output_tokens"] += output
                summary["gross_saved_tokens"] += saved
                bucket["original_tokens"] += original
                bucket["output_tokens"] += output
                bucket["saved_tokens"] += saved
            elif kind in ("expand", "search"):
                restored = int(record.get("returned_tokens") or 0)
                summary["restored_tokens"] += restored
                bucket["restored_tokens"] += restored
        # Recompute net per bucket after all keys are accounted for below.
    summary["net_saved_tokens"] = (
        summary["gross_saved_tokens"] - summary["restored_tokens"]
    )
    if summary["original_tokens"]:
        summary["savings_pct"] = round(
            100.0 * summary["gross_saved_tokens"] / summary["original_tokens"], 2
        )
        summary["net_savings_pct"] = round(
            100.0 * summary["net_saved_tokens"] / summary["original_tokens"], 2
        )
    for map_key in ("by_tool", "by_agent"):
        for bucket in summary[map_key].values():
            bucket["net_saved_tokens"] = (
                bucket["saved_tokens"] - bucket["restored_tokens"]
            )
            if bucket["original_tokens"]:
                bucket["savings_pct"] = round(
                    100.0 * bucket["saved_tokens"] / bucket["original_tokens"], 2
                )
            else:
                bucket["savings_pct"] = 0.0
    return summary


def format_summary(summary: dict[str, Any], ledger: Path | None = None) -> str:
    lines: list[str] = []
    if ledger is not None:
        lines.append(f"LEDGER: {ledger}")
    if not summary["events"]:
        lines.append("No context-compression events recorded yet.")
        return "\n".join(lines)
    counts = summary["counts"]
    count_text = ", ".join(
        f"{kind}={counts[kind]}"
        for kind in ("compress", "trim", "expand", "search", "other")
        if counts[kind]
    )
    lines.append(f"EVENTS: {summary['events']} ({count_text})")
    lines.append(
        f"TOKENS: {summary['original_tokens']} -> {summary['output_tokens']} "
        f"(gross saved {summary['gross_saved_tokens']}, "
        f"{summary['savings_pct']:.1f}%)"
    )
    lines.append(
        f"RESTORED: {summary['restored_tokens']} tokens (expand/search cost)"
    )
    lines.append(
        f"NET SAVED: {summary['net_saved_tokens']} tokens "
        f"({summary['net_savings_pct']:.1f}% of input)"
    )
    for title, map_key in (("BY TOOL", "by_tool"), ("BY AGENT", "by_agent")):
        rows = summary[map_key]
        if not rows:
            continue
        lines.append(f"{title}:")
        for name, bucket in sorted(
            rows.items(), key=lambda item: -item[1]["saved_tokens"]
        ):
            lines.append(
                f"  {name}: events={bucket['events']} "
                f"tokens={bucket['original_tokens']}->{bucket['output_tokens']} "
                f"saved={bucket['saved_tokens']} ({bucket['savings_pct']:.1f}%) "
                f"restored={bucket['restored_tokens']} "
                f"net={bucket['net_saved_tokens']}"
            )
    return "\n".join(lines)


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
    started = time.perf_counter()
    text = _read_text(args.input)
    payload = lossless_compress(
        text,
        backend=args.backend,
        preset=args.preset,
        alphabet=args.alphabet,
    )
    original_tokens = token_count(text)
    output_tokens = token_count(payload)
    if args.output:
        out = args.output
    elif args.input == "-":
        out = "-"
    else:
        out = args.input + ".dense"
    _write_text(out, payload)
    record_event(
        "compress",
        "cli_compress",
        original_tokens=original_tokens,
        output_tokens=output_tokens,
        saved_tokens=original_tokens - output_tokens,
        original_chars=len(text),
        output_chars=len(payload),
        source=args.input if args.input != "-" else None,
        label="stdin" if args.input == "-" else None,
        artifact=out if out != "-" else None,
        sha256=hashlib.sha256(text.encode("utf-8")).hexdigest()[:16],
        duration_ms=(time.perf_counter() - started) * 1000.0,
    )
    if out != "-":
        print(
            f"compressed {len(text)} chars -> {len(payload)} chars "
            f"(tokens {original_tokens}->{output_tokens}) ({out})",
            file=sys.stderr,
        )
    return 0


def _cmd_decompress(args: argparse.Namespace) -> int:
    started = time.perf_counter()
    payload = _read_text(args.input)
    text = lossless_decompress(payload)
    out = args.output or "-"
    _write_text(out, text)
    record_event(
        "expand",
        "cli_decompress",
        returned_tokens=token_count(text),
        source=args.input if args.input != "-" else None,
        label="stdin" if args.input == "-" else None,
        artifact=out if out != "-" else None,
        duration_ms=(time.perf_counter() - started) * 1000.0,
    )
    if out != "-":
        print(f"restored {len(text)} chars ({out})", file=sys.stderr)
    return 0


def _cmd_trim(args: argparse.Namespace) -> int:
    started = time.perf_counter()
    text = _read_text(args.input)
    result = trim_context(
        text,
        args.question,
        budget_ratio=args.budget_ratio,
        checkpoint=args.checkpoint,
    )
    out = args.output or "-"
    _write_text(out, result.compressed_text)
    record_event(
        "trim",
        "cli_trim",
        original_tokens=result.original_tokens,
        output_tokens=result.kept_tokens,
        saved_tokens=result.original_tokens - result.kept_tokens,
        original_chars=len(text),
        output_chars=len(result.compressed_text),
        source=args.input if args.input != "-" else None,
        label="stdin" if args.input == "-" else None,
        artifact=out if out != "-" else None,
        duration_ms=(time.perf_counter() - started) * 1000.0,
        extra={
            "policy": result.policy_name,
            "budget_ratio": args.budget_ratio,
            "question_sha": hashlib.sha256(
                args.question.encode("utf-8")
            ).hexdigest()[:8],
        },
    )
    print(
        f"policy={result.policy_name} tokens={result.original_tokens}->"
        f"{result.kept_tokens} kept_lines={result.kept_line_ratio:.2f}",
        file=sys.stderr,
    )
    return 0


def _cmd_roundtrip(args: argparse.Namespace) -> int:
    started = time.perf_counter()
    text = _read_text(args.input)
    payload = lossless_compress(text, backend=args.backend)
    restored = lossless_decompress(payload)
    if restored != text:
        raise RuntimeError("round-trip mismatch")
    original_tokens = token_count(text)
    output_tokens = token_count(payload)
    record_event(
        "compress",
        "cli_roundtrip",
        original_tokens=original_tokens,
        output_tokens=output_tokens,
        saved_tokens=original_tokens - output_tokens,
        original_chars=len(text),
        output_chars=len(payload),
        source=args.input if args.input != "-" else None,
        label="stdin" if args.input == "-" else None,
        duration_ms=(time.perf_counter() - started) * 1000.0,
    )
    ratio = len(text) / max(1, len(payload))
    print(
        f"ok: {len(text)} chars -> {len(payload)} chars "
        f"({ratio:.2f}x), sha256 verified"
    )
    return 0


def _cmd_stats(args: argparse.Namespace) -> int:
    path = Path(args.ledger).expanduser() if args.ledger else ledger_path()
    events = load_events(days=args.days, agent=args.agent, ledger=path)
    summary = summarize_events(events)
    if args.json:
        print(
            json.dumps(
                {"ledger": str(path), **summary},
                indent=2,
                sort_keys=True,
            )
        )
    else:
        print(format_summary(summary, path))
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

    p_stats = sub.add_parser(
        "stats", help="report token savings from the performance ledger"
    )
    p_stats.add_argument(
        "--days", type=float, default=0.0, help="only include last N days"
    )
    p_stats.add_argument("--agent", default="", help="filter by agent role")
    p_stats.add_argument("--json", action="store_true", help="JSON output")
    p_stats.add_argument("--ledger", default=None, help="ledger JSONL path")
    p_stats.set_defaults(func=_cmd_stats)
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
