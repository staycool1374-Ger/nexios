#!/usr/bin/env python3
"""MCP server exposing densely + supercompress to all NexIOS agents.

Tools:
  densely_compress_file / densely_compress_text / densely_search /
  densely_expand            -- lossless, sha256-verified context compression
  supercompress_trim_file / supercompress_trim_text
                            -- query-aware lossy context trimming
  context_status            -- freshness check of cached artifacts vs source
  context_stats             -- token-savings report from the performance ledger

Artifacts (dense sidecars + trimmed outputs) are written under
NEXIOS_CONTEXT_DIR (default /tmp/jarvis-context) keyed by source path and
content sha256, so a changed source automatically makes stale artifacts
detectable via context_status. Never writes next to source files.
Every tool call records token/char/timing metrics to the JSONL ledger
(NEXIOS_CONTEXT_LEDGER, default ~/.local/state/nexios/context-metrics.jsonl);
payload contents and questions are never logged.
"""

from __future__ import annotations

import hashlib
import os
import re
import sys
import tempfile
import time
from pathlib import Path
from typing import Any

sys.path.insert(0, str(Path(__file__).resolve().parent))
import context_tools as ct  # noqa: E402

try:  # mcp >= 2
    from mcp.server.mcpserver import MCPServer as _Server
except ImportError:  # mcp 1.x
    from mcp.server.fastmcp import FastMCP as _Server  # type: ignore[no-redef]

INLINE_LIMIT_CHARS = 30_000
TRIM_INLINE_LIMIT_CHARS = 20_000
PREVIEW_LINES = 6

_TEXT_CACHE: dict[str, str] = {}
_TEXT_CACHE_MAX = 8

mcp = _Server(
    "nexios-context",
    instructions=(
        "Context-economy MCP server for NexIOS agents. Use densely_* for "
        "lossless compression of large files/logs/JSON/diffs; expand exact "
        "slices only when needed. Use supercompress_trim_* to focus broad "
        "context on the current question. Call context_status before reusing "
        "any sidecar/trimmed artifact to confirm it matches the current source."
    ),
)


def _cache_dir() -> Path:
    raw = os.environ.get("NEXIOS_CONTEXT_DIR", "/tmp/jarvis-context")
    path = Path(raw).expanduser()
    path.mkdir(parents=True, exist_ok=True)
    return path


def _sha16(text: str) -> str:
    return hashlib.sha256(text.encode("utf-8")).hexdigest()[:16]


def _slug(text: str, max_len: int = 48) -> str:
    return re.sub(r"[^A-Za-z0-9._-]+", "_", text)[:max_len] or "item"


def _path_slug(path: Path) -> str:
    resolved = path.resolve()
    return f"{_slug(resolved.name)}-{hashlib.sha256(str(resolved).encode()).hexdigest()[:8]}"


def _text_slug(label: str) -> str:
    return f"{_slug(label)}-{hashlib.sha256(label.encode()).hexdigest()[:8]}"


def _read_text(path: str) -> tuple[Path, str]:
    resolved = Path(path).expanduser().resolve()
    return resolved, resolved.read_text(encoding="utf-8")


def _write_atomic(path: Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp = tempfile.mkstemp(
        dir=str(path.parent), prefix=path.name + ".", suffix=".tmp"
    )
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as handle:
            handle.write(text)
            handle.flush()
            os.fsync(handle.fileno())
        os.replace(tmp, path)
    except Exception:
        try:
            os.unlink(tmp)
        except OSError:
            pass
        raise


def _preview(text: str, lines: int = PREVIEW_LINES) -> str:
    rows = text.split("\n")
    head = "\n".join(rows[:lines])
    if len(rows) <= lines:
        return head
    return head + f"\n... ({len(rows)} lines total)"


def _decompress_cached(payload: str) -> str:
    key = payload.split("\n", 1)[0]
    text = _TEXT_CACHE.get(key)
    if text is None:
        text = ct.lossless_decompress(payload)
        if len(_TEXT_CACHE) >= _TEXT_CACHE_MAX:
            _TEXT_CACHE.pop(next(iter(_TEXT_CACHE)))
        _TEXT_CACHE[key] = text
    return text


def _dense_result(
    text: str,
    *,
    label: str,
    source_path: Path | None,
    tool: str,
    started: float,
) -> str:
    payload = ct.lossless_compress(text)
    digest = _sha16(text)
    orig_tokens = ct.token_count(text)
    dense_tokens = ct.token_count(payload)
    cache = _cache_dir()
    if source_path is not None:
        slug = _path_slug(source_path)
        header = f"FILE: {source_path}"
    else:
        slug = _text_slug(label)
        header = f"LABEL: {label}"
    sidecar = cache / f"{slug}-{digest}.dense"
    _write_atomic(sidecar, payload)
    ct.record_event(
        "compress",
        tool,
        original_tokens=orig_tokens,
        output_tokens=dense_tokens,
        saved_tokens=orig_tokens - dense_tokens,
        original_chars=len(text),
        output_chars=len(payload),
        source=str(source_path) if source_path is not None else None,
        label=None if source_path is not None else label,
        artifact=str(sidecar),
        sha256=digest,
        duration_ms=(time.perf_counter() - started) * 1000.0,
    )

    lines = len(text.splitlines())
    if dense_tokens >= orig_tokens:
        return (
            f"{header}\nSHA256: {digest} (source fingerprint)\n"
            f"NOT COMPRESSIBLE: {orig_tokens} -> {dense_tokens} tokens, "
            f"{lines} lines. Read the original directly; no inline payload.\n"
            f"SIDECAR (exact recovery if needed): {sidecar}"
        )

    saved = 100.0 * (1.0 - dense_tokens / max(orig_tokens, 1))
    head = (
        f"{header}\nSHA256: {digest} (source fingerprint; verify with "
        f"context_status before reuse)\n"
        f"TOKENS: {orig_tokens} -> {dense_tokens} ({saved:.0f}% saved), "
        f"CHARS: {len(text)} -> {len(payload)}, LINES: {lines}\n"
        f"SIDECAR: {sidecar} (compaction-safe; pass payload_file to "
        f"densely_expand or densely_search)\nPREVIEW:\n{_preview(text)}\n"
    )
    if len(payload) <= INLINE_LIMIT_CHARS:
        return (
            head
            + "\nPAYLOAD (keep in conversation; expand exact slices when needed):\n"
            + payload
        )
    return (
        head
        + f"\nPayload too large to inline; call densely_expand or "
        f"densely_search with payload_file=\"{sidecar}\" for exact content."
    )


def _resolve_payload_file(payload_file: str) -> Path:
    path = Path(payload_file).expanduser()
    if path.is_file():
        return path.resolve()
    cached = _cache_dir() / payload_file
    if cached.is_file():
        return cached.resolve()
    raise FileNotFoundError(f"payload file not found: {payload_file}")


@mcp.tool()
def densely_compress_file(path: str) -> str:
    """Compress a large file losslessly instead of reading it wholesale.
    Returns token savings, a short preview, a compaction-safe .dense sidecar,
    and (if small enough) the payload. Use for logs, JSON, dumps, historical
    artifacts, and reference docs; do NOT compress files you are editing or
    need to reason over line-by-line. Recover exact content with densely_expand
    or search it with densely_search without expanding everything."""
    started = time.perf_counter()
    source, text = _read_text(path)
    return _dense_result(
        text,
        label=source.name,
        source_path=source,
        tool="densely_compress_file",
        started=started,
    )


@mcp.tool()
def densely_compress_text(text: str, label: str = "text") -> str:
    """Losslessly compress a large text blurb already in hand (command output,
    log excerpt, document) into a dense payload plus sidecar. Use instead of
    pasting bulky output into your reasoning; recover exact slices with
    densely_expand."""
    started = time.perf_counter()
    return _dense_result(
        text,
        label=label,
        source_path=None,
        tool="densely_compress_text",
        started=started,
    )


@mcp.tool()
def densely_expand(
    payload: str = "",
    payload_file: str = "",
    start_line: int = 0,
    end_line: int = 0,
) -> str:
    """Restore exact original text from a densely payload (byte-identical,
    sha256-verified). Pass payload or payload_file (from compress_*). Pass
    1-based inclusive start_line/end_line to return only a slice and save
    tokens; omit or pass 0 for full text."""
    started = time.perf_counter()
    if not payload and not payload_file:
        raise ValueError("pass payload or payload_file")
    if payload_file:
        payload = _resolve_payload_file(payload_file).read_text(encoding="utf-8")
    text = _decompress_cached(payload)
    if start_line or end_line:
        rows = text.split("\n")
        lo = max(1, start_line or 1)
        hi = min(len(rows), end_line or len(rows))
        result = f"lines {lo}-{hi} of {len(rows)}:\n" + "\n".join(rows[lo - 1 : hi])
    else:
        result = text
    ct.record_event(
        "expand",
        "densely_expand",
        returned_tokens=ct.token_count(result),
        source=payload_file or "inline_payload",
        duration_ms=(time.perf_counter() - started) * 1000.0,
    )
    return result


@mcp.tool()
def densely_search(
    pattern: str, payload: str = "", payload_file: str = ""
) -> str:
    """Regex-search inside a densely payload WITHOUT expanding it into
    context: returns only matching line numbers and lines (max 200). Use to
    locate errors/ids/symbols in compressed artifacts cheaply."""
    started = time.perf_counter()
    if not payload and not payload_file:
        raise ValueError("pass payload or payload_file")
    if payload_file:
        payload = _resolve_payload_file(payload_file).read_text(encoding="utf-8")
    text = _decompress_cached(payload)
    rows = text.split("\n")
    try:
        hits = [(i + 1, row) for i, row in enumerate(rows) if re.search(pattern, row)]
    except re.error as exc:
        raise ValueError(f"invalid regex: {exc}") from exc
    if not hits:
        result = f"0 of {len(rows)} lines match {pattern!r}"
        match_count = 0
    else:
        body = "\n".join(f"{n}:{row}" for n, row in hits[:200])
        more = f"\n... ({len(hits) - 200} more matches)" if len(hits) > 200 else ""
        result = f"{len(hits)} of {len(rows)} lines match {pattern!r}:\n{body}{more}"
        match_count = len(hits)
    ct.record_event(
        "search",
        "densely_search",
        returned_tokens=ct.token_count(result),
        source=payload_file or "inline_payload",
        duration_ms=(time.perf_counter() - started) * 1000.0,
        extra={"match_count": match_count},
    )
    return result


def _trim_result(
    result: Any,
    *,
    question: str,
    label: str,
    source_path: Path | None,
    tool: str,
    started: float,
) -> str:
    digest = _sha16(result.original_text)
    qhash = hashlib.sha256(question.encode("utf-8")).hexdigest()[:8]
    cache = _cache_dir()
    slug = _path_slug(source_path) if source_path else _text_slug(label)
    out_path = cache / f"{slug}-{digest}-{qhash}.trimmed.txt"
    _write_atomic(out_path, result.compressed_text)
    ct.record_event(
        "trim",
        tool,
        original_tokens=result.original_tokens,
        output_tokens=result.kept_tokens,
        saved_tokens=result.original_tokens - result.kept_tokens,
        original_chars=len(result.original_text),
        output_chars=len(result.compressed_text),
        source=str(source_path) if source_path is not None else None,
        label=None if source_path is not None else label,
        artifact=str(out_path),
        sha256=digest,
        duration_ms=(time.perf_counter() - started) * 1000.0,
        extra={
            "policy": result.policy_name,
            "budget_ratio": result.budget_ratio,
            "question_sha": qhash,
        },
    )

    orig_lines = len(result.original_text.splitlines())
    kept_lines = len(result.compressed_text.splitlines())
    saved = 100.0 * (1.0 - result.kept_tokens / max(result.original_tokens, 1))
    header = f"FILE: {source_path}" if source_path else f"LABEL: {label}"
    stats = (
        f"{header}\nQUESTION: {question}\n"
        f"POLICY: {result.policy_name}, BUDGET: {result.budget_ratio}\n"
        f"TOKENS: {result.original_tokens} -> {result.kept_tokens} "
        f"({saved:.0f}% saved), LINES: {orig_lines} -> {kept_lines}, "
        f"CHARS: {len(result.original_text)} -> {len(result.compressed_text)}\n"
        f"TRIMMED_FILE: {out_path} (lossy/query-specific; re-trim when the "
        f"question changes; use original source for exact evidence)"
    )
    if len(result.compressed_text) <= TRIM_INLINE_LIMIT_CHARS:
        return (
            stats
            + "\nTRIMMED CONTENT (lossy query-focused view; not proof for "
            "audits or exact edits):\n"
            + result.compressed_text
        )
    return (
        stats
        + f"\nTrimmed output too large to inline; read validated slices from "
        f"\"{out_path}\" or narrow the question/budget and re-trim."
    )


@mcp.tool()
def supercompress_trim_file(
    path: str, question: str, budget_ratio: float = 0.35
) -> str:
    """Trim a long file/context down to answer-critical lines for the current
    question using supercompress (local CPU policy). LOSSY and query-specific:
    re-run when the question changes; never use the trimmed view as audit or
    test evidence — retrieve exact content with densely_expand or Read.
    budget_ratio is the kept token fraction (0 < r <= 1, default 0.35)."""
    started = time.perf_counter()
    source, text = _read_text(path)
    result = ct.trim_context(text, question, budget_ratio=budget_ratio)
    return _trim_result(
        result,
        question=question,
        label=source.name,
        source_path=source,
        tool="supercompress_trim_file",
        started=started,
    )


@mcp.tool()
def supercompress_trim_text(
    text: str, question: str, budget_ratio: float = 0.35, label: str = "context"
) -> str:
    """Trim a long in-hand text (logs, dumps, notes) to lines relevant to the
    current question with supercompress. LOSSY: use for fresh orientation,
    never as exact evidence; re-trim when the question changes."""
    started = time.perf_counter()
    result = ct.trim_context(text, question, budget_ratio=budget_ratio)
    return _trim_result(
        result,
        question=question,
        label=label,
        source_path=None,
        tool="supercompress_trim_text",
        started=started,
    )


@mcp.tool()
def context_status(path: str, question: str = "") -> str:
    """Freshness check before reusing compressed artifacts: compares the
    current file sha256 against cached .dense sidecars and trimmed outputs,
    reporting FRESH or STALE/MISSING per artifact. Pass question to also check
    whether a trim exists for that exact question."""
    source, text = _read_text(path)
    digest = _sha16(text)
    slug = _path_slug(source)
    cache = _cache_dir()
    dense_current = cache / f"{slug}-{digest}.dense"
    dense_any = sorted(cache.glob(f"{slug}-*.dense"))
    trim_current = sorted(cache.glob(f"{slug}-{digest}-*.trimmed.txt"))
    trim_any = sorted(cache.glob(f"{slug}-*.trimmed.txt"))

    dense_state = (
        f"FRESH {dense_current}"
        if dense_current.is_file()
        else ("STALE" if dense_any else "MISSING")
    )
    trim_state = (
        f"FRESH {len(trim_current)} file(s)"
        if trim_current
        else ("STALE" if trim_any else "MISSING")
    )
    lines = [
        f"SOURCE: {source}",
        f"SHA256: {digest}",
        f"DENSE: {dense_state}",
        f"TRIM: {trim_state}",
    ]
    if question:
        qhash = hashlib.sha256(question.encode("utf-8")).hexdigest()[:8]
        expected = cache / f"{slug}-{digest}-{qhash}.trimmed.txt"
        lines.append(
            "TRIM(question): "
            + (f"FRESH {expected}" if expected.is_file() else "MISSING for that question")
        )
    fresh = dense_current.is_file() or bool(trim_current)
    if question:
        qhash = hashlib.sha256(question.encode("utf-8")).hexdigest()[:8]
        fresh = fresh and (
            cache / f"{slug}-{digest}-{qhash}.trimmed.txt"
        ).is_file()
    lines.append(
        f"VERDICT: {'FRESH' if fresh else 'REFRESH_REQUIRED'} "
        "- re-run densely_compress_file/supercompress_trim_file when not FRESH"
    )
    return "\n".join(lines)


@mcp.tool()
def context_stats(days: float = 0.0, agent: str = "") -> str:
    """Report token savings from the context-compression performance ledger:
    events by kind/tool/agent, original -> compressed tokens, gross tokens
    saved, restoration cost of expand/search, and net tokens saved. Optional
    filters: days (last N days, 0 = all time) and agent role (dev/qe/main/...)."""
    ledger = ct.ledger_path()
    events = ct.load_events(days=days, agent=agent, ledger=ledger)
    summary = ct.summarize_events(events)
    return ct.format_summary(summary, ledger)


def main() -> None:
    mcp.run()


if __name__ == "__main__":
    main()
