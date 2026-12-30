#!/usr/bin/env python3
"""Validation tests for tools/context_tools.py (densely + supercompress).

Run with the repo virtualenv:
    .venv/bin/python tools/test_context_tools.py
"""

from __future__ import annotations

import io
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import context_mcp_server  # noqa: E402
import context_tools  # noqa: E402

SAMPLE = "\n".join(
    f"// kernel module {i}: scheduler tick path, task switch {i * 17}"
    for i in range(160)
)
CONTEXT = "\n".join(
    f"line {i}: handler detail alpha beta gamma " + ("padding " * 12)
    for i in range(300)
)


class DenselyTests(unittest.TestCase):
    def test_lossless_roundtrip(self) -> None:
        text = SAMPLE + "\nunicode: \u00e4\u00f6\u00fc \u2713\n"
        payload = context_tools.lossless_compress(text)
        self.assertTrue(payload.startswith("DENSE"))
        self.assertLess(len(payload), len(text))
        self.assertEqual(context_tools.lossless_decompress(payload), text)

    def test_tampered_payload_rejected(self) -> None:
        payload = context_tools.lossless_compress(SAMPLE)
        tampered = payload[:-8] + "xyz12345"
        with self.assertRaises(ValueError):
            context_tools.lossless_decompress(tampered)


class SuperCompressTests(unittest.TestCase):
    def test_trim_context(self) -> None:
        result = context_tools.trim_context(
            CONTEXT,
            "What does line 250 do?",
            budget_ratio=0.35,
        )
        self.assertTrue(result.compressed_text.strip())
        self.assertGreater(result.kept_tokens, 0)
        self.assertLessEqual(result.kept_tokens, result.original_tokens)


class McpServerToolTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.cache = Path(self.tmp.name) / "cache"
        self.ledger = Path(self.tmp.name) / "metrics.jsonl"
        self.env = mock.patch.dict(
            os.environ,
            {
                "NEXIOS_CONTEXT_DIR": str(self.cache),
                "NEXIOS_CONTEXT_LEDGER": str(self.ledger),
            },
        )
        self.env.start()
        self.source = Path(self.tmp.name) / "artifact.txt"
        self.text = "\n".join(
            f"line {i}: scheduler tick detail " + "payload " * 8
            for i in range(180)
        )
        self.source.write_text(self.text, encoding="utf-8")

    def tearDown(self) -> None:
        self.env.stop()
        self.tmp.cleanup()

    def test_dense_compress_search_expand_and_freshness(self) -> None:
        out = context_mcp_server.densely_compress_file(str(self.source))
        self.assertIn("TOKENS:", out)
        self.assertIn("SIDECAR:", out)
        sidecar = next(line.split("SIDECAR: ", 1)[1].split(" ", 1)[0]
                       for line in out.splitlines() if line.startswith("SIDECAR:"))
        self.assertTrue(Path(sidecar).is_file())
        status = context_mcp_server.context_status(str(self.source))
        self.assertIn("DENSE: FRESH", status)
        self.assertIn("VERDICT: FRESH", status)

        hits = context_mcp_server.densely_search("line 170:", payload_file=sidecar)
        self.assertIn("line 170:", hits)
        self.assertNotIn("line 0:", hits)

        expanded = context_mcp_server.densely_expand(
            payload_file=sidecar, start_line=171, end_line=171
        )
        self.assertIn("line 170:", expanded)
        self.assertNotIn("line 171:", expanded)

        self.source.write_text(self.text + "\nchanged\n", encoding="utf-8")
        stale = context_mcp_server.context_status(str(self.source))
        self.assertIn("DENSE: STALE", stale)
        self.assertIn("VERDICT: REFRESH_REQUIRED", stale)

        refreshed = context_mcp_server.densely_compress_file(str(self.source))
        self.assertIn("TOKENS:", refreshed)
        fresh = context_mcp_server.context_status(str(self.source))
        self.assertIn("DENSE: FRESH", fresh)

    def test_supercompress_trim_and_question_freshness(self) -> None:
        question = "What does line 120 contain?"
        out = context_mcp_server.supercompress_trim_file(
            str(self.source), question, budget_ratio=0.35
        )
        self.assertIn("POLICY:", out)
        self.assertIn("TRIMMED_FILE:", out)
        self.assertIn(f"QUESTION: {question}", out)
        status = context_mcp_server.context_status(str(self.source), question)
        self.assertIn("TRIM: FRESH", status)
        self.assertIn("TRIM(question): FRESH", status)
        self.assertIn("VERDICT: FRESH", status)
        other = context_mcp_server.context_status(str(self.source), "other question")
        self.assertIn("TRIM(question): MISSING", other)

    def test_performance_ledger_and_stats(self) -> None:
        compressed = context_mcp_server.densely_compress_file(str(self.source))
        self.assertIn("TOKENS:", compressed)
        sidecar = next(line.split("SIDECAR: ", 1)[1].split(" ", 1)[0]
                       for line in compressed.splitlines() if line.startswith("SIDECAR:"))
        context_mcp_server.densely_search("line 10:", payload_file=sidecar)
        context_mcp_server.densely_expand(
            payload_file=sidecar, start_line=1, end_line=2
        )
        context_mcp_server.supercompress_trim_file(
            str(self.source), "What does line 120 contain?", budget_ratio=0.35
        )

        events = context_tools.load_events(ledger=self.ledger)
        kinds = [event["kind"] for event in events]
        self.assertIn("compress", kinds)
        self.assertIn("search", kinds)
        self.assertIn("expand", kinds)
        self.assertIn("trim", kinds)
        self.assertTrue(all(event.get("agent") for event in events))
        self.assertTrue(all(event.get("duration_ms", 0) >= 0 for event in events))

        summary = context_tools.summarize_events(events)
        self.assertGreater(summary["gross_saved_tokens"], 0)
        self.assertGreater(summary["restored_tokens"], 0)
        self.assertEqual(
            summary["net_saved_tokens"],
            summary["gross_saved_tokens"] - summary["restored_tokens"],
        )
        # Totals must match the per-tool and per-agent breakdowns exactly.
        self.assertEqual(
            summary["original_tokens"],
            sum(bucket["original_tokens"] for bucket in summary["by_tool"].values()),
        )
        self.assertEqual(
            summary["gross_saved_tokens"],
            sum(bucket["saved_tokens"] for bucket in summary["by_tool"].values()),
        )
        self.assertEqual(
            summary["gross_saved_tokens"],
            sum(bucket["saved_tokens"] for bucket in summary["by_agent"].values()),
        )

        report = context_mcp_server.context_stats()
        self.assertIn("EVENTS:", report)
        self.assertIn("gross saved", report)
        self.assertIn("NET SAVED:", report)

        captured = io.StringIO()
        with mock.patch("sys.stdout", captured):
            json_report = context_tools.main(
                ["stats", "--json", "--ledger", str(self.ledger)]
            )
        self.assertEqual(json_report, 0)
        self.assertIn('"net_saved_tokens"', captured.getvalue())


class CliTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.ledger = Path(self.tmp.name) / "metrics.jsonl"
        self.env = mock.patch.dict(
            os.environ, {"NEXIOS_CONTEXT_LEDGER": str(self.ledger)}
        )
        self.env.start()

    def tearDown(self) -> None:
        self.env.stop()
        self.tmp.cleanup()
    def _run(self, *args: str) -> subprocess.CompletedProcess[str]:
        tool = Path(__file__).resolve().parent / "context_tools.py"
        return subprocess.run(
            [sys.executable, str(tool), *args],
            capture_output=True,
            text=True,
            check=False,
        )

    def test_cli_compress_decompress(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "input.txt"
            payload = Path(tmp) / "payload.dense"
            restored = Path(tmp) / "restored.txt"
            src.write_text(SAMPLE, encoding="utf-8")

            cp = self._run("compress", str(src), "-o", str(payload))
            self.assertEqual(cp.returncode, 0, cp.stderr)
            self.assertTrue(payload.read_text(encoding="utf-8").startswith("DENSE"))

            dp = self._run("decompress", str(payload), "-o", str(restored))
            self.assertEqual(dp.returncode, 0, dp.stderr)
            self.assertEqual(restored.read_text(encoding="utf-8"), SAMPLE)

            stats = self._run("stats", "--ledger", str(self.ledger))
            self.assertEqual(stats.returncode, 0, stats.stderr)
            self.assertIn("EVENTS:", stats.stdout)
            self.assertIn("NET SAVED:", stats.stdout)

    def test_cli_trim_and_roundtrip(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "context.txt"
            out = Path(tmp) / "trimmed.txt"
            src.write_text(CONTEXT, encoding="utf-8")

            tp = self._run(
                "trim", str(src), "What does line 250 do?",
                "-o", str(out), "--budget-ratio", "0.35",
            )
            self.assertEqual(tp.returncode, 0, tp.stderr)
            self.assertTrue(out.read_text(encoding="utf-8").strip())

            rp = self._run("roundtrip", str(src))
            self.assertEqual(rp.returncode, 0, rp.stderr)
            self.assertIn("ok:", rp.stdout)


if __name__ == "__main__":
    unittest.main(verbosity=2)
