#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Compiler and host probe for the Linux FMA generated-code variant.

Checks the deterministic selection rules first, then compiles and runs one small guest-style
program with the baseline flag set. The FMA program is compiled and executed only when both the
host and the compiler support it; otherwise FMA is reported as unavailable and only the baseline
is tested. Both runs must produce identical output for separate arithmetic and fused
multiply-add edge cases.
"""
from __future__ import annotations

import os
import pathlib
import shutil
import signal
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True
HERE = pathlib.Path(__file__).resolve().parent
SHARED = HERE.parent
if str(SHARED) not in sys.path:
    sys.path.insert(0, str(SHARED))
import native_manifest_lib as M  # noqa: E402

BASELINE_FLAGS = [
    "-std=c++20", "-O1", "-w", "-fno-exceptions", "-fno-rtti", "-fno-stack-protector",
    "-fno-strict-aliasing", "-ffp-contract=off", "-fno-math-errno", "-mcx16",
]
FMA_FLAGS = ["-mavx", "-mfma"]

PROGRAM = r'''
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>

int main() {
    volatile float a = std::bit_cast<float>(0x3f800001u);  // 1 + 2^-23
    volatile float b = std::bit_cast<float>(0x3f800001u);
    volatile float c = std::bit_cast<float>(0xbf800002u);  // -(1 + 2^-22)
    const float separate = a * b + c;
    const float fused = std::fmaf(a, b, c);
    volatile double da = std::bit_cast<double>(0x3ff0000000000001ull);
    volatile double db = da;
    volatile double dc = std::bit_cast<double>(0xbff0000000000002ull);
    const double dseparate = da * db + dc;
    const double dfused = std::fma(da, db, dc);
    std::printf("%08x %08x %016llx %016llx\n",
                std::bit_cast<uint32_t>(separate), std::bit_cast<uint32_t>(fused),
                static_cast<unsigned long long>(std::bit_cast<uint64_t>(dseparate)),
                static_cast<unsigned long long>(std::bit_cast<uint64_t>(dfused)));
    return 0;
}
'''


def find_compiler() -> str:
    for name in (os.environ.get("CXX"), "clang++", "g++"):
        if not name:
            continue
        if shutil.which(name) or os.path.isfile(name):
            return name
    raise SystemExit("cpu compiler probe: no C++ compiler found (set CXX)")


def compile_and_run(cxx: str, work: pathlib.Path, flags: list[str], label: str) -> str:
    source = work / "probe.cpp"
    source.write_text(PROGRAM, encoding="utf-8")
    exe = work / label
    rc, _, stderr = M._run_bounded(
        [cxx, *flags, str(source), "-o", str(exe)], 120.0
    )
    if rc != 0:
        raise SystemExit("cpu compiler probe: %s failed: %s" % (label, stderr))
    rc, stdout, stderr = M._run_bounded([str(exe)], 30.0)
    if rc != 0:
        raise SystemExit("cpu compiler probe: %s did not run: %s" % (label, stderr))
    return stdout.strip()


def check_resolution_contract() -> None:
    old_host = M.host_supports_avx_fma
    old_compiler = M.compiler_supports_avx_fma
    try:
        M.host_supports_avx_fma = lambda: False
        M.compiler_supports_avx_fma = lambda _cxx: True
        if M.resolve_cpu_variant(M.CPU_VARIANT_FMA, "fake-compiler") != M.CPU_VARIANT:
            raise SystemExit("cpu compiler probe: unsupported host selected FMA")
        try:
            M.validate_selected_cpu_variant(M.CPU_VARIANT_FMA, "fake-compiler")
        except SystemExit:
            pass
        else:
            raise SystemExit("cpu compiler probe: unsupported host validated FMA manifest")
        M.host_supports_avx_fma = lambda: True
        M.compiler_supports_avx_fma = lambda _cxx: False
        if M.resolve_cpu_variant(M.CPU_VARIANT_FMA, "fake-compiler") != M.CPU_VARIANT:
            raise SystemExit("cpu compiler probe: compiler failure selected FMA")
        try:
            M.validate_selected_cpu_variant(M.CPU_VARIANT_FMA, "fake-compiler")
        except SystemExit:
            pass
        else:
            raise SystemExit("cpu compiler probe: rejected compiler validated FMA manifest")
        M.compiler_supports_avx_fma = lambda _cxx: True
        if M.resolve_cpu_variant(M.CPU_VARIANT_FMA, "fake-compiler") != M.CPU_VARIANT_FMA:
            raise SystemExit("cpu compiler probe: supported host and compiler did not select FMA")
        if M.validate_selected_cpu_variant(M.CPU_VARIANT_FMA, "fake-compiler") != M.CPU_VARIANT_FMA:
            raise SystemExit("cpu compiler probe: supported build did not validate FMA manifest")
        if M.validate_selected_cpu_variant(M.CPU_VARIANT, "fake-compiler") != M.CPU_VARIANT:
            raise SystemExit("cpu compiler probe: baseline manifest validation changed the variant")
        if M.resolve_cpu_variant("x86_64+unknown", "fake-compiler") != M.CPU_VARIANT:
            raise SystemExit("cpu compiler probe: unknown CPU variant selected FMA")
        try:
            M.normalize_cpu_variant("x86_64+unknown")
        except SystemExit:
            pass
        else:
            raise SystemExit("cpu compiler probe: unknown CPU variant was accepted")
    finally:
        M.host_supports_avx_fma = old_host
        M.compiler_supports_avx_fma = old_compiler

    with tempfile.TemporaryDirectory(prefix="nxrt-cpu-contract.") as tmp:
        work = pathlib.Path(tmp)
        success = work / "compiler-ok"
        success.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
        success.chmod(0o755)
        failure = work / "compiler-fail"
        failure.write_text("#!/bin/sh\nexit 1\n", encoding="utf-8")
        failure.chmod(0o755)
        if not M.compiler_supports_avx_fma(str(success), timeout=5.0):
            raise SystemExit("cpu compiler probe: successful compiler probe failed")
        if M.compiler_supports_avx_fma(str(failure), timeout=5.0):
            raise SystemExit("cpu compiler probe: failing compiler probe succeeded")
        pid_file = work / "sleeper.pid"
        sleeper = work / "compiler-sleep"
        sleeper.write_text(
            "#!/bin/sh\nprintf '%s' \"$$\" > %s\nsleep 30\n" % ("%s", str(pid_file)),
            encoding="utf-8",
        )
        sleeper.chmod(0o755)
        started = time.monotonic()
        if M.compiler_supports_avx_fma(str(sleeper), timeout=0.3):
            raise SystemExit("cpu compiler probe: timed-out compiler probe succeeded")
        elapsed = time.monotonic() - started
        if elapsed > 5.0:
            raise SystemExit("cpu compiler probe: bounded compiler probe took %.2fs" % elapsed)
        if pid_file.is_file():
            pid = int(pid_file.read_text(encoding="utf-8").strip())
            deadline = time.monotonic() + 2.0
            while time.monotonic() < deadline:
                try:
                    os.kill(pid, 0)
                except ProcessLookupError:
                    break
                time.sleep(0.02)
            else:
                raise SystemExit("cpu compiler probe: timed-out compiler child was not reaped")


def _enable_child_subreaper() -> bool:
    if not sys.platform.startswith("linux"):
        return False
    try:
        import ctypes
        libc = ctypes.CDLL(None, use_errno=True)
        return libc.prctl(36, 1, 0, 0, 0) == 0
    except (AttributeError, OSError):
        return False


def _reap_adopted_children() -> int:
    reaped = 0
    while True:
        try:
            pid, _ = os.waitpid(-1, os.WNOHANG)
        except ChildProcessError:
            break
        if pid == 0:
            break
        reaped += 1
    return reaped


def _require_gone(label: str, pid: int) -> None:
    deadline = time.monotonic() + 2.0
    while True:
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            return
        if time.monotonic() >= deadline:
            raise SystemExit("cpu compiler probe: %s process %d remains" % (label, pid))
        time.sleep(0.02)


def _require_no_children(label: str) -> None:
    try:
        pid, _ = os.waitpid(-1, os.WNOHANG)
    except ChildProcessError:
        return
    if pid == 0:
        raise SystemExit("cpu compiler probe: %s left a live child process" % label)
    raise SystemExit("cpu compiler probe: %s left unreaped child %d" % (label, pid))


def _kill_owned_group(pid: int) -> None:
    try:
        os.killpg(pid, signal.SIGKILL)
    except OSError:
        pass
    _reap_adopted_children()


def _read_pid(path: pathlib.Path) -> int | None:
    try:
        return int(path.read_text(encoding="utf-8").strip())
    except (OSError, ValueError):
        return None


def check_bounded_process_contract() -> None:
    if os.name != "posix":
        return
    if sys.platform.startswith("linux") and not _enable_child_subreaper():
        raise SystemExit("cpu compiler probe: could not enable child subreaper")
    with tempfile.TemporaryDirectory(prefix="nxrt-process-contract.") as tmp:
        work = pathlib.Path(tmp)

        # The leader exits immediately while its child keeps the inherited pipes open.
        leader_pid = work / "leader.pid"
        child_pid = work / "child.pid"
        leader = work / "exit_leader.py"
        leader.write_text(
            "import os, pathlib, subprocess, sys\n"
            "pathlib.Path(%r).write_text(str(os.getpid()), encoding='utf-8')\n"
            "child = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(30)'])\n"
            "pathlib.Path(%r).write_text(str(child.pid), encoding='utf-8')\n"
            "os._exit(0)\n" % (str(leader_pid), str(child_pid)),
            encoding="utf-8",
        )
        cleanup = True
        try:
            started = time.monotonic()
            rc, _, _ = M._run_bounded([sys.executable, str(leader)], timeout=0.4)
            elapsed = time.monotonic() - started
            if rc is not None:
                raise SystemExit("cpu compiler probe: exit-leader case did not time out")
            if elapsed > 5.0:
                raise SystemExit("cpu compiler probe: exit-leader bound took %.2fs" % elapsed)
            pgid = int(leader_pid.read_text(encoding="utf-8"))
            orphan = int(child_pid.read_text(encoding="utf-8"))
            _reap_adopted_children()
            _require_gone("exit leader", pgid)
            _require_gone("exit-leader descendant", orphan)
            try:
                os.killpg(pgid, 0)
            except ProcessLookupError:
                pass
            else:
                raise SystemExit("cpu compiler probe: exit-leader process group %d remains" % pgid)
            _require_no_children("exit-leader case")
            cleanup = False
        finally:
            if cleanup:
                group = _read_pid(leader_pid)
                if group is not None:
                    _kill_owned_group(group)

        # A SIGTERM handler runs before the bounded escalation to SIGKILL.
        marker = work / "term.marker"
        graceful_pid = work / "graceful.pid"
        graceful = work / "graceful.py"
        graceful.write_text(
            "import os, pathlib, signal, time\n"
            "pathlib.Path(%r).write_text(str(os.getpid()), encoding='utf-8')\n"
            "marker = pathlib.Path(%r)\n"
            "def stop(*_):\n"
            "    marker.write_text('term', encoding='utf-8')\n"
            "    raise SystemExit(0)\n"
            "signal.signal(signal.SIGTERM, stop)\n"
            "while True:\n"
            "    time.sleep(1)\n" % (str(graceful_pid), str(marker)),
            encoding="utf-8",
        )
        cleanup = True
        try:
            started = time.monotonic()
            rc, _, _ = M._run_bounded([sys.executable, str(graceful)], timeout=0.5)
            elapsed = time.monotonic() - started
            if rc is not None:
                raise SystemExit("cpu compiler probe: graceful SIGTERM case did not time out")
            if elapsed > 5.0:
                raise SystemExit("cpu compiler probe: graceful SIGTERM bound took %.2fs" % elapsed)
            if not marker.is_file() or marker.read_text(encoding="utf-8") != "term":
                raise SystemExit("cpu compiler probe: bounded child did not receive SIGTERM")
            _require_gone("graceful child", int(graceful_pid.read_text(encoding="utf-8")))
            _require_no_children("graceful SIGTERM case")
            cleanup = False
        finally:
            if cleanup:
                pid = _read_pid(graceful_pid)
                if pid is not None:
                    _kill_owned_group(pid)

        # A child that ignores SIGTERM is killed by SIGKILL after the bounded grace.
        ignored_pid = work / "ignored.pid"
        ignored = work / "ignored_term.py"
        ignored.write_text(
            "import os, pathlib, signal, time\n"
            "pathlib.Path(%r).write_text(str(os.getpid()), encoding='utf-8')\n"
            "signal.signal(signal.SIGTERM, signal.SIG_IGN)\n"
            "while True:\n"
            "    time.sleep(1)\n" % str(ignored_pid),
            encoding="utf-8",
        )
        cleanup = True
        try:
            started = time.monotonic()
            rc, _, _ = M._run_bounded([sys.executable, str(ignored)], timeout=0.4)
            elapsed = time.monotonic() - started
            if rc is not None:
                raise SystemExit("cpu compiler probe: SIGTERM-ignoring child did not time out")
            if elapsed > 5.0:
                raise SystemExit("cpu compiler probe: SIGKILL escalation bound took %.2fs" % elapsed)
            _require_gone("SIGTERM-ignoring child", int(ignored_pid.read_text(encoding="utf-8")))
            _require_no_children("SIGTERM-ignoring case")
            cleanup = False
        finally:
            if cleanup:
                pid = _read_pid(ignored_pid)
                if pid is not None:
                    _kill_owned_group(pid)
        _reap_adopted_children()


def main() -> int:
    check_resolution_contract()
    check_bounded_process_contract()
    cxx = find_compiler()
    host_ok = M.host_supports_avx_fma()
    compiler_ok = M.compiler_supports_avx_fma(cxx)
    with tempfile.TemporaryDirectory(prefix="nxrt-cpu-probe.") as tmp:
        work = pathlib.Path(tmp)
        baseline = compile_and_run(cxx, work, BASELINE_FLAGS, "baseline")
        if host_ok and compiler_ok:
            fma = compile_and_run(cxx, work, BASELINE_FLAGS + FMA_FLAGS, "fma")
            if baseline != fma:
                raise SystemExit("cpu compiler probe: outputs differ: %r != %r" % (baseline, fma))
            fma_status = "FMA passed"
        else:
            fma_status = "FMA unavailable (host_avx_fma=%s compiler_avx_fma=%s)" % (
                host_ok, compiler_ok,
            )
    fields = baseline.split()
    if len(fields) != 4:
        raise SystemExit("cpu compiler probe: unexpected output %r" % baseline)
    separate, fused, dseparate, dfused = fields
    if separate != "00000000" or dseparate != "0000000000000000":
        raise SystemExit("cpu compiler probe: separate arithmetic was contracted: %r" % baseline)
    if fused == "00000000" or dfused == "0000000000000000":
        raise SystemExit("cpu compiler probe: fused multiply-add lost precision: %r" % baseline)
    print("cpu compiler probe: %s baseline passed; %s (%s)" % (cxx, fma_status, baseline))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
