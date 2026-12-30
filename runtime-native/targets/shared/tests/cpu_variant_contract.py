#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""CPU variant contract for all four native build scripts.

Drives the production builders with the hermetic fake compiler. The expected selected variant is
derived from an independent host probe and the fake compiler's observed flag acceptance, then the
tests verify the recorded manifest, build identity and actual compiler arguments: the portable
baseline is the default, the FMA opt-in changes only lifted-object compile actions and archives,
a rerun reuses the FMA objects, compiler rejection and unknown values stay on the baseline, and
an unsupported host never takes the FMA path.
"""
from __future__ import annotations

import json
import os
import pathlib
import platform
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
HERE = pathlib.Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))
import fixture_builder as F  # noqa: E402

FMA = "x86_64+cx16+fma"
BASELINE = "x86_64+cx16"
FMA_FLAGS = ("-mavx", "-mfma")
HOST_PROBE_SOURCE = r"""
#include <cpuid.h>
static unsigned probe_xgetbv0(void) {
    unsigned lo = 0, hi = 0;
    __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
    return lo;
}
int main(void) {
    unsigned eax = 0, ebx = 0, ecx = 0, edx = 0;
    if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx)) return 1;
    const unsigned need = (1u << 27) | (1u << 28) | (1u << 12);
    if ((ecx & need) != need) return 1;
    return (probe_xgetbv0() & 0x6u) == 0x6u ? 0 : 1;
}
"""


class Checks:
    def __init__(self) -> None:
        self.count = 0

    def eq(self, label: str, got, wanted) -> None:
        if got != wanted:
            raise AssertionError(f"{label}: got {got!r}, wanted {wanted!r}")
        self.count += 1

    def true(self, label: str, value) -> None:
        if not value:
            raise AssertionError(label)
        self.count += 1


def independent_host_avx_fma() -> bool:
    if platform.system().lower() != "linux":
        return False
    if platform.machine().lower() not in ("x86_64", "amd64"):
        return False
    compiler = None
    for candidate in (
        "/usr/bin/cc", "/usr/bin/gcc", "/usr/bin/clang",
        "/bin/cc", "/bin/gcc", "/bin/clang",
    ):
        if os.path.isfile(candidate) and os.access(candidate, os.X_OK):
            compiler = candidate
            break
    if compiler is None:
        return False
    try:
        with tempfile.TemporaryDirectory(prefix="nxrt-contract-host.") as tmp:
            work = pathlib.Path(tmp)
            source = work / "probe.c"
            exe = work / "probe"
            source.write_text(HOST_PROBE_SOURCE, encoding="utf-8")
            env = {"LC_ALL": "C", "PATH": "/usr/bin:/bin", "TMPDIR": str(work)}
            built = subprocess.run(
                [compiler, "-O0", "-o", str(exe), str(source)],
                env=env, capture_output=True, text=True, timeout=30, check=False,
            )
            if built.returncode != 0:
                return False
            run = subprocess.run(
                [str(exe)], env=env, capture_output=True, text=True, timeout=10, check=False,
            )
            return run.returncode == 0
    except (OSError, subprocess.SubprocessError):
        return False


def compiler_accepts_fma(cxx: str) -> bool:
    try:
        result = subprocess.run(
            [cxx, *FMA_FLAGS, "-x", "c++", "-fsyntax-only", os.devnull],
            capture_output=True, text=True, timeout=30, check=False,
        )
    except (OSError, subprocess.SubprocessError):
        return False
    return result.returncode == 0


def manifest(fx: F.Fixture) -> dict:
    return json.loads((fx.install / "build/native/install-manifest.json").read_text(encoding="utf-8"))


def check_compile_args(c: Checks, label: str, events: list[dict], expect_fma: bool) -> None:
    c.true(f"{label} records compile events", bool(events))
    for event in events:
        src = str(event.get("src", ""))
        args = [str(arg) for arg in (event.get("args") or [])]
        c.true(f"{label} records compiler arguments for {src}", bool(args))
        c.true(f"{label} passes -mcx16 for {src}", "-mcx16" in args)
        c.true(f"{label} passes -std=c++20 for {src}", "-std=c++20" in args)
        c.true(f"{label} passes -ffp-contract=off for {src}", "-ffp-contract=off" in args)
        c.eq(f"{label} records -mavx for {src}", "-mavx" in args, expect_fma)
        c.eq(f"{label} records -mfma for {src}", "-mfma" in args, expect_fma)


def main() -> int:
    c = Checks()
    host_ok = independent_host_avx_fma()
    c.eq("production host probe agrees with independent probe",
         F.NM.host_supports_avx_fma(), host_ok)

    for title in ("xc1de", "xc2ns2", "xc3ns2", "xcxns2"):
        fx = F.Fixture(title)
        try:
            cfg = fx.cfg
            modules = cfg["modules"]
            lift_objects = len(modules) * 2
            compiler_ok = compiler_accepts_fma(str(fx.fake_cxx))
            expected = FMA if host_ok and compiler_ok else BASELINE

            baseline_result = fx.run()
            baseline_manifest = manifest(fx)
            baseline_doc = fx.build_identity()
            c.eq(f"{title} baseline manifest cpu", baseline_manifest["cpu"], BASELINE)
            c.eq(f"{title} baseline build identity cpu", baseline_doc["cpu_variant"], BASELINE)
            c.eq(f"{title} baseline lift flags", baseline_doc["lift_flags"], baseline_doc["flags"])
            c.true(f"{title} baseline boot flag set has no FMA",
                   all(flag not in baseline_doc["compile_actions"]["boot"]["spec"]["flags"]
                       for flag in FMA_FLAGS))
            c.true(f"{title} baseline lift flags have no FMA",
                   all(flag not in baseline_doc["lift_flags"] for flag in FMA_FLAGS))
            c.eq(f"{title} baseline lift compile count",
                 len(baseline_result["lift_compiles"]), lift_objects)
            c.true(f"{title} baseline compiles boot objects",
                   len(baseline_result["boot_compiles"]) > 0)
            c.eq(f"{title} baseline compile event count",
                 len(baseline_result["compile_events"]), len(baseline_result["compiles"]))
            check_compile_args(c, f"{title} baseline", baseline_result["compile_events"], False)

            fma_result = fx.run({"NXRT_NATIVE_CPU_VARIANT": FMA})
            selected = manifest(fx)
            selected_doc = fx.build_identity()
            c.eq(f"{title} FMA request manifest cpu", selected["cpu"], expected)
            c.eq(f"{title} FMA request identity cpu", selected_doc["cpu_variant"], expected)
            c.eq(f"{title} FMA request lifter calls",
                 len(fma_result["lift_calls"]), 1 if cfg["lift_driver"] else 0)
            if expected == FMA:
                c.eq(f"{title} FMA boot compiles", len(fma_result["boot_compiles"]), 0)
                c.eq(f"{title} FMA lift compiles",
                     len(fma_result["lift_compiles"]), lift_objects)
                c.eq(f"{title} FMA archives", len(fma_result["ar_calls"]), len(modules))
                c.true(f"{title} FMA manifest link changed",
                       selected["link"] != baseline_manifest["link"])
                c.true(f"{title} FMA closure changed",
                       selected_doc["linked_closure"]["digest"]
                       != baseline_doc["linked_closure"]["digest"])
                for flag in FMA_FLAGS:
                    c.true(f"{title} FMA lift flag recorded {flag}",
                           flag in selected_doc["lift_flags"])
                    c.true(f"{title} FMA boot flag absent {flag}",
                           flag not in selected_doc["flags"])
                c.true(f"{title} FMA boot compile action has no FMA",
                       all(flag not in selected_doc["compile_actions"]["boot"]["spec"]["flags"]
                           for flag in FMA_FLAGS))
                c.eq(f"{title} FMA compile event count",
                     len(fma_result["compile_events"]), lift_objects)
                c.true(f"{title} FMA recompiles only lift objects",
                       all("/build/lift/" in event.get("src", "")
                           for event in fma_result["compile_events"]))
                check_compile_args(c, f"{title} FMA", fma_result["compile_events"], True)
            else:
                c.eq(f"{title} unsupported FMA manifest cpu", selected["cpu"], BASELINE)
                c.eq(f"{title} unsupported FMA link", selected["link"], baseline_manifest["link"])
                c.eq(f"{title} unsupported FMA boot compiles",
                     len(fma_result["boot_compiles"]), 0)
                c.eq(f"{title} unsupported FMA lift compiles",
                     len(fma_result["lift_compiles"]), 0)
                c.eq(f"{title} unsupported FMA archives", len(fma_result["ar_calls"]), 0)
                c.eq(f"{title} unsupported FMA compile events",
                     len(fma_result["compile_events"]), 0)

            before = (fx.install / "build/native/install-manifest.json").read_bytes()
            rerun = fx.run({"NXRT_NATIVE_CPU_VARIANT": FMA})
            c.eq(f"{title} FMA rerun boot compiles", len(rerun["boot_compiles"]), 0)
            c.eq(f"{title} FMA rerun lift compiles", len(rerun["lift_compiles"]), 0)
            c.eq(f"{title} FMA rerun archives", len(rerun["ar_calls"]), 0)
            c.eq(f"{title} FMA rerun manifest stable",
                 (fx.install / "build/native/install-manifest.json").read_bytes(), before)

            fallback_result = fx.run({"NXRT_NATIVE_CPU_VARIANT": FMA, "FAKE_FAIL_FMA": "1"})
            fallback = manifest(fx)
            fallback_doc = fx.build_identity()
            c.eq(f"{title} rejected compiler manifest cpu", fallback["cpu"], BASELINE)
            c.eq(f"{title} rejected compiler identity cpu",
                 fallback_doc["cpu_variant"], BASELINE)
            c.eq(f"{title} rejected compiler link", fallback["link"], baseline_manifest["link"])
            c.eq(f"{title} rejected compiler lifter calls",
                 len(fallback_result["lift_calls"]), 1 if cfg["lift_driver"] else 0)
            if expected == FMA:
                c.eq(f"{title} fallback boot compiles",
                     len(fallback_result["boot_compiles"]), 0)
                c.eq(f"{title} fallback lift compiles",
                     len(fallback_result["lift_compiles"]), lift_objects)
                c.eq(f"{title} fallback archives",
                     len(fallback_result["ar_calls"]), len(modules))
                c.true(f"{title} fallback lift flags have no FMA",
                       all(flag not in fallback_doc["lift_flags"] for flag in FMA_FLAGS))
                c.eq(f"{title} fallback compile event count",
                     len(fallback_result["compile_events"]), lift_objects)
                check_compile_args(c, f"{title} fallback",
                                   fallback_result["compile_events"], False)
            else:
                c.eq(f"{title} fallback baseline boot compiles",
                     len(fallback_result["boot_compiles"]), 0)
                c.eq(f"{title} fallback baseline lift compiles",
                     len(fallback_result["lift_compiles"]), 0)
                c.eq(f"{title} fallback baseline archives",
                     len(fallback_result["ar_calls"]), 0)
                c.eq(f"{title} fallback baseline compile events",
                     len(fallback_result["compile_events"]), 0)

            unknown_result = fx.run({"NXRT_NATIVE_CPU_VARIANT": "x86_64+unknown"})
            c.eq(f"{title} unknown variant manifest cpu", manifest(fx)["cpu"], BASELINE)
            c.eq(f"{title} unknown variant link",
                 manifest(fx)["link"], baseline_manifest["link"])
            c.eq(f"{title} unknown variant boot compiles",
                 len(unknown_result["boot_compiles"]), 0)
            c.eq(f"{title} unknown variant lift compiles",
                 len(unknown_result["lift_compiles"]), 0)
            c.eq(f"{title} unknown variant archives", len(unknown_result["ar_calls"]), 0)
        finally:
            fx.close()
    print(f"cpu variant contract: {c.count} checks passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
