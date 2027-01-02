#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check the Windows Xenoblade 2 runtime build compiles the maintained boot and party-switch sources.

The Windows runtime DLL compiles build-tree copies of the vendored xc2_boot.cpp and
xc2_party_switch.cpp with the maintained frame-rate and frame-menu diffs applied. This check reads
the production CMake wiring, runs the production CMake helpers in a temporary project, requires the
generated sources, the new frame-policy header, the patches, the applier and a Python interpreter,
and compares each generated output byte for byte with running apply_upstream_patch.py directly.
Missing inputs or a missing header fail configuration. A direct vendored source fails the check.
"""
from __future__ import annotations

import os
import pathlib
import re
import shutil
import signal
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True

HERE = pathlib.Path(__file__).resolve().parent
RUNTIME = HERE.parents[3]
APPLIER = "targets/xc2ns2/native/apply_upstream_patch.py"
HEADER = "games/xc2ns2/xc2_frame_policy.h"
CASES = {
    "boot": {
        "helper": "nxrt_xc2_boot_source",
        "variable": "_boot",
        "source": "vendor/xc2/src/xc2_boot.cpp",
        "patch": "targets/xc2ns2/native/patches/xc2_boot-frame-rate.diff",
        "generated": "xc2_upstream/xc2_boot.cpp",
        "marker": '#include "xc2ns2/xc2_frame_policy.h"',
    },
    "party": {
        "helper": "nxrt_xc2_party_switch_source",
        "variable": "_party",
        "source": "vendor/xc2/src/xc2_party_switch.cpp",
        "patch": "targets/xc2ns2/native/patches/xc2_party_switch-frame-menu.diff",
        "generated": "xc2_upstream/xc2_party_switch.cpp",
        "marker": "g_high_rate_supported",
    },
}


def run_command(command: list[str], cwd: pathlib.Path | None = None, timeout: int = 180) -> tuple[int, str]:
    env = os.environ.copy()
    env["PYTHONDONTWRITEBYTECODE"] = "1"
    options: dict[str, object] = {}
    if os.name == "nt":
        options["creationflags"] = getattr(subprocess, "CREATE_NEW_PROCESS_GROUP", 0)
    else:
        options["start_new_session"] = True
    process = subprocess.Popen(
        command,
        cwd=str(cwd) if cwd else None,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        env=env,
        **options,
    )
    try:
        output, _ = process.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        if os.name == "nt":
            process.terminate()
        else:
            os.killpg(process.pid, signal.SIGTERM)
        try:
            output, _ = process.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            if os.name == "nt":
                process.kill()
            else:
                os.killpg(process.pid, signal.SIGKILL)
            output, _ = process.communicate()
        raise AssertionError("command timed out after %d s: %s\n%s" % (timeout, " ".join(command), output))
    return process.returncode, output


def balanced_call(text: str, marker: str) -> tuple[int, int, str]:
    start = text.find(marker)
    if start < 0:
        raise AssertionError("missing CMake call: %s" % marker)
    open_index = text.find("(", start)
    if open_index < 0:
        raise AssertionError("missing opening parenthesis after %s" % marker)
    depth = 0
    for index in range(open_index, len(text)):
        char = text[index]
        if char == "(":
            depth += 1
        elif char == ")":
            depth -= 1
            if depth == 0:
                return start, index + 1, text[start : index + 1]
    raise AssertionError("unbalanced CMake call: %s" % marker)


def check_windows_cmake_wiring(cmake_text: str, helper_text: str) -> None:
    win32_start = cmake_text.find("if(WIN32 AND TARGET nxrt_gfx AND NXRT_BUILD_GAMES)")
    if win32_start < 0:
        raise AssertionError("CMakeLists.txt lost the Windows runtime DLL block")
    add_start, _, add_call = balanced_call(cmake_text, "nxrt_add_runtime_dll(xc2_rt")
    if add_start < win32_start:
        raise AssertionError("nxrt_add_runtime_dll(xc2_rt) is outside the Windows runtime DLL block")
    xc2_block = cmake_text.rfind('if("xc2ns2" IN_LIST NXRT_GAMES)', win32_start, add_start)
    if xc2_block < win32_start:
        raise AssertionError("nxrt_add_runtime_dll(xc2_rt) is outside the xc2ns2 runtime DLL block")
    sources = re.search(r"\bSOURCES\b(.*?)\bLIBRARIES\b", add_call, re.S)
    if sources is None:
        raise AssertionError("nxrt_add_runtime_dll(xc2_rt) has no SOURCES list")

    for label, case in CASES.items():
        call_pattern = re.compile(
            r"(?m)^[ \t]*%s\(\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)[ \t]*(?:#.*)?$" % re.escape(case["helper"])
        )
        match = call_pattern.search(cmake_text)
        if match is None:
            raise AssertionError("CMakeLists.txt does not call %s for the Windows xc2_rt target" % case["helper"])
        variable = match.group(1)
        if match.start() < xc2_block or match.start() > add_start:
            raise AssertionError("%s is outside the xc2ns2 runtime DLL block" % case["helper"])
        if f"${{{variable}}}" not in sources.group(1):
            raise AssertionError("xc2_rt SOURCES does not use the generated %s source ${%s}" % (label, variable))
        if f"${case['source']}" in sources.group(1) or pathlib.Path(case["source"]).name in sources.group(1):
            raise AssertionError("xc2_rt SOURCES names the vendored %s source directly" % label)

        function_start = re.search(r"function\(\s*%s\b" % re.escape(case["helper"]), helper_text)
        if function_start is None:
            raise AssertionError("cmake/windows_dll.cmake lost %s" % case["helper"])
        function_end = helper_text.find("endfunction()", function_start.end())
        if function_end < 0:
            raise AssertionError("%s has no endfunction()" % case["helper"])
        helper = helper_text[function_start.start() : function_end]
        for required in (case["source"], case["patch"], APPLIER, HEADER):
            if required not in helper:
                raise AssertionError("%s no longer requires %s" % (case["helper"], required))
        find_python = re.search(r"find_package\(\s*Python3\b([^)]*)\)", helper)
        if find_python is None:
            raise AssertionError("%s does not require a Python interpreter" % case["helper"])
        python_args = find_python.group(1)
        if "QUIET" in python_args:
            raise AssertionError("%s still searches for Python optionally" % case["helper"])
        if not re.search(r"\bREQUIRED\b", python_args):
            raise AssertionError("%s does not require a Python interpreter" % case["helper"])
        if not re.search(r"\bCOMPONENTS\b[^)]*\bInterpreter\b", python_args):
            raise AssertionError("%s does not request the Python interpreter component" % case["helper"])
        if "FATAL_ERROR" not in helper:
            raise AssertionError("%s does not stop the build on a missing input" % case["helper"])
        if re.search(r'set\(\s*\$\{out\}\s+"\$\{_src\}"', helper):
            raise AssertionError("%s still returns the vendored source" % case["helper"])
        if "add_custom_command" not in helper:
            raise AssertionError("%s does not generate the patched source" % case["helper"])

    _, _, includes_call = balanced_call(cmake_text, "target_include_directories(xc2_rt")
    for directory in ("${CMAKE_CURRENT_SOURCE_DIR}/games", "${CMAKE_CURRENT_SOURCE_DIR}/games/xc2ns2"):
        if directory not in includes_call:
            raise AssertionError("xc2_rt include directories no longer contain %s" % directory)


def expect(condition: bool, message: str, results: list[str]) -> None:
    if not condition:
        raise AssertionError(message)
    results.append(message)


def create_fixture(fixture: pathlib.Path, copies: dict[str, pathlib.Path], labels: list[str]) -> None:
    for relative, original in copies.items():
        destination = fixture / relative
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(original, destination)
    lines = [
        "cmake_minimum_required(VERSION 3.25)",
        "project(nxrt_xc2_frame_sources_contract LANGUAGES NONE)",
        "include(cmake/windows_dll.cmake)",
    ]
    for label in labels:
        lines.append("%s(%s)" % (CASES[label]["helper"], CASES[label]["variable"]))
        lines.append(
            'file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/generated-%s-path.txt" CONTENT "${%s}\\n")'
            % (label, CASES[label]["variable"])
        )
    lines.append(
        "add_custom_target(nxrt_xc2_frame_sources_contract ALL DEPENDS %s)"
        % " ".join('"${%s}"' % CASES[label]["variable"] for label in labels)
    )
    (fixture / "CMakeLists.txt").write_text("\n".join(lines) + "\n", encoding="utf-8")


def configure_fixture(
    cmake: str,
    fixture: pathlib.Path,
    build: pathlib.Path,
    extra: list[str] | None = None,
) -> tuple[int, str]:
    command = [cmake, "-S", str(fixture), "-B", str(build)]
    ninja = shutil.which("ninja")
    if ninja is not None:
        command += ["-G", "Ninja"]
    command += ["-DCMAKE_BUILD_TYPE=Release"]
    if extra:
        command += extra
    return run_command(command)


def main() -> int:
    cmake = shutil.which("cmake")
    if cmake is None:
        raise AssertionError("cmake is not on PATH")
    python = sys.executable

    cmake_text = (RUNTIME / "CMakeLists.txt").read_text(encoding="utf-8")
    helper_text = (RUNTIME / "cmake" / "windows_dll.cmake").read_text(encoding="utf-8")
    check_windows_cmake_wiring(cmake_text, helper_text)

    copies: dict[str, pathlib.Path] = {
        "cmake/windows_dll.cmake": RUNTIME / "cmake" / "windows_dll.cmake",
        APPLIER: RUNTIME / APPLIER,
        HEADER: RUNTIME / HEADER,
    }
    for case in CASES.values():
        copies[case["source"]] = RUNTIME / case["source"]
        copies[case["patch"]] = RUNTIME / case["patch"]
    for path in copies.values():
        if not path.is_file():
            raise AssertionError("missing input: %s" % path)

    results: list[str] = []
    expect(True, "Windows CMake wiring uses the generated boot and party-switch sources and header", results)

    with tempfile.TemporaryDirectory(prefix="nxrt-xc2-windows-frame-") as temp_name:
        temp = pathlib.Path(temp_name)
        fixture = temp / "fixture"
        create_fixture(fixture, copies, ["boot", "party"])
        build = temp / "build"
        rc, output = configure_fixture(cmake, fixture, build)
        if rc != 0:
            raise AssertionError("CMake configure failed (%d):\n%s" % (rc, output))
        rc, output = run_command([cmake, "--build", str(build), "--target", "nxrt_xc2_frame_sources_contract"])
        if rc != 0:
            raise AssertionError("CMake build of the generated frame sources failed (%d):\n%s" % (rc, output))

        for label, case in CASES.items():
            generated_path = pathlib.Path(
                (build / ("generated-%s-path.txt" % label)).read_text(encoding="utf-8").strip()
            ).resolve()
            expect(
                generated_path == (build / case["generated"]).resolve(),
                "Windows %s source is generated under the build tree" % label,
                results,
            )
            expect(generated_path.is_file(), "generated Windows %s source exists" % label, results)
            expect(
                generated_path != (RUNTIME / case["source"]).resolve(),
                "generated Windows %s source is not the vendored file" % label,
                results,
            )
            expected = temp / ("expected-%s.cpp" % label)
            rc, output = run_command(
                [
                    python,
                    "-B",
                    str(RUNTIME / APPLIER),
                    "--source",
                    str(RUNTIME / case["source"]),
                    "--patch",
                    str(RUNTIME / case["patch"]),
                    "--output",
                    str(expected),
                ]
            )
            if rc != 0:
                raise AssertionError("independent %s patch application failed (%d):\n%s" % (label, rc, output))
            expect(
                generated_path.read_bytes() == expected.read_bytes(),
                "Windows build output equals the maintained %s patch applied to the vendored source" % label,
                results,
            )
            generated_text = generated_path.read_text(encoding="utf-8")
            expect(
                case["marker"] in generated_text,
                "generated Windows %s source keeps the maintained change" % label,
                results,
            )

        for label, case in CASES.items():
            for missing_label, relative in (
                ("vendored source", case["source"]),
                ("maintained patch", case["patch"]),
                ("patch applier", APPLIER),
                ("frame-policy header", HEADER),
            ):
                case_root = temp / ("missing-%s-%s" % (label, pathlib.Path(relative).stem))
                create_fixture(case_root / "fixture", copies, [label])
                (case_root / "fixture" / relative).unlink()
                rc, _output = configure_fixture(cmake, case_root / "fixture", case_root / "build")
                expect(
                    rc != 0,
                    "CMake configure fails when the %s is missing for the %s helper" % (missing_label, label),
                    results,
                )

            disabled = temp / ("python-disabled-%s" % label)
            create_fixture(disabled / "fixture", copies, [label])
            rc, _output = configure_fixture(
                cmake,
                disabled / "fixture",
                disabled / "build",
                ["-DCMAKE_DISABLE_FIND_PACKAGE_Python3=TRUE"],
            )
            expect(
                rc != 0,
                "CMake configure fails when Python is unavailable for the %s helper" % label,
                results,
            )

    print("windows frame sources: %d passed, 0 failed" % len(results))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except AssertionError as error:
        print("FAIL: %s" % error, file=sys.stderr)
        sys.exit(1)
