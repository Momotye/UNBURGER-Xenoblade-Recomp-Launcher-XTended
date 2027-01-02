#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check the maintained XC2 upstream patches are wired into both production builds.

The check reads the Linux boot script, the Windows CMake sources and the manifest writer from the
runtime tree. It requires the generated copies, the three maintained patch names, the patch
applier, the generated header include path and the fail-closed checks in both hosts. It does not
require the incoming patch content; the applier is also exercised in a temporary directory for a
missing patch and a hunk mismatch.
"""
from __future__ import annotations

import pathlib
import re
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True

HERE = pathlib.Path(__file__).resolve().parent
RUNTIME = HERE.parents[3]
BUILD_SCRIPT = RUNTIME / "targets/xc2ns2/native/build_native_boot.sh"
CMAKE_LISTS = RUNTIME / "CMakeLists.txt"
WINDOWS_HELPERS = RUNTIME / "cmake/windows_dll.cmake"
MANIFEST_WRITER = RUNTIME / "targets/xc2ns2/native/write_native_manifest.py"
APPLIER = RUNTIME / "targets/xc2ns2/native/apply_upstream_patch.py"

PATCHES = (
    "xc2_boot-frame-rate.diff",
    "xc2_nav_overlay-ui-language.diff",
    "xc2_party_switch-frame-menu.diff",
)
HEADER = "games/xc2ns2/xc2_frame_policy.h"


def require(text: str, needle: str, label: str) -> None:
    if needle not in text:
        raise AssertionError("%s: missing %s" % (label, needle))


def check_linux_boot(script: str) -> None:
    require(script, 'BOOT_SRC="$WORK/src/xc2_boot.cpp"', "Linux")
    require(script, 'NAV_SRC="$WORK/src/xc2_nav_overlay.cpp"', "Linux")
    require(script, 'PARTY_SRC="$WORK/src/xc2_party_switch.cpp"', "Linux")
    for source in ("BOOT_SRC", "NAV_SRC", "PARTY_SRC"):
        require(script, '"$%s"' % source, "Linux boot_sources")
    for patch in PATCHES:
        require(script, "patches/" + patch, "Linux patch")
        require(script, '--upstream-patch "$' + patch.split("-")[0].split("_")[1].upper() + '_PATCH"', "Linux manifest")
    require(script, 'need "$HERE/apply_upstream_patch.py"', "Linux")
    require(script, 'need "$RT/games/xc2ns2/xc2_frame_policy.h"', "Linux")
    require(script, '-I"$RT/games"', "Linux include path")
    require(script, '"$RT/games/xc2ns2/xc2_frame_policy.h"', "Linux code-generation identity")
    require(script, "apply_upstream_patch.py", "Linux patch applier")
    # The vendored translation units are generated, never compiled directly by boot_sources.
    for direct in ('"$UP/xc2_boot.cpp" \\', '"$UP/xc2_nav_overlay.cpp" \\', '"$UP/xc2_party_switch.cpp" \\'):
        if direct in script:
            raise AssertionError("Linux boot_sources compiles a vendored XC2 source directly: %s" % direct)


def check_windows_neighbourhood(cmake: str, helpers: str) -> None:
    for helper in ("nxrt_xc2_boot_source", "nxrt_xc2_nav_source", "nxrt_xc2_party_switch_source"):
        require(cmake, helper + "(", "Windows CMake")
        match = re.search(r"function\(\s*%s\b" % helper, helpers)
        if match is None:
            raise AssertionError("Windows helper is missing: %s" % helper)
        end = helpers.find("endfunction()", match.end())
        if end < 0:
            raise AssertionError("Windows helper has no endfunction(): %s" % helper)
        body = helpers[match.start():end]
        require(body, "find_package(Python3 COMPONENTS Interpreter REQUIRED)", helper)
        require(body, "FATAL_ERROR", helper)
        require(body, "add_custom_command", helper)
        require(body, "apply_upstream_patch.py", helper)
    for variable in ("_nxrt_xc2_boot", "_nxrt_xc2_nav", "_nxrt_xc2_party_switch"):
        require(cmake, "${" + variable + "}", "Windows CMake SOURCES")
    for direct in (
        "${CMAKE_CURRENT_SOURCE_DIR}/vendor/xc2/src/xc2_boot.cpp",
        "${CMAKE_CURRENT_SOURCE_DIR}/vendor/xc2/src/xc2_party_switch.cpp",
    ):
        if direct in cmake:
            raise AssertionError("Windows xc2_rt compiles a vendored patched source directly: %s" % direct)
    for patch in PATCHES:
        require(helpers, patch, "Windows patch")
    require(cmake, "${CMAKE_CURRENT_SOURCE_DIR}/games", "Windows include path")
    require(cmake, "${CMAKE_CURRENT_SOURCE_DIR}/games/xc2ns2", "Windows include path")
    for helper in ("nxrt_xc2_boot_source", "nxrt_xc2_party_switch_source"):
        match = re.search(r"function\(\s*%s\b" % helper, helpers)
        end = helpers.find("endfunction()", match.end())
        body = helpers[match.start():end]
        require(body, HEADER, helper)


def check_manifest_writer(writer: str) -> None:
    require(writer, '"--upstream-patch"', "manifest writer")
    require(writer, "action=\"append\"", "manifest writer")
    require(writer, "upstream_patch_args=args.upstream_patch", "manifest writer")


def check_applier_failures() -> None:
    with tempfile.TemporaryDirectory(prefix="xc2-patch-fail-") as temp:
        root = pathlib.Path(temp)
        source = root / "source.cpp"
        source.write_text("one\n", encoding="utf-8")
        missing_patch = root / "missing.diff"
        missing_out = root / "missing-out.cpp"
        result = subprocess.run(
            [sys.executable, "-B", str(APPLIER), "--source", str(source),
             "--patch", str(missing_patch), "--output", str(missing_out)],
            capture_output=True, text=True, timeout=30,
        )
        if result.returncode == 0:
            raise AssertionError("applier accepted a missing patch")
        bad_patch = root / "mismatch.diff"
        bad_patch.write_text("@@ -1 +1 @@\n-other\n+one\n", encoding="utf-8")
        bad_out = root / "bad-out.cpp"
        result = subprocess.run(
            [sys.executable, "-B", str(APPLIER), "--source", str(source),
             "--patch", str(bad_patch), "--output", str(bad_out)],
            capture_output=True, text=True, timeout=30,
        )
        if result.returncode == 0:
            raise AssertionError("applier accepted a hunk mismatch")
        if bad_out.exists():
            raise AssertionError("applier wrote an output for a mismatched patch")


def main() -> int:
    script = BUILD_SCRIPT.read_text(encoding="utf-8")
    cmake = CMAKE_LISTS.read_text(encoding="utf-8")
    helpers = WINDOWS_HELPERS.read_text(encoding="utf-8")
    writer = MANIFEST_WRITER.read_text(encoding="utf-8")
    check_linux_boot(script)
    check_windows_neighbourhood(cmake, helpers)
    check_manifest_writer(writer)
    check_applier_failures()
    print("xc2 boot patch wiring: passed")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except AssertionError as error:
        print("FAIL: %s" % error, file=sys.stderr)
        sys.exit(1)
