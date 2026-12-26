#!/usr/bin/env python3
"""Single-class QEMU runner for the Meson build (issue #170, Phase 4).

Mirrors `make execute-test` / `_do_execute_test` / `_run_test_qemu`
(Makefile:1123/1136/1446) and the run_all_classes.sh verdict contract
exactly, so existing history/test tooling keeps working unchanged:

  python3 tools/meson/qemu_test.py --arch ARCH --build debug|release
      --class CLASS [--builddir DIR] [--dump-counts]

Steps: resolve policy via tools/test-policy.awk (single source of truth),
map selftest, write test-config, `meson configure -Dtest_class` +
`meson compile`, assert the baked config, boot the built image
(builddir ISO for x86_64, ELF/BIN paths otherwise), run expect +
watchdog with stall-retry, print the Make-compatible verdict block.
Exit 0 on PASS, 1 otherwise. `none` is refused (use the run_* targets).
"""

import argparse
import codecs
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
POLICY_TSV = REPO / "tools" / "test-policy.tsv"
POLICY_AWK = REPO / "tools" / "test-policy.awk"
RUN_TEST_EXP = REPO / "tools" / "run-test.exp"
QEMU_FILE_LOG = REPO / "tools" / "qemu-file-log.sh"
GEN_TEST_CONFIG = REPO / "tools" / "meson" / "gen_test_config.py"
TEST_HISTORY = REPO / "tools" / "meson" / "test_history.py"

SELFTEST_CLASSES = {
    "x86_64": ["safe"],
    "aarch64": ["arch_aarch64", "configuration_build", "hal",
                "hal_timer", "irq_early_std", "memory_page_tables",
                "memory_vmm", "timing_core"],
    "riscv64": ["configuration_build", "hal_timer", "irq_early_std",
                "memory_page_tables", "memory_vmm", "timing_core",
                "scheduler_zombie"],
}

QEMU_SYSTEM = {
    "x86_64": "qemu-system-x86_64",
    "aarch64": "qemu-system-aarch64",
    "riscv64": "qemu-system-riscv64",
}


def policy(arch, cls, key):
    """Resolve one policy value via awk (fail loud on empty)."""
    out = subprocess.run(
        ["awk", "-f", str(POLICY_AWK), "-v", "arch=%s" % arch,
         "-v", "class=%s" % cls, "-v", "key=%s" % key,
         str(POLICY_TSV)],
        capture_output=True, text=True, check=False,
    )
    value = out.stdout.strip()
    if out.returncode != 0 or not value:
        raise SystemExit("ERROR: test-policy: no %s for class=%s ARCH=%s"
                         % (key, cls, arch))
    return value


def checkout_tag():
    """Per-checkout tag (mirrors Make CHECKOUT_TAG + issue #372 rules)."""
    name = REPO.name
    tag = re.sub(r"[^A-Za-z0-9_]", "_", name) or "checkout"
    return tag


def find_ovmf():
    """Locate OVMF firmware (mirrors the Makefile/OVMF_CODE search)."""
    candidates = [
        "/opt/homebrew/Cellar/qemu",
        "/usr/share/qemu",
        "/usr/local/share/qemu",
    ]
    for base in candidates:
        for path in sorted(Path(base).rglob("edk2-x86_64-code.fd")):
            return str(path)
    # Ubuntu ovmf package layout has no edk2-*.fd names: probe the real
    # CODE-image paths the distro package installs (mirrors the CI
    # "Locate OVMF firmware" step; observed on ubuntu-24.04 runners:
    # /usr/share/ovmf/OVMF.fd present, run 40526115948). Exact edk2
    # name above stays preferred; these are same-shape CODE fallbacks.
    # No _secboot variants: an enforced-secure-boot image would refuse
    # the unsigned test ISO.
    for path in (
        "/usr/share/OVMF/OVMF_CODE.fd",
        "/usr/share/OVMF/OVMF_CODE_4M.fd",
        "/usr/share/ovmf/OVMF.fd",
        "/usr/share/qemu/OVMF.fd",
        "/usr/share/OVMF/OVMF.fd",
    ):
        if Path(path).is_file():
            return path
    return None
    return ""


def _fb_devices():
    """virtio-gpu + ramfb unless disabled via environment (Make parity).

    QEMU_FB_GPU / QEMU_FB_RAMFB unset (or set to the default device spec)
    keep the backend; setting either to the empty string disables it.
    """
    args = []
    for var, default in (("QEMU_FB_GPU", "-device virtio-gpu-device"),
                         ("QEMU_FB_RAMFB", "-device ramfb")):
        spec = os.environ.get(var, default)
        if spec.strip():
            args += spec.split()
    return args


def _kvm_usable():
    """True when KVM will actually work (present AND accessible).

    /dev/kvm merely existing is not enough (kvm-group membership);
    probing open-access keeps the harness on TCG instead of a loud
    KVM failure.  macOS has no /dev/kvm at all (hvf/TCG path untouched).
    """
    try:
        return os.path.exists("/dev/kvm") and os.access(
            "/dev/kvm", os.R_OK | os.W_OK
        )
    except OSError:
        return False


def qemu_argv(arch, build, cls, paths, tag):
    """Assemble the QEMU command (mirrors per-arch QEMU_FLAGS blocks)."""
    serial_log = paths["serial"]
    com1_log = paths["com1"]
    args = [QEMU_SYSTEM[arch]]
    if arch == "x86_64":
        ovmf = find_ovmf()
        # KVM-first with TCG fallback (QE remote station): /dev/kvm
        # present+accessible => -accel kvm -accel tcg (fallback list:
        # first initializable wins) + -cpu host.  Otherwise today's
        # TCG path byte-identical (default accel, -cpu max), so macOS
        # (hvf) and kvm-less stations are untouched.  -cpu max is
        # TCG-only; KVM requires -cpu host (fresh baselines on the
        # new box, no skew vs anything).
        kvm = _kvm_usable()
        # NEXIOS_QEMU_CPU overrides the model (QE negative legs, e.g.
        # #606 SMAP-hidden boot: NEXIOS_QEMU_CPU=max,smap=off on TCG).
        cpu_model = os.environ.get("NEXIOS_QEMU_CPU",
                                   "host" if kvm else "max")
        if kvm:
            args += ["-accel", "kvm", "-accel", "tcg"]
            print("  [qemu] KVM active (/dev/kvm) cpu=host", flush=True)
        elif os.path.exists("/dev/kvm"):
            print("  [qemu] /dev/kvm present but not accessible"
                  " (kvm group?) — staying on TCG", flush=True)
        # NOTE: the file backend cannot multiplex: unlike the stdio mux,
        # one chardev cannot serve both serial and debugcon. Mirror the
        # Make FILE transform exactly — serial goes direct to its file,
        # debugcon keeps the file chardev.
        if not ovmf and cls in ("ahci_live", "iommu_live"):
            raise SystemExit(
                "ERROR: %s requires OVMF edk2-x86_64-code.fd, none found"
                % cls)
        if cls == "iommu_live":
            # Live VT-d variant: q35 + intel-iommu, UEFI CD, no
            # ahci/fat32/net (disk-free test class).
            args += ["-cdrom", paths["iso"], "-m", "256M",
                     "-chardev", "file,path=%s,id=dbg" % serial_log,
                     "-serial", "file:%s" % paths["com1"],
                     "-device", "isa-debugcon,chardev=dbg",
                     "-monitor", "none",
                     "-display", "none",
                     "-machine", "q35", "-cpu", cpu_model,
                     "-drive", "if=pflash,format=raw,readonly=on,file=%s" % ovmf,
                     "-device", "intel-iommu,intremap=off,dma-translation=on"]
        elif cls == "ahci_live":
            # Real AHCI variant: q35 + ICH9 stack, scratch disk, no FAT32.
            scratch = paths["scratch"]
            if not Path(scratch).exists():
                subprocess.run(
                    ["dd", "if=/dev/zero", "of=%s" % scratch,
                     "bs=1M", "count=64", "status=none"], check=True)
            args += ["-m", "256M",
                    "-chardev", "file,path=%s,id=dbg" % serial_log,
                    "-serial", "file:%s" % paths["com1"],
                    "-device", "isa-debugcon,chardev=dbg",
                    "-monitor", "none",
                    "-display", "none",
                    "-machine", "q35,sata=off", "-cpu", cpu_model,
                     "-drive", "if=pflash,format=raw,readonly=on,file=%s" % ovmf,
                     "-device", "ich9-ahci,id=ahci0",
                     "-drive", "file=%s,if=none,id=ahci_cd,media=cdrom,readonly=on" % paths["iso"],
                     "-device", "ide-cd,drive=ahci_cd,bus=ahci0.0,unit=0",
                     "-drive", "file=%s,if=none,id=ahci_scratch,format=raw" % scratch,
                     "-device", "ide-hd,drive=ahci_scratch,bus=ahci0.1,unit=0"]
        else:
            # Base: default pc machine (SeaBIOS reads the ISO; q35 is
            # ahci/iommu-only) + OVMF pflash + FAT32 IDE drive.
            if not ovmf:
                raise SystemExit("ERROR: x86_64 runs require OVMF firmware")
            args += ["-cdrom", paths["iso"], "-m", "256M",
                     "-chardev", "file,path=%s,id=dbg" % serial_log,
                     "-serial", "file:%s" % paths["com1"],
                     "-device", "isa-debugcon,chardev=dbg",
                     "-monitor", "none",
                     "-display", "none",
                     "-netdev", "user,id=net0",
                     "-device", "virtio-net-pci,netdev=net0,disable-legacy=on",
                     "-boot", "order=d",
                     "-drive", "if=pflash,format=raw,readonly=on,file=%s" % ovmf,
                     "-cpu", cpu_model,
                     "-drive", "file=%s,format=raw,if=ide,index=1,media=disk" % paths["fat32"],
                     "-device", "virtio-rng-pci,disable-legacy=on",
                     "-device", "isa-debug-exit,iobase=0xf4,iosize=0x04"]
        if cls in ("iommu_live", "ahci_live"):
            # The variant blocks carry no debug-exit device; the test
            # runner appends it unconditionally (mirrors _run_test_qemu).
            args += ["-device", "isa-debug-exit,iobase=0xf4,iosize=0x04"]
    elif arch == "aarch64":
        args += ["-kernel", paths["kernel_elf"], "-m", "256M",
                 "-serial", "file:%s" % serial_log,
                 "-monitor", "none",
                 "-netdev", "user,id=net0",
                 "-device", "virtio-net-device,netdev=net0"]
        if Path(paths["fat32"]).exists():
            args += ["-drive", "file=%s,if=none,id=vblk0,format=raw" % paths["fat32"],
                     "-device", "virtio-blk-device,drive=vblk0"]
        # Framebuffer backend (mirrors QEMU_FB_GPU/QEMU_FB_RAMFB, empty
        # disables): without a display the Terminal never initialises and
        # capture stays dead.
        args += _fb_devices()
        # Single machine block (mirrors Makefile:431-435): -machine/-cpu/
        # -display/-no-reboot/-dtb/-semihosting each exactly once.
        args += ["-device", "virtio-rng-pci,disable-legacy=on",
                 "-machine", "virt", "-cpu", "cortex-a72",
                 "-display", "none", "-no-reboot",
                 "-dtb", paths["dtb"],
                 "-semihosting-config", "enable=on,target=native"]
    else:
        args += ["-kernel", paths["kernel_bin"], "-m", "256M",
                 "-serial", "file:%s" % serial_log,
                 "-monitor", "none",
                 "-netdev", "user,id=net0",
                 "-device", "virtio-net-device,netdev=net0"]
        if Path(paths["fat32"]).exists():
            args += ["-drive", "file=%s,if=none,id=vblk0,format=raw" % paths["fat32"],
                     "-device", "virtio-blk-device,drive=vblk0"]
        args += _fb_devices()
        args += ["-device", "virtio-rng-pci,disable-legacy=on",
                 "-machine", "virt", "-bios", "default",
                 "-display", "none", "-no-reboot"]
    if cls in ("smp_bringup", "smp_sched", "smp_multicpu", "smp_waitpid"):
        args += ["-smp", "2"]
    if os.environ.get("HRT_ICOUNT"):
        args += ["-icount", "shift=0,sleep=off"]
    if os.environ.get("HRT_TRACE"):
        args += ["-trace", "events=tools/qemu/trace_events.txt"]
    args += ["-name", "jarvis-%s" % tag]
    return args


def _scoped_qemu_pattern(qemu_bin, tag):
    """Tag-anchored QEMU argv matcher (all arches; no nexios-rtos token)."""
    return re.compile(
        re.escape(qemu_bin) + r".*[ -]name[ =]jarvis-"
        + re.escape(tag) + r"([^A-Za-z0-9_]|$)")


def _qemu_cmdline(pid):
    """Read a process cmdline from /proc, falling back to ps."""
    try:
        with open("/proc/%d/cmdline" % pid, "rb") as handle:
            return handle.read().replace(b"\0", b" ").decode(
                "utf-8", "ignore")
    except OSError:
        pass
    try:
        return subprocess.run(["ps", "-p", str(pid), "-o", "args="],
                              capture_output=True, text=True).stdout.strip()
    except OSError:
        return ""


def _qemu_argv0(pid):
    """Executable name/path for @p pid (Linux /proc, ps fallback)."""
    try:
        with open("/proc/%d/cmdline" % pid, "rb") as handle:
            parts = handle.read().split(b"\0")
        if parts and parts[0]:
            return parts[0].decode("utf-8", "ignore")
    except OSError:
        pass
    try:
        return subprocess.run(["ps", "-p", str(pid), "-o", "comm="],
                              capture_output=True, text=True).stdout.strip()
    except OSError:
        return ""


def _pid_is_qemu_with_tag(pid, pattern):
    """True only for a qemu-system* executable whose argv matches @p pattern.

    The argv[0] check excludes expect / wrapper shells whose argv merely
    embeds the QEMU command line (never signal the parent harness).
    """
    argv0 = os.path.basename(_qemu_argv0(pid))
    if not argv0.startswith("qemu-system"):
        return False
    return bool(pattern.search(_qemu_cmdline(pid)))


def _scoped_qemu_pids(pattern):
    """Return QEMU PIDs whose cmdline matches @p pattern (no fixed arch list)."""
    pids = set()
    if os.path.isdir("/proc"):
        try:
            names = os.listdir("/proc")
        except OSError:
            names = []
        for name in names:
            if name.isdigit():
                pid = int(name)
                if _pid_is_qemu_with_tag(pid, pattern):
                    pids.add(pid)
        return pids
    try:
        out = subprocess.run(["pgrep", "-f", "qemu-system"],
                             capture_output=True, text=True).stdout
    except OSError:
        return pids
    for line in out.splitlines():
        pid = line.strip()
        if pid.isdigit() and _pid_is_qemu_with_tag(int(pid), pattern):
            pids.add(int(pid))
    return pids


def _kill_scoped_qemu(qemu_bin, tag):
    """SIGKILL only tag-matched QEMU PID(s); never expect's session.

    Returns the kill-outcome token: pid=<n>|none|error=<e>.
    """
    pattern = _scoped_qemu_pattern(qemu_bin, tag)
    try:
        pids = _scoped_qemu_pids(pattern)
    except OSError as exc:
        return "error=%s" % exc
    if not pids:
        return "none"
    killed = []
    for pid in sorted(pids):
        try:
            pgid = os.getpgid(pid)
            # Group fallback only for an isolated QEMU session/pgid leader
            # (setsid in qemu-file-log.sh); never our own pgid.
            if pgid == pid and pid > 1 and pgid != os.getpgrp():
                os.killpg(pgid, signal.SIGKILL)
            else:
                os.kill(pid, signal.SIGKILL)
            killed.append(pid)
        except OSError as exc:
            return "error=%s" % exc
    return "pid=" + ",".join(str(pid) for pid in killed)


class Watchdog(threading.Thread):
    """Kill a stalled QEMU (mirrors the Make monitor subshell)."""

    def __init__(self, serial_log, stall_limit, tag, qemu_bin, stop):
        super().__init__(daemon=True)
        self.serial_log = serial_log
        self.stall_limit = stall_limit
        self.qemu_bin = qemu_bin
        self.tag = tag
        self.pattern = _scoped_qemu_pattern(qemu_bin, tag)
        self.stop = stop
        self.tripped = False

    def _size(self):
        try:
            return Path(self.serial_log).stat().st_size
        except OSError:
            return 0

    def _pkill_scoped(self):
        return _kill_scoped_qemu(self.qemu_bin, self.tag)

    def run(self):
        last = -1
        stall = 0
        while not self.stop.is_set():
            time.sleep(1)
            if self.stop.is_set():
                break
            current = self._size()
            if current == last:
                stall += 1
                if stall >= self.stall_limit and not self.tripped:
                    self.tripped = True
                    outcome = self._pkill_scoped()
                    line = ("[HOST-WATCHDOG] Tests interrupted — no serial "
                            "output for %d s %s\n"
                            % (self.stall_limit, outcome))
                    for path in (self.serial_log,
                                 self.serial_log.replace("serial", "verdict")):
                        try:
                            with open(path, "a",
                                       encoding="utf-8") as handle:
                                handle.write(line)
                        except OSError:
                            pass
                    return
            else:
                stall = 0
                last = current


def ensure_fresh_builddir(builddir, arch, build):
    """Wipe on LTO/buildtype mismatch (A2 canary: never mix objects).

    Compares build/.lto-mode-<arch> against the configured b_lto; on
    mismatch the builddir is wiped and reconfigured from the committed
    cross file. A missing marker on an unbuilt tree is normal (postlink
    writes it) — no wipe.
    """
    builddir = Path(builddir)
    if not (builddir / "build.ninja").exists():
        subprocess.run(
            ["meson", "setup", str(builddir), "--cross-file",
             "cross/%s-elf.txt" % arch, "-Darch=%s" % arch],
            cwd=str(REPO), check=True)
    out = subprocess.run(
        ["meson", "introspect", str(builddir), "--buildoptions"],
        capture_output=True, text=True, check=True)
    live_lto = None
    for option in json.loads(out.stdout):
        if option.get("name") == "b_lto":
            live_lto = "on" if option.get("value") else "off"
    marker = builddir / (".lto-mode-%s" % arch)
    if marker.exists() and live_lto is not None:
        want = "lto=%s buildtype=%s" % (live_lto, build)
        if marker.read_text(encoding="utf-8").strip() != want:
            print("[HOST] LTO/mode marker mismatch (want %r) — wiping %s"
                  % (want, builddir))
            shutil.rmtree(builddir, ignore_errors=True)
            subprocess.run(
                ["meson", "setup", str(builddir), "--cross-file",
                 "cross/%s-elf.txt" % arch, "-Darch=%s" % arch],
                cwd=str(REPO), check=True)
    # Test-TU drift self-heal (issue #657): same check as build.sh, on
    # the entry point the station gates use. Reconfigure (never wipe —
    # the LTO marker above stays the only wipe trigger); raise
    # SystemExit(3) if drift persists. No-op on a fresh or clean dir.
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    try:
        from test_tu_drift import drift as tu_drift
    finally:
        sys.path.pop(0)
    missing, extra = tu_drift(str(builddir))
    if missing is None:
        pass
    elif missing or extra:
        print("[HOST] test TU set drift (%s): %d missing, %d extra — "
              "reconfiguring" % (builddir, len(missing), len(extra)))
        for name in (missing + extra)[:10]:
            print("[HOST]   %s" % name)
        subprocess.run(
            ["meson", "setup", str(builddir), "--reconfigure"],
            cwd=str(REPO), check=True)
        missing, extra = tu_drift(str(builddir))
        if missing or extra:
            print("[HOST] test TU drift persists after reconfigure")
            raise SystemExit(3)


def pump_output(proc, log_path, stop):
    """Stream a child pipe to the per-class log and our own stdout.

    Binary-safe (serial carries arbitrary bytes); terminal gets
    errors-replaced text. Host-side only — the guest serial path stays
    file-backed (issue #345). The file backend keeps raw bytes; stdout
    carries replacement-decoded text. The decoded text MUST be re-encoded
    to bytes: `out` is sys.stdout.buffer, and writing str raises
    TypeError, which would kill the pump thread and truncate the class
    log (issue #663).
    """
    decoder = codecs.getincrementaldecoder("utf-8")(errors="replace")
    with open(log_path, "ab", buffering=0) as log_fh:
        out = getattr(sys.stdout, "buffer", sys.stdout)
        while True:
            chunk = proc.stdout.read1(65536) if hasattr(proc.stdout, "read1") else proc.stdout.read(65536)
            if not chunk:
                break
            try:
                log_fh.write(chunk)
            except OSError:
                pass
            try:
                out.write(decoder.decode(chunk).encode("utf-8"))
                out.flush()
            except (OSError, ValueError):
                pass
    stop.set()


def run_attempt(arch, build, cls, builddir, paths, tag, logdir):
    """One QEMU attempt: configure, build, boot, watch, verdict."""
    requested = resolve_classes(arch, build, cls)
    ensure_fresh_builddir(builddir, arch, build)
    configure_cmd = ["meson", "configure", "-Dtest_class=%s" % ",".join(requested)]
    if build == "release":
        # Mirrors Make: release links without LTO (no -flto in release
        # LDFLAGS; avoids the LTO-plugin/static-init hazards — e.g. an
        # inline-only memset with no out-of-line definition, latent
        # follow-up if LTO releases are ever wanted).
        configure_cmd += ["-Db_lto=false"]
    configure_cmd.append(str(builddir))
    subprocess.run(configure_cmd, check=True)
    subprocess.run(["meson", "compile", "-C", str(builddir)], check=True)
    assert_baked(arch, builddir, requested)
    if arch == "x86_64":
        iso = builddir / "src" / "nexios-rtos.iso"
        if not iso.exists():
            raise SystemExit("ERROR: missing built ISO %s" % iso)
        paths = dict(paths, iso=str(iso))

    expect_timeout = int(policy(arch, cls, "expect_timeout"))
    watchdog_stall = int(policy(arch, cls, "watchdog_stall"))
    max_attempts = int(policy(arch, cls, "max_attempts"))
    expected_empty = policy(arch, cls, "expected_empty") == "1"
    stall_sigs = [s for s in policy(arch, cls, "stall_signatures").split(",")
                  if s]

    qemu_bin = QEMU_SYSTEM[arch]
    if shutil.which(qemu_bin) is None:
        print("QEMU missing: %s" % qemu_bin)
        return 2, "no-qemu"
    if shutil.which("expect") is None:
        print("expect missing.")
        return 2, "no-expect"

    print("  %-7s %s…" % ("TEST", "Running %s class=%s" % (build, cls)))
    verdict = ""
    stall_seen = False
    stall_status = ""
    attempt = 0
    start_all = time.time()
    while attempt < max_attempts:
        attempt += 1
        for key in ("serial", "com1", "verdict", "start_ts", "end_ts"):
            try:
                Path(paths[key]).unlink()
            except OSError:
                pass
        Path(paths["start_ts"]).write_text("%d" % int(time.time()),
                                           encoding="utf-8")
        stop = threading.Event()
        monitor = Watchdog(paths["serial"], watchdog_stall, tag,
                           qemu_bin, stop)
        monitor.start()
        cmd = qemu_argv(arch, build, cls, paths, tag)
        expect_cmd = (["expect", str(RUN_TEST_EXP), str(expect_timeout),
                       paths["verdict"], paths["serial"],
                       "1" if expected_empty else "0", "sh",
                       str(QEMU_FILE_LOG), paths["serial"], paths["com1"]]
                      + cmd)
        class_log = os.path.join(logdir, "%s.log" % cls)
        if attempt == 1:
            try:
                os.unlink(class_log)
            except OSError:
                pass
        pump_stop = threading.Event()
        proc = subprocess.Popen(
            expect_cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT)
        pump = threading.Thread(target=pump_output,
                                args=(proc, class_log, pump_stop),
                                daemon=True)
        pump.start()
        proc.wait()
        pump_stop.wait(timeout=10)
        pump.join(timeout=10)
        Path(paths["end_ts"]).write_text("%d" % int(time.time()),
                                         encoding="utf-8")
        stop.set()
        monitor.join(timeout=5)
        scoped_pkill(qemu_bin, tag)
        try:
            verdict = Path(paths["verdict"]).read_text(
                encoding="utf-8").strip()
        except OSError:
            verdict = "RESULT: UNKNOWN (no verdict file — expect aborted)"
        if (not verdict.startswith("RESULT: PASS")
                and not verdict.startswith("RESULT: FAIL")):
            recovered = recover_summary_from_serial(paths["serial"])
            if recovered is not None:
                print("[HOST] verdict recovered from serial summary "
                      "(expect: %s)" % verdict)
                verdict = recovered
        if verdict.startswith("RESULT: PASS"):
            if stall_seen:
                stall_status = "STALL-RECOVERED"
            break
        if any(verdict.startswith("RESULT: %s" % sig)
               for sig in stall_sigs):
            if attempt < max_attempts:
                print("[HOST] STALL attempt %d/%d: %s — retrying "
                      "identical binary" % (attempt, max_attempts, verdict))
                stall_seen = True
                continue
            stall_status = "STALL-UNRECOVERED"
            verdict = ("RESULT: FAIL (stall unrecovered after %d "
                       "attempts: %ds, zero-S-line TIMEOUT/QEMU_EXIT)"
                       % (max_attempts, expect_timeout))
            break
        break
    elapsed = int(time.time() - start_all)
    print(verdict)
    print("[HOST] start=%ds end=%ds elapsed=%ds"
          % (start_all, start_all + elapsed, elapsed))
    if stall_status:
        print("[HOST] %s" % stall_status)
    if verdict.startswith("RESULT: PASS"):
        print("[HOST] TESTS PASSED")
        return 0, verdict
    print("[HOST] TESTS FAILED — see %s" % paths["serial"])
    print("VERDICT: %s" % verdict)
    return 1, verdict


def scoped_pkill(qemu_bin, tag):
    """Kill only this checkout's QEMU (issue #372 trailing-delimiter)."""
    _kill_scoped_qemu(qemu_bin, tag)


def resolve_classes(arch, build, cls):
    """Map the requested class to baked test-config lines (mirror Make)."""
    if cls != "selftest":
        return [cls]
    if arch == "x86_64":
        return ["safe"]
    if build == "release":
        raise SystemExit(
            "ERROR: no measured release selftest subset for ARCH=%s "
            "(all selftest classes PLANNED:0 in release)" % arch)
    return list(SELFTEST_CLASSES[arch])


def assert_baked(arch, builddir, requested):
    """Fail loud on a stale baked config (A3 pre-QEMU gate)."""
    baked = builddir / (".baked-test-config-%s" % arch)
    try:
        raw = baked.read_text(encoding="utf-8").split()
    except OSError:
        raise SystemExit("ERROR: missing baked test-config %s — rebuild"
                         % baked)
    # Comma-tolerant: pre-#591 artifacts hold the raw comma-joined value as
    # one token; split those too so stale files gate on content, not format.
    have = [c for tok in raw for c in tok.split(",") if c]
    if sorted(have) != sorted(requested):
        raise SystemExit(
            "ERROR: baked test-config %s != requested %s — stale artifact, "
            "rebuild via qemu_test" % (have, requested))


def legacy_iso_path(builddir, build):
    """Source-tree ISO staged by the build (mirrors Make DEBUG_/RELEASE_ISO)."""
    if build == "release":
        return REPO / "release" / "nexios-rtos.iso"
    return REPO / "debug" / "nexios-rtos.iso"


def dump_counts(arch, build, builddir, paths, tag):
    """Boot once, capture TCOUNT lines, exit clean (mirror _run_dump_counts)."""
    requested = ["dump-counts"]
    configure_cmd = ["meson", "configure", "-Dtest_class=dump-counts"]
    if build == "release":
        configure_cmd += ["-Db_lto=false"]
    configure_cmd.append(str(builddir))
    subprocess.run(configure_cmd, check=True)
    subprocess.run(["meson", "compile", "-C", str(builddir)], check=True)
    if arch == "x86_64":
        iso = builddir / "src" / "nexios-rtos.iso"
        if not iso.exists():
            print("ERROR: no built ISO at %s" % iso)
            return 1
        paths = dict(paths, iso=str(iso))
    dump_log = Path("/tmp/jarvis-dump-counts-%s.log" % tag)
    try:
        dump_log.unlink()
    except OSError:
        pass
    cmd = qemu_argv(arch, build, "none", dict(paths), tag)
    serial_idx = None
    for i, token in enumerate(cmd):
        if token == "-serial" and i + 1 < len(cmd):
            serial_idx = i + 1
    if serial_idx is None:
        print("ERROR: QEMU flags have no -serial to redirect for dump-counts")
        return 1
    cmd[serial_idx] = "file:%s" % dump_log
    proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL,
                            stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL)
    try:
        proc.wait(timeout=30)
    except subprocess.TimeoutExpired:
        pass
    finally:
        try:
            proc.kill()
        except OSError:
            pass
        proc.wait()
    print("=== Per-class test registration counts ===")
    found = False
    try:
        text = dump_log.read_text(encoding="utf-8", errors="ignore")
    except OSError:
        text = ""
    for line in text.splitlines():
        if "[TCOUNT]" in line:
            print(line.strip())
            found = True
    if not found:
        print("(no TCOUNT lines found)")
    try:
        dump_log.unlink()
    except OSError:
        pass
    return 0


_SUMMARY_LINE = re.compile(
    r"^\s*(PLANNED|EXECUTED|TIME_ELAPSED_MS|PASSED|FAILED):[^\d\n]*(\d+)[^\d\n]*$")
# First-order evidence for the quorum fallback below: one S-line per
# executed test (uniform "S: <class> <name> <n/m>: PASS|FAIL" shape),
# the suite-completion marker carrying the measured wall time, and the
# same panic vocabulary as classify_verdict (a panic anywhere in the
# region vetoes the quorum — a mid-suite panic must never pass).
_QUORUM_S = re.compile(r"^S:\s+\S+\s+\S+\s+\d+/\d+:\s*(PASS|FAIL)\b")
_QUORUM_END = re.compile(r"\[TEST_END\][^\n]*elapsed_ms=(\d+)")
_QUORUM_PANIC = re.compile(
    r"kernel panic|page fault|triple fault|#PF|PANIC:", re.IGNORECASE)


def _quorum_verdict(region, planned, exec_seen):
    """Verdict from per-test evidence when the summary block is split.

    (issue #573 pools1 trailer spam: daemon-death lines split the
    label from its value at an arbitrary byte, so no summary line
    matches and the anchor gate above abstains.) Returns a RESULT
    string or None. Never fabricates:
    - PLANNED must be known and positive (the anchor already proved
      the region belongs to this run).
    - Every S-line in the region is counted; a panic vetoes outright.
    - PASS needs zero FAIL lines, S-pass count == PLANNED, and a
      TEST_END marker supplying the measured wall time (TIME 0 is
      never reported: an unfinished suite has no TEST_END).
    - FAIL needs a coherent executed triple (pass+fail == PLANNED).
    - Anything else (count mismatch, missing TEST_END, panic)
      abstains with None instead of guessing.
    """
    if planned is None or planned <= 0:
        return None
    if _QUORUM_PANIC.search(region):
        return None
    npass = nfail = 0
    for line in region.splitlines():
        match = _QUORUM_S.match(line)
        if match:
            if match.group(1) == "PASS":
                npass += 1
            else:
                nfail += 1
    if exec_seen:
        # An intact EXECUTED field outvotes nothing: when it disagrees
        # with the S-line count the evidence conflicts and the verdict
        # abstains instead of reporting either count.
        if len(exec_seen) != 1 or next(iter(exec_seen)) != npass + nfail:
            return None
    end = _QUORUM_END.search(region)
    if end is None:
        return None
    elapsed = int(end.group(1))
    if nfail == 0 and npass == planned:
        return ("RESULT: PASS (%d tests, test=%d ms, failed=0) "
                "[serial-recovered]" % (planned, elapsed))
    if nfail > 0 and npass + nfail == planned:
        return ("RESULT: FAIL (planned=%d executed=%d failed=%d) "
                "[serial-recovered]" % (planned, npass + nfail, nfail))
    return None


def recover_summary_from_serial(serial_path):
    """Re-derive the verdict from the guest serial log (issue #573).

    The expect driver matches the TEST SUMMARY block contiguously, so an
    interleaved kernel line turns a green run into RESULT: QEMU_EXIT and
    burns a wasted identical-binary retry. The class log parsed by
    classify_verdict is already interleave-tolerant; this only repairs
    the printed verdict and the retry decision. Returns a RESULT string
    with a [serial-recovered] marker, or None when no usable summary
    exists. Never fabricates:
    - The anchor is the latest "[TEST_START]" (the summary anchor stays
      the last "PLANNED:" within it): the banner is the fragment that
      splits (" TE[DAEMON]ST SUMMARY") while PLANNED: is the first field
      and survives. The region stays a single-serial-log single-run scan
      (rewound to the run start, scanned forward to EOF).
    - The count must be the first digit run after the colon; both the
      interleave prefix and the suffix must be digit-free (the
      documented [DAEMON] shape). The suffix case is real: the trailing
      "\n" is a separate raw_write (src/lib/test.cpp), so a preempting
      writer lands after the digits ("  FAILED:          0[DAEMON]
      'vfsd' restart denied"). A digit-bearing prefix/suffix or a split
      label still fails to match, so a split number can never be read
      and a foreign number can never be adopted.
    - The root fix is QE's atomic single-write summary block (test
      scope); this recovery is defence in depth and stays.
    - A key seen with two different values is a contradiction (no
      last-wins) and the PASS gate additionally requires PLANNED ==
      EXECUTED, PASSED + FAILED == EXECUTED and FAILED == 0.
    - When a field is missing (never contradictory) the quorum
      fallback gets one chance: an S-line per executed test plus the
      TEST_END wall time prove the outcome without the summary block
      (see _quorum_verdict). Truncated evidence, a count mismatch, a
      missing TEST_END, or any panic still abstain with None.
    """
    try:
        text = Path(serial_path).read_text(encoding="utf-8",
                                            errors="replace")
    except OSError:
        return None
    # Quorum evidence (S-lines, TEST_END) precedes the summary block,
    # so the scan region starts at the latest run, not at PLANNED:.
    run_start = text.rfind("[TEST_START]")
    region = text[run_start:] if run_start >= 0 else text
    idx = region.rfind("PLANNED:")
    if idx < 0:
        return None
    line_start = region.rfind("\n", 0, idx) + 1
    found = {}
    for line in region[line_start:].splitlines():
        match = _SUMMARY_LINE.match(line)
        if match:
            found.setdefault(match.group(1), set()).add(
                int(match.group(2)))
    vals = {}
    missing = False
    for key in ("PLANNED", "EXECUTED", "TIME_ELAPSED_MS", "PASSED",
                "FAILED"):
        seen = found.get(key)
        if not seen or len(seen) != 1:
            if seen:
                return None  # contradiction: no last-wins, no fallback
            missing = True
            continue
        vals[key] = next(iter(seen))
    if missing:
        return _quorum_verdict(region,
                               vals.get("PLANNED"),
                               found.get("EXECUTED"))
    if vals["EXECUTED"] <= 0:
        return None
    elapsed = vals["TIME_ELAPSED_MS"]
    if (vals["PLANNED"] == vals["EXECUTED"] and
            vals["PASSED"] + vals["FAILED"] == vals["EXECUTED"] and
            vals["FAILED"] == 0):
        return ("RESULT: PASS (%d tests, test=%d ms, failed=0) "
                "[serial-recovered]" % (vals["PLANNED"], elapsed))
    if vals["PASSED"] + vals["FAILED"] != vals["EXECUTED"]:
        # Coherent triple required for a FAIL verdict too: split-number
        # fragments parse as integers but misstate the counts, so an
        # incoherent triple abstains (None) instead of fabricating
        # history-row counts. A coherent planned/Executed mismatch still
        # reports FAIL (existing contract).
        return None
    return ("RESULT: FAIL (planned=%d executed=%d failed=%d) "
            "[serial-recovered]" % (vals["PLANNED"], vals["EXECUTED"],
                                    vals["FAILED"]))


def classify_verdict(text, cls, expected_empty=None):
    """Map captured output to (rc, passed, failed, elapsed_ms, status).

    Single source of truth for the verdict contract (mirrors the
    run_all_classes.sh parsing). test_verdict_parser.py exercises it.

    The empty-class gate is the triple conjunction gate (issue #663),
    mirroring the run_all_classes.sh guard: the policy marker
    (expected_empty=1), the registry-empty string, AND the absence of any
    panic signature. `expected_empty=None` selects the legacy 2-arg path
    used by test_verdict_parser.py (task_fpu name check, back-compat).
    """
    passed = failed = elapsed_ms = None
    match = re.search(r"^\s*PASSED:\s*(\d+)", text, re.M)
    if match:
        passed = match.group(1)
    match = re.search(r"^\s*FAILED:\s*(\d+)", text, re.M)
    if match:
        failed = match.group(1)
    match = re.search(r"^\s*TIME_ELAPSED_MS:\s*(\d+)", text, re.M)
    if match:
        elapsed_ms = match.group(1) + "ms"
    status = ""
    panic_seen = re.search(r"kernel panic|page fault|triple fault|#PF|PANIC:",
                           text, re.IGNORECASE)
    if passed is None or failed is None:
        passed, failed, elapsed_ms = "0", "0", "0ms"
        if re.search(r"RESULT: PASS \(expected panic", text):
            status = " STATUS: EXPECTED_PANIC_PASS"
        elif "No tests registered" in text and (
                ("task_fpu" in cls) if expected_empty is None
                else expected_empty) and not panic_seen:
            status = " STATUS: NO_TESTS_REGISTERED"
        elif "STALL-UNRECOVERED" in text:
            status = " STATUS: STALL"
        elif panic_seen:
            status = " STATUS: PANIC"
        elif re.search(r"RESULT: TIMEOUT|Terminated: 15|\[STALL\]|watchdog",
                       text, re.IGNORECASE):
            status = " STATUS: TIMEOUT"
        else:
            status = " STATUS: NO_SUMMARY"
        if "EXPECTED_PANIC_PASS" in status or "NO_TESTS_REGISTERED" in status:
            return 0, passed, failed, elapsed_ms, status
        return 1, passed, failed, elapsed_ms, status
    if not elapsed_ms:
        elapsed_ms = "0ms"
    if "STALL-RECOVERED" in text and failed == "0":
        status = " STATUS: STALL-RECOVERED"
    rc = 0 if failed == "0" else 1
    return rc, passed, failed, elapsed_ms, status


def main():
    """CLI entry point."""
    parser = argparse.ArgumentParser(
        description="Run one test class under QEMU (Meson flow).")
    parser.add_argument("--arch", required=True,
                        choices=["x86_64", "aarch64", "riscv64"])
    parser.add_argument("--build", required=True, choices=["debug", "release"])
    parser.add_argument("--class", dest="cls", default="none")
    parser.add_argument("--builddir", default=None)
    parser.add_argument("--dump-counts", action="store_true")
    parser.add_argument("--history", default="auto",
                        help="history target: explicit path, or auto[:hint] "
                             "-> src/kernel/test/<prefix>-testhistory.txt")
    parser.add_argument("--no-history", action="store_true")
    args = parser.parse_args()
    if args.cls == "none" and not args.dump_counts:
        print("qemu_test runs automated classes; 'none' is interactive "
              "(use the run_* targets).")
        return 2
    builddir = Path(args.builddir or
                    ("build/meson-%s-release" % args.arch
                     if args.build == "release"
                     else "build/meson-%s" % args.arch)).resolve()
    if not (builddir / "build.ninja").exists():
        print("ERROR: builddir %s not configured "
              "(meson setup --cross-file cross/%s-elf.txt -Darch=%s%s)"
              % (builddir, args.arch, args.arch,
                 " -Dbuildtype=release -Db_lto=false"
                 if args.build == "release" else ""))
        return 2
    tag = checkout_tag()
    logdir = Path("/tmp/jarvis-meson-%s" % tag)
    logdir.mkdir(parents=True, exist_ok=True)
    paths = {
        "serial": str(logdir / "serial.log"),
        "com1": str(logdir / "com1.log"),
        "verdict": str(logdir / "verdict.log"),
        "start_ts": str(logdir / "start.timestamp"),
        "end_ts": str(logdir / "end.timestamp"),
        "scratch": str(logdir / "ahci_scratch.img"),
        "fat32": str(builddir / "packaging" / "fat32.img"),
        "kernel_elf": str(builddir / "src" / "kernel-debug.elf"),
        "kernel_bin": str(builddir / "src" / "kernel-riscv64.bin"),
        "dtb": str(builddir / "virt.dtb"),
    }
    if args.dump_counts:
        return dump_counts(args.arch, args.build, builddir, paths, tag)
    log_path = logdir / ("%s.log" % args.cls)
    rc, _verdict = run_attempt(args.arch, args.build, args.cls,
                               builddir, paths, tag, logdir)
    with open(log_path, encoding="utf-8", errors="replace") as handle:
        text = handle.read()
    text = re.sub(r"\x1b\[[0-9;]*m", "", text)
    rc, passed, failed, elapsed_ms, status = classify_verdict(
        text, args.cls,
        expected_empty=(policy(args.arch, args.cls, "expected_empty") == "1"))
    import datetime
    stamp = datetime.datetime.now().strftime("%Y-%m-%d %H:%M:%S")
    row = "%s %s PASSED: %s FAILED: %s TIME: %s%s" % (
        stamp, args.cls, passed, failed, elapsed_ms, status)
    if not args.no_history:
        subprocess.run([sys.executable, str(REPO / "tools" / "meson" / "test_history.py"),
                        args.history, row], check=False)
    print(row)
    return rc


if __name__ == "__main__":
    sys.exit(main())
