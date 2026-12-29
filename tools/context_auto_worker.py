#!/usr/bin/env python3
"""Persistent JSONL worker for the NexIOS pre-LLM context plugin.

Protocol (one JSON object per line on stdin/stdout):
  request : {"op":"compress","text":"...","session":"...","agent":"...",
             "tool":"...","message_id":"..."}
  response: {"ok":true,"compressible":true,"marker":"...",
             "original_tokens":N,"dense_tokens":M,"saved_tokens":K,
             "sidecar":"/tmp/jarvis-context/auto-<sha>.dense", ...}

Compression is lossless densely; sidecars are content-addressed and logged to
the shared context-metrics ledger (kind=compress, tool=auto_context_hook).
The worker keeps a small in-memory cache so repeated model steps over the same
old tool output do not re-run lzma, while each model-call saving is still
recorded in the ledger.
"""

from __future__ import annotations

import hashlib
import json
import os
import sys
import tempfile
import time
from pathlib import Path
from typing import Any

TOOLS_DIR = Path(__file__).resolve().parent
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))
import context_tools as ct  # noqa: E402

MARKER_PREFIX = "[DENSELY-AUTO-COMPRESSED"
_CACHE: dict[str, tuple[str, int, int]] = {}
_CACHE_MAX = 64


def _cache_dir() -> Path:
    path = Path(os.environ.get("NEXIOS_CONTEXT_DIR", "/tmp/jarvis-context")).expanduser()
    path.mkdir(parents=True, exist_ok=True)
    return path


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


def _marker(
    original_tokens: int,
    dense_tokens: int,
    sha: str,
    sidecar: Path,
) -> str:
    saved = original_tokens - dense_tokens
    return (
        f"{MARKER_PREFIX} old tool output: {original_tokens} -> {dense_tokens} "
        f"tokens (saved {saved}); sha256={sha}; sidecar={sidecar}]\n"
        "[Original omitted from THIS model request only; persisted transcript "
        "is unchanged. Recover exact lines with context MCP tools: "
        f'densely_expand(payload_file="{sidecar}", start_line=..., '
        f'end_line=...) or densely_search(pattern="...", '
        f'payload_file="{sidecar}").]'
    )


def _compress(request: dict[str, Any]) -> dict[str, Any]:
    text = request.get("text")
    if not isinstance(text, str) or not text:
        return {"ok": True, "compressible": False, "reason": "empty"}
    if text.startswith(MARKER_PREFIX):
        return {"ok": True, "compressible": False, "reason": "already_marked"}
    started = time.perf_counter()
    sha = hashlib.sha256(text.encode("utf-8")).hexdigest()[:16]
    cached = _CACHE.get(sha)
    if cached is not None and cached[0] == text:
        payload, original_tokens, dense_tokens = cached
    else:
        original_tokens = ct.token_count(text)
        min_tokens = int(os.environ.get("NEXIOS_CONTEXT_AUTO_MIN_TOKENS", "1500"))
        if original_tokens < min_tokens:
            return {
                "ok": True,
                "compressible": False,
                "reason": "below_threshold",
                "original_tokens": original_tokens,
            }
        payload = ct.lossless_compress(text)
        dense_tokens = ct.token_count(payload)
        if len(_CACHE) >= _CACHE_MAX:
            _CACHE.pop(next(iter(_CACHE)))
        _CACHE[sha] = (payload, original_tokens, dense_tokens)
    min_saved = int(os.environ.get("NEXIOS_CONTEXT_AUTO_MIN_SAVED", "200"))
    sidecar = _cache_dir() / f"auto-{sha}.dense"
    if not sidecar.is_file():
        _write_atomic(sidecar, payload)
    session = str(request.get("session") or "")
    tool = str(request.get("tool") or "unknown")
    message_id = str(request.get("message_id") or "")
    agent = request.get("agent")
    marker = _marker(original_tokens, dense_tokens, sha, sidecar)
    marker_tokens = max(1, ct.token_count(marker))
    effective_saved = original_tokens - marker_tokens
    if effective_saved < min_saved:
        return {
            "ok": True,
            "compressible": False,
            "reason": "marker_not_worth_it",
            "original_tokens": original_tokens,
            "dense_tokens": dense_tokens,
            "marker_tokens": marker_tokens,
        }
    ct.record_event(
        "compress",
        "auto_context_hook",
        original_tokens=original_tokens,
        output_tokens=marker_tokens,
        saved_tokens=effective_saved,
        original_chars=len(text),
        output_chars=len(marker),
        source=f"auto:{tool}:{session}" if session else f"auto:{tool}",
        artifact=str(sidecar),
        sha256=sha,
        duration_ms=(time.perf_counter() - started) * 1000.0,
        agent=str(agent) if agent else None,
        extra={
            "session": session,
            "tool": tool,
            "message_id": message_id,
            "payload_tokens": dense_tokens,
            "payload_chars": len(payload),
        },
    )
    return {
        "ok": True,
        "compressible": True,
        "marker": marker,
        "original_tokens": original_tokens,
        "dense_tokens": dense_tokens,
        "marker_tokens": marker_tokens,
        "saved_tokens": effective_saved,
        "sidecar": str(sidecar),
    }


def main() -> int:
    for raw in sys.stdin:
        raw = raw.strip()
        if not raw:
            continue
        try:
            request = json.loads(raw)
        except ValueError as exc:
            response: dict[str, Any] = {"ok": False, "error": f"bad json: {exc}"}
        else:
            try:
                op = str(request.get("op") or "compress")
                if op == "ping":
                    response = {"ok": True, "pong": True}
                elif op == "shutdown":
                    response = {"ok": True, "closing": True}
                    if "id" in request:
                        response["id"] = request["id"]
                    sys.stdout.write(json.dumps(response, separators=(",", ":")) + "\n")
                    sys.stdout.flush()
                    return 0
                elif op == "compress":
                    response = _compress(request)
                else:
                    response = {"ok": False, "error": f"unknown op: {op}"}
            except Exception as exc:  # noqa: BLE001 - worker must stay alive
                response = {"ok": False, "error": f"{type(exc).__name__}: {exc}"}
            if isinstance(request, dict) and "id" in request:
                response["id"] = request["id"]
        sys.stdout.write(json.dumps(response, ensure_ascii=False, separators=(",", ":")) + "\n")
        sys.stdout.flush()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
