#!/usr/bin/env python3
"""Host fixture: dead CONFIG_MEMPOOL_* names are hard errors (F21, #573).

Proves all three dead names are hard errors on resurrection, and that
the shipping header passes. Stdlib only; tempdir copies only (the
working-tree header is never modified — asserted). Accepts and ignores
the harness argv (builddir, arch) like the sibling fixtures.
"""

import hashlib
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent.parent
CHECK = REPO / "tools" / "check-config.py"
HEADER = REPO / "src" / "kernel" / "nexios_config.h"
DEAD = (
    "CONFIG_MEMPOOL_NUM_POOLS",
    "CONFIG_MEMPOOL_BLOCK_SIZES",
    "CONFIG_MEMPOOL_BLOCK_COUNTS",
)


def run_cfg(header, arch):
    proc = subprocess.run(
        [sys.executable, str(CHECK), "--nexios-config", str(header),
         "--arch", arch],
        capture_output=True, text=True, cwd=str(REPO))
    return proc.returncode, proc.stdout


def main():
    arch = sys.argv[2] if len(sys.argv) > 2 else "x86_64"
    baseline = hashlib.sha256(HEADER.read_bytes()).hexdigest()
    rc, out = run_cfg(HEADER, arch)
    if rc != 0:
        print("FAIL baseline rc=%d\n%s" % (rc, out))
        return 1
    for name in DEAD:
        with tempfile.TemporaryDirectory() as tmpdir:
            probe = Path(tmpdir) / "nexios_config.h"
            probe.write_bytes(
                HEADER.read_bytes() + ("\n#define %s 1\n" % name).encode())
            rc, out = run_cfg(probe, arch)
            if rc != 1:
                print("FAIL %s: rc=%d want 1\n%s" % (name, rc, out))
                return 1
            if ("%s is dead (F21)" % name) not in out:
                print("FAIL %s: exact message missing\n%s" % (name, out))
                return 1
    if hashlib.sha256(HEADER.read_bytes()).hexdigest() != baseline:
        print("FAIL working-tree header was modified")
        return 1
    print("test_check_config_dead: PASS (4 runs)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
