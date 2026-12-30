#!/usr/bin/env python3
"""Host fixture: frozen release-profile gate (issue #49 WP1).

Exercises tools/check-config.py --release-profile against the shipping header
and manifest plus negative probes on temp copies. Stdlib only; the working-tree
header and manifest are never modified (sha256 asserted).
"""

import hashlib
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent.parent
CHECK = REPO / "tools" / "check-config.py"
HEADER = REPO / "src" / "kernel" / "nexios_config.h"
MANIFEST = REPO / "tools" / "meson" / "release-profile.tsv"
SPECS = (REPO / "docs" / "specs" / "microkernel-transition.md",
         REPO / "docs" / "specs" / "configuration.md")
ARCHES = ("x86_64", "aarch64", "riscv64")


def run_cfg(header, arch, build="release", manifest=None, omit_build=False):
    cmd = [sys.executable, str(CHECK), "--nexios-config", str(header),
           "--arch", arch]
    if not omit_build:
        cmd += ["--build", build]
    if manifest is not None:
        cmd += ["--release-profile", str(manifest)]
    proc = subprocess.run(cmd, capture_output=True, text=True, cwd=str(REPO))
    return proc.returncode, proc.stdout + proc.stderr


def require_fail(header, arch, needle, label, build="release", manifest=None):
    rc, out = run_cfg(header, arch, build, manifest)
    if rc != 1:
        print(f"FAIL {label}: rc={rc} want 1\n{out}")
        return False
    if needle not in out:
        print(f"FAIL {label}: missing '{needle}'\n{out}")
        return False
    return True


def main():
    header_sha = hashlib.sha256(HEADER.read_bytes()).hexdigest()
    manifest_sha = hashlib.sha256(MANIFEST.read_bytes()).hexdigest()
    header_text = HEADER.read_text()
    manifest_text = MANIFEST.read_text()
    manifest_knobs = sorted({p.split("|")[1].strip()
                             for p in manifest_text.splitlines()
                             if p.strip() and not p.strip().startswith("#")
                             and p.split("|")[1].strip() != "-"})

    # (a) baseline: 3 arches x release/debug
    for arch in ARCHES:
        for build in ("release", "debug"):
            rc, out = run_cfg(HEADER, arch, build)
            if rc != 0:
                print(f"FAIL baseline {arch} {build}: rc={rc}\n{out}")
                return 1

    with tempfile.TemporaryDirectory() as tmp:
        tmpdir = Path(tmp)

        def hdr_case(name, text):
            p = tmpdir / f"{name}.h"
            p.write_text(text)
            return p

        def mf_case(name, text):
            p = tmpdir / f"{name}.tsv"
            p.write_text(text)
            return p

        # (b) ENFORCED drift
        t = hdr_case("enforced", header_text.replace(
            "#define CONFIG_TIMER_SRV 1", "#define CONFIG_TIMER_SRV 0", 1))
        if not require_fail(t, "x86_64",
                            "ERROR: release profile mismatch: "
                            "CONFIG_TIMER_SRV[x86_64] release effective=0 "
                            "expected=1 (status=ENFORCED owner_wp=WP1)",
                            "enforced drift"):
            return 1
        t = hdr_case("enforced_vfs", header_text.replace(
            "#define CONFIG_VFS_SRV 1", "#define CONFIG_VFS_SRV 0", 1))
        if not require_fail(t, "x86_64",
                            "ERROR: release profile mismatch: "
                            "CONFIG_VFS_SRV[x86_64] release effective=0 "
                            "expected=1 (status=ENFORCED owner_wp=WP1)",
                            "enforced VFS drift"):
            return 1

        # (c) silent PENDING flip
        t = hdr_case("pending", header_text.replace(
            "#define CONFIG_PROC_MGR 0", "#define CONFIG_PROC_MGR 1", 1))
        if not require_fail(t, "x86_64",
                            "ERROR: release profile mismatch: "
                            "CONFIG_PROC_MGR[x86_64] release effective=1 "
                            "expected=0 (status=PENDING:WP3 owner_wp=WP3)",
                            "silent pending flip"):
            return 1

        # (d1) HARD_ERROR guard stripped (only line 875)
        lines = header_text.splitlines()
        guard_idx = next(i for i, l in enumerate(lines)
                         if "#error \"CONFIG_TERM_SRV retired" in l)
        t = hdr_case("no_guard", "\n".join(
            l for i, l in enumerate(lines) if i != guard_idx) + "\n")
        if not require_fail(t, "x86_64",
                            "ERROR: release profile: HARD_ERROR row "
                            "CONFIG_TERM_SRV has no active #error guard "
                            "in header", "HARD_ERROR guard stripped"):
            return 1

        # (d2) HARD_ERROR knob defined
        t = hdr_case("term_defined", header_text + "\n#define CONFIG_TERM_SRV 1\n")
        if not require_fail(t, "x86_64",
                            "ERROR: release profile mismatch: "
                            "CONFIG_TERM_SRV[x86_64]", "HARD_ERROR knob defined"):
            return 1

        # (d3) new master switch in header without manifest row
        t = hdr_case("new_master", header_text +
                     "\n/// Master switch for test\n"
                     "#ifndef CONFIG_NEW_PROFILE_KNOB\n"
                     "#define CONFIG_NEW_PROFILE_KNOB 1\n#endif\n")
        if not require_fail(t, "x86_64",
                            "ERROR: release profile coverage: "
                            "CONFIG_NEW_PROFILE_KNOB missing from manifest",
                            "new master switch coverage"):
            return 1

        # (d4) stale exclusion
        t = hdr_case("stale_excl", "\n".join(
            l for l in header_text.splitlines()
            if "Master switch for timed park" not in l) + "\n")
        if not require_fail(t, "x86_64",
                            "ERROR: release profile coverage: stale exclusion "
                            "CONFIG_LOCK_PARK_ENABLE not discovered",
                            "stale exclusion"):
            return 1

        # (d5) malformed / duplicate / any+arch mix / unknown status / owner / knob
        bad_rows = [
            ("malformed", "vfs|CONFIG_VFS_SRV|any|1|1\n", "expected 12 fields"),
            ("duplicate",
             "vfs|CONFIG_VFS_SRV|any|1|1|1|ENFORCED|WP1|-|-|tick|hard-error\n",
             "duplicate (knob, arch)"),
            ("mix",
             "kbd|CONFIG_DRIVER_PD_KBD|any|1|1|1|ENFORCED|WP1|-|-|SDF|pending:WP9\n",
             "mixes 'any' and per-arch rows"),
            ("status",
             "vfs|CONFIG_VFS_SRV|any|1|1|1|BOGUS|WP1|-|-|tick|hard-error\n",
             "invalid status 'BOGUS'"),
            ("owner",
             "proc|CONFIG_PROC_MGR|any|1|0|1|PENDING:WP9|WP3|-|-|mech|pending:WP3\n",
             "PENDING owner_wp 'WP3' must equal 'WP9'"),
            ("unknown",
             "vfs|CONFIG_NOT_A_KNOB|any|0|0|0|TEST_ONLY|WP1|-|-|none|test-only\n",
             "unknown knob CONFIG_NOT_A_KNOB"),
        ]
        for name, row, needle in bad_rows:
            m = mf_case(name, manifest_text + row + "\n")
            if not require_fail(HEADER, "x86_64",
                                "ERROR: release profile manifest:",
                                f"manifest {name}", manifest=m):
                return 1
            rc, out = run_cfg(HEADER, "x86_64", manifest=m)
            if needle not in out:
                print(f"FAIL manifest {name}: missing '{needle}'\n{out}")
                return 1

        # (e) debug-branch mismatch
        t = hdr_case("debug_mismatch", header_text.replace(
            "#define CONFIG_PROC_MGR 1", "#define CONFIG_PROC_MGR 0", 1))
        if not require_fail(t, "x86_64",
                            "ERROR: release profile debug mismatch: "
                            "CONFIG_PROC_MGR[x86_64] debug effective=0 "
                            "expected=1", "debug branch mismatch",
                            build="debug"):
            return 1

        # (g) --build default equals explicit release
        rc0, out0 = run_cfg(HEADER, "x86_64", omit_build=True)
        rc1, out1 = run_cfg(HEADER, "x86_64", build="release")
        if rc0 != rc1 or out0 != out1:
            print("FAIL default --build differs from --build release")
            return 1

    # (f) docs parity smoke (whole-document substring, not matrix-table proof)
    docs_text = "\n".join(p.read_text() for p in SPECS)
    for knob in manifest_knobs:
        if knob not in docs_text:
            print(f"FAIL docs parity: {knob} missing from spec docs")
            return 1

    if hashlib.sha256(HEADER.read_bytes()).hexdigest() != header_sha or \
            hashlib.sha256(MANIFEST.read_bytes()).hexdigest() != manifest_sha:
        print("FAIL working-tree header or manifest was modified")
        return 1
    print("test_release_profile_gate: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
