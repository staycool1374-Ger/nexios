#!/usr/bin/env python3
"""Non-test run_target implementations (issue #170 Phase 6).

Usage:
    python3 tools/meson/run_checks.py <name> [arch] [--stamp <path>]

`--stamp` is picolibc-only; relative paths resolve against the process cwd
(Meson custom_target cwd is the builddir root), and the stamp file is
written only after tools/build-picolibc.sh succeeds.

Each entry mirrors the corresponding Make target with absolute paths
(run_targets execute with cwd=builddir, so no relative paths allowed).
Environment overrides where Make has them; see --help text.
"""

import os
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent


def run(cmd, **kwargs):
    """Run a command from the repo root, echoing it first."""
    print("  %-7s %s" % ("RUN", " ".join(str(c) for c in cmd)), flush=True)
    kwargs.setdefault("cwd", str(REPO))
    subprocess.run(cmd, check=True, **kwargs)


def check_config(_arch):
    """Mirror `make check-config` (validates nexios_config.h)."""
    run([sys.executable, str(REPO / "tools" / "check-config.py")],
        env={**os.environ, "ARCH": "x86_64"})


def test_policy_check(_arch):
    """Mirror `make test-policy-check` (awk validate + oracle tests)."""
    run(["awk", "-f", str(REPO / "tools" / "test-policy.awk"),
         "-v", "validate=1", str(REPO / "tools" / "test-policy.tsv")],
        cwd=str(REPO))
    run(["bash", str(REPO / "tools" / "test-policy-test.sh")],
        cwd=str(REPO))
    run(["bash", str(REPO / "tools" / "log-verdict-test.sh")],
        cwd=str(REPO))


def audit(_arch):
    """Mirror `make audit HPP=.. CPP=..` (needs MESON_AUDIT_HPP/CPP)."""
    hpp = os.environ.get("MESON_AUDIT_HPP", "")
    cpp = os.environ.get("MESON_AUDIT_CPP", "")
    if not hpp or not cpp:
        print("audit needs MESON_AUDIT_HPP and MESON_AUDIT_CPP "
              "(mirrors make audit HPP=.. CPP=..)")
        return 2
    run([sys.executable, str(REPO / "tools" / "audit_module.py"), hpp, cpp])
    return 0


def picolibc(_arch, stamp_path=None):
    """Mirror the `picolibc` target (sysroot build, pinned version)."""
    version = "1.8.12"
    lines = (REPO / "meson.options").read_text().splitlines()
    for i, line in enumerate(lines):
        if "picolibc_version" not in line:
            continue
        # The pin lives on the `value : 'x.y.z',` line after the option;
        # the option line itself carries no version token.
        for probe in lines[i:i + 2]:
            for token in probe.replace("'", " ").replace('"', " ").split():
                if token and token[0].isdigit() and "." in token:
                    version = token.rstrip(",")
    env = dict(os.environ, PICOLIBC_VERSION=version)
    stamp = None
    if stamp_path is not None:
        stamp = Path(stamp_path)
        if not stamp.is_absolute():
            stamp = Path.cwd() / stamp
        if stamp.is_dir():
            print("error: --stamp path is a directory: %s" % stamp,
                  file=sys.stderr)
            return 1
        tmp = Path(str(stamp) + ".tmp")
        try:
            stamp.unlink(missing_ok=True)
            tmp.unlink(missing_ok=True)
        except OSError as exc:
            print("error: cannot clear stamp %s: %s" % (stamp, exc),
                  file=sys.stderr)
            return 1
    try:
        run(["sh", str(REPO / "tools" / "build-picolibc.sh")], env=env,
            cwd=str(REPO))
    except (subprocess.CalledProcessError, OSError) as exc:
        suffix = " (sysroot-stamp NOT written)" if stamp_path is not None else ""
        print("error: picolibc build failed: %s%s" % (exc, suffix),
              file=sys.stderr)
        return 1
    if stamp_path is not None:
        tmp = Path(str(stamp) + ".tmp")
        try:
            stamp.parent.mkdir(parents=True, exist_ok=True)
            tmp.write_text("picolibc %s sysroot built\n" % version,
                           encoding="utf-8")
            os.replace(str(tmp), str(stamp))
        except OSError as exc:
            try:
                tmp.unlink(missing_ok=True)
            except OSError:
                pass
            print("error: cannot write stamp %s: %s "
                  "(sysroot-stamp NOT written)" % (stamp, exc),
                  file=sys.stderr)
            return 1
    return 0


def user_rust_hello(_arch):
    """Mirror `make user-rust-hello` (x86_64 only, needs bootstrapped toolchain)."""
    if _arch != "x86_64":
        print("user-rust-hello: x86_64 only, skipping")
        return 0
    cargo_home = REPO / "build" / "cargo"
    cargo = cargo_home / "bin" / "cargo"
    if not cargo.exists():
        print("RUST toolchain not bootstrapped: run the one-time rustup-init "
              "command in docs/specs/rust-userspace.md section 2, then retry.")
        return 1
    env = dict(os.environ,
               RUSTUP_HOME=str(REPO / "build" / "rustup"),
               CARGO_HOME=str(cargo_home),
               PATH=str(cargo_home / "bin") + os.pathsep + os.environ.get("PATH", ""),
               RUSTFLAGS="-C link-arg=-z -C link-arg=max-page-size=0x1000")
    run([str(cargo), "build",
         "--manifest-path", str(REPO / "user" / "rust-hello" / "Cargo.toml"),
         "--target", str(REPO / "rust-targets" / "x86_64-nexios.json"),
         "-Z", "build-std=core", "-Z", "json-target-spec", "--release",
         "--target-dir", str(REPO / "build" / "rust-target"),
         "--locked"], env=env, cwd=str(REPO))
    out = REPO / "build" / "user" / "rust-hello.elf"
    out.parent.mkdir(parents=True, exist_ok=True)
    import shutil
    shutil.copy2(REPO / "build" / "rust-target" / "x86_64-nexios" /
                 "release" / "rust-hello.elf", out)
    return 0


ACTIONS = {
    "check-config": check_config,
    "test-policy-check": test_policy_check,
    "audit": audit,
    "picolibc": picolibc,
    "user-rust-hello": user_rust_hello,
}


def main():
    """Dispatch one named check."""
    usage = "usage: run_checks.py {%s} [arch] [--stamp <path>]" % (
        "|".join(sorted(ACTIONS)))
    args = sys.argv[1:]
    if not args or args[0] not in ACTIONS:
        print(usage)
        return 2
    name = args[0]
    arch = None
    stamp = None
    rest = args[1:]
    i = 0
    while i < len(rest):
        tok = rest[i]
        if tok == "--stamp":
            if stamp is not None or i + 1 >= len(rest):
                print(usage)
                return 2
            val = rest[i + 1]
            if not val or val.startswith("-"):
                print(usage)
                return 2
            stamp = val
            i += 2
            continue
        if tok.startswith("-"):
            print(usage)
            return 2
        if arch is not None:
            print(usage)
            return 2
        arch = tok
        i += 1
    if stamp is not None and name != "picolibc":
        print(usage)
        return 2
    if arch is None:
        arch = "x86_64"
    if name == "picolibc" and stamp is not None:
        return picolibc(arch, stamp)
    return ACTIONS[name](arch)


if __name__ == "__main__":
    sys.exit(main())
