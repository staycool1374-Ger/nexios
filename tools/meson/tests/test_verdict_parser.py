#!/usr/bin/env python3
"""Verdict-contract tests for the Meson harness (issue #170, A1;
fragment-proof recovery issue #573 F21 close-out, Phase 2).

Usage:
    python3 tools/meson/tests/test_verdict_parser.py <builddir> <arch>

Exercises qemu_test.classify_verdict (the single source of truth — no
duplicated logic) over synthetic transcripts:
- a TEST SUMMARY with failures stays FAIL (never retried, never PASS)
- missing SUMMARY / zero S-lines / 0-0 counts are FAIL
  (TIMEOUT/QEMU_EXIT), never PASS
- an expected-panic marker plus its log line is PASS
- STALL-RECOVERED attaches only to a final PASS
- recovery anchors on the last PLANNED: (split banners tolerated);
  a key seen twice with different values, or an incoherent triple
  (PASSED+FAILED != EXECUTED), abstains with None (never a guess)
"""

import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from qemu_test import classify_verdict, recover_summary_from_serial  # noqa: E402

SUMMARY_PASS = """\
 ==============================
  TEST SUMMARY
   PLANNED:         22
   EXECUTED:        22
   TIME_ELAPSED_MS: 3665
   PASSED:          22
   FAILED:          0
=============================="""

SUMMARY_FAIL = SUMMARY_PASS.replace("FAILED:          0",
                                    "FAILED:          1").replace(
    "PASSED:          22", "PASSED:          21")


def main():
    """Run the verdict-contract cases."""
    if len(sys.argv) != 3:
        print("usage: test_verdict_parser.py <builddir> <arch>")
        return 2
    cases = [
        ("clean pass", SUMMARY_PASS, "ui",
         (0, "22", "0", "3665ms", "")),
        ("failing summary stays FAIL", SUMMARY_FAIL, "ui",
         (1, "21", "1", "3665ms", "")),
        ("empty log is NO_SUMMARY",
         "RESULT: QEMU_EXIT (no TEST SUMMARY)", "ui",
         (1, "0", "0", "0ms", " STATUS: NO_SUMMARY")),
        ("timeout verdict is TIMEOUT",
         "RESULT: TIMEOUT (120s, no summary)", "ui",
         (1, "0", "0", "0ms", " STATUS: TIMEOUT")),
        ("zero S-lines, timeout", "S: x foo\nRESULT: TIMEOUT", "ui",
         (1, "0", "0", "0ms", " STATUS: TIMEOUT")),
        ("expected panic passes",
         "RESULT: PASS (expected panic: test-main)\n", "testrunner",
         (0, "0", "0", "0ms", " STATUS: EXPECTED_PANIC_PASS")),
        ("panic without summary fails",
         "KERNEL PANIC: test\n", "ui",
         (1, "0", "0", "0ms", " STATUS: PANIC")),
        ("stall recovered attaches to pass",
         SUMMARY_PASS + "STALL-RECOVERED", "ui",
         (0, "22", "0", "3665ms", " STATUS: STALL-RECOVERED")),
        ("stall recovered never overrides fail", SUMMARY_FAIL, "ui",
         (1, "21", "1", "3665ms", "")),
        ("task_fpu empty is NO_TESTS_REGISTERED",
         "No tests registered\n", "task_fpu",
         (0, "0", "0", "0ms", " STATUS: NO_TESTS_REGISTERED")),
        # Issue #663: the empty gate is the policy marker AND the text AND
        # no panic — a non-task_fpu name proves the policy drives it.
        ("policy-marked empty class passes",
         "No tests registered\n", "sync_irq_guard",
         {"expected_empty": True},
         (0, "0", "0", "0ms", " STATUS: NO_TESTS_REGISTERED")),
        ("unmarked empty class fails closed",
         "No tests registered\n", "sync_irq_guard",
         {"expected_empty": False},
         (1, "0", "0", "0ms", " STATUS: NO_SUMMARY")),
        ("marked class with panic fails closed",
         "No tests registered\nKERNEL PANIC: x\n", "sync_irq_guard",
         {"expected_empty": True},
         (1, "0", "0", "0ms", " STATUS: PANIC")),
    ]
    failures = 0
    for case in cases:
        # 4-tuple = legacy 2-arg call; 5-tuple appends the classify_verdict
        # keyword dict (expected_empty) without touching existing tuples.
        if len(case) == 5:
            name, text, cls, kwargs, want = case
            got = classify_verdict(text, cls, **kwargs)
        else:
            name, text, cls, want = case
            got = classify_verdict(text, cls)
        if got != want:
            print("FAIL %s: got %r want %r" % (name, got, want))
            failures += 1
    recover_cases = [
        ("recover clean summary",
         SUMMARY_PASS,
         "RESULT: PASS (22 tests, test=3665 ms, failed=0) "
         "[serial-recovered]"),
        ("recover interleaved summary",
         SUMMARY_PASS.replace(
             "   EXECUTED:        22",
             "daemon_mgr: 'vfsd' elf::load denied, cannot restart\n"
             "   EXECUTED:        22\n"
             "elf::load denied for 'vfsd'",
         ),
         "RESULT: PASS (22 tests, test=3665 ms, failed=0) "
         "[serial-recovered]"),
        ("recover failing summary never passes",
         SUMMARY_FAIL,
         "RESULT: FAIL (planned=22 executed=22 failed=1) "
         "[serial-recovered]"),
        ("recover planned mismatch fails",
         SUMMARY_PASS.replace("   PLANNED:         22",
                              "   PLANNED:         27"),
         "RESULT: FAIL (planned=27 executed=22 failed=0) "
         "[serial-recovered]"),
        ("recover truncated block is no recovery",
         SUMMARY_PASS.split("   PASSED:")[0],
         None),
        ("recover no banner is no recovery",
         "S: x foo 1/1: PASS\n",
         None),
        ("recover empty file is no recovery", "", None),
        ("recover missing file is no recovery", None, None),
        ("recover ignores spam field after block",
         SUMMARY_FAIL + "\n==============================\n"
         "daemon: FAILED: 0\n",
         "RESULT: FAIL (planned=22 executed=22 failed=1) "
         "[serial-recovered]"),
        ("recover split banner with all fields intact",
         SUMMARY_PASS.replace(" TEST SUMMARY",
                              " TE[DAEMON]ST SUMMARY").replace(
             "   TIME_ELAPSED_MS: 3665",
             "daemon_mgr: 'vfsd' elf::load failed, cannot restart\n"
             "   TIME_ELAPSED_MS: 3665"),
         "RESULT: PASS (22 tests, test=3665 ms, failed=0) "
         "[serial-recovered]"),
        ("recover digit-free interleave prefix parses",
         SUMMARY_PASS.replace("   FAILED:          0",
                              "   FAILED:          [DAEMON] 0"),
         "RESULT: PASS (22 tests, test=3665 ms, failed=0) "
         "[serial-recovered]"),
        ("recover digit-free suffix after count parses",
         SUMMARY_PASS.replace(
             "   FAILED:          0",
             "   FAILED:          0  daemon_mgr: 'vfsd' restart "
             "denied"),
         "RESULT: PASS (22 tests, test=3665 ms, failed=0) "
         "[serial-recovered]"),
        ("recover digit-free suffix on failing block stays fail",
         SUMMARY_FAIL.replace(
             "   FAILED:          1",
             "   FAILED:          1  daemon_mgr: 'vfsd' restart "
             "denied"),
         "RESULT: FAIL (planned=22 executed=22 failed=1) "
         "[serial-recovered]"),
        ("recover split label abstains",
         SUMMARY_PASS.replace("   PASSED:          22",
                              "   PA[DAEMON]SSED:          22"),
         None),
        ("recover pools1 split executed proves quorum",
         "S: x a 1/2: PASS\nS: x b 2/2: PASS\n"
         "[TEST_END] ns=1 elapsed_ms=844\n"
         "==============================\n"
         " TEST SUMMARY\n"
         "==============================\n"
         "   PLANNED:         2\n"
         "   EXECUTED[DAEMON] 'elf-load' died (PID=9)\n"
         ":        2\n"
         "   TIME_ELAPSED_MS: 844\n"
         "   PASSED:          2\n"
         "   FAILED:          0\n"
         "==============================",
         "RESULT: PASS (2 tests, test=844 ms, failed=0) "
         "[serial-recovered]"),
        ("recover pools1 mid-label split proves quorum",
         "S: x a 1/2: PASS\nS: x b 2/2: PASS\n"
         "[TEST_END] ns=1 elapsed_ms=829\n"
         "   PLANNED:         2\n"
         "   EXECUTED:        2\n"
         "   TIME_ELAP[DAEMON] 'elf-load' died\n"
         "SED_MS: 829\n"
         "   PASSED:          2\n"
         "   FAILED:          0\n",
         "RESULT: PASS (2 tests, test=829 ms, failed=0) "
         "[serial-recovered]"),
        ("recover quorum fail stays fail",
         "S: x a 1/2: PASS\nS: x b 2/2: FAIL [LEAK: PMM +1]\n"
         "[TEST_END] ns=1 elapsed_ms=100\n"
         "   PLANNED:         2\n",
         "RESULT: FAIL (planned=2 executed=2 failed=1) "
         "[serial-recovered]"),
        ("recover quorum summary-executed conflict abstains",
         "S: x a 1/2: PASS\nS: x b 2/2: FAIL [LEAK: PMM +1]\n"
         "[TEST_END] ns=1 elapsed_ms=100\n"
         "   PLANNED:         2\n"
         "   EXECUTED:        9\n",
         None),
        ("recover quorum count mismatch abstains",
         "S: x a 1/2: PASS\n"
         "[TEST_END] ns=1 elapsed_ms=100\n"
         "   PLANNED:         2\n",
         None),
        ("recover quorum missing test-end abstains",
         "S: x a 1/1: PASS\n"
         "   PLANNED:         1\n",
         None),
        ("recover quorum panic abstains",
         "S: x a 1/1: PASS\n"
         "[TEST_END] ns=1 elapsed_ms=100\n"
         "   PLANNED:         1\n"
         "kernel panic: test\n",
         None),
        ("recover quorum zero s-lines abstains",
         "[TEST_END] ns=1 elapsed_ms=100\n"
         "   PLANNED:         2\n",
         None),
        ("recover digit-bearing prefix abstains",
         SUMMARY_PASS.replace("   FAILED:          0",
                              "   FAILED:   [DAEMON] pid=9 0"),
         None),
        ("recover trailing digit payload abstains",
         SUMMARY_PASS.replace("   FAILED:          0",
                              "   FAILED:          0 7"),
         None),
        ("recover duplicated planned abstains",
         SUMMARY_PASS + "\n   PLANNED:         27\n",
         None),
        ("recover incoherent triple abstains",
         SUMMARY_PASS.replace("   EXECUTED:        22",
                              "   EXECUTED:        23"),
         None),
        ("recover interleaved real failure stays fail",
         SUMMARY_FAIL.replace(
             "   EXECUTED:        22",
             "daemon_mgr: 'vfsd' elf::load failed, cannot restart\n"
             "   EXECUTED:        22\n"
             "elf::load failed for 'vfsd'",
         ),
         "RESULT: FAIL (planned=22 executed=22 failed=1) "
         "[serial-recovered]"),
        ("recover missing failed abstains",
         SUMMARY_PASS.split("   FAILED:")[0],
         None),
        ("recover zero executed abstains",
         SUMMARY_PASS.replace("   EXECUTED:        22",
                              "   EXECUTED:        0"),
         None),
    ]
    for name, text, want in recover_cases:
        if text is None:
            path = "/nonexistent-jarvis-recover-probe-%d" % len(name)
        else:
            with tempfile.NamedTemporaryFile(
                    mode="w", suffix=".log", delete=False,
                    encoding="utf-8") as handle:
                handle.write(text)
                path = handle.name
        try:
            got = recover_summary_from_serial(path)
        finally:
            if text is not None:
                Path(path).unlink()
        if got != want:
            print("FAIL %s: got %r want %r" % (name, got, want))
            failures += 1
    total = len(cases) + len(recover_cases)
    if failures:
        print("verdict-contract FAILED: %d/%d" % (failures, total))
        return 1
    print("verdict-contract PASSED: %d/%d" % (total, total))
    return 0


if __name__ == "__main__":
    sys.exit(main())
