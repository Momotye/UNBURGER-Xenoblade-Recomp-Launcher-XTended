#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Canonical native ELF install-manifest document shared by all four title build scripts.

`write_native_manifest.py` in each target is a thin wrapper around this module. The Rust
writers in `launcher-core::setup` compute the same document; the document keys, the closure
label sets, the compiler identity object and the pretty JSON formatting must stay byte-identical
so a manifest written by the build script and one written by the launcher never disagree.
"""
from __future__ import annotations

import functools
import hashlib
import json
import os
import pathlib
import platform
import re
import shutil
import signal
import struct
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True

CPU_VARIANT = "x86_64+cx16"
CPU_VARIANT_FMA = "x86_64+cx16+fma"
CPU_VARIANTS = (CPU_VARIANT, CPU_VARIANT_FMA)
CPU_VARIANT_FLAGS = {CPU_VARIANT: (), CPU_VARIANT_FMA: ("-mavx", "-mfma")}
PACKAGE_BUCKET = 0x40000
MODULES_7 = ("rtld", "main", "subsdk0", "subsdk1", "subsdk2", "subsdk3", "sdk")
MODULES_4 = ("rtld", "main", "subsdk0", "sdk")
RUNTIME_ARCHIVES = (
    "libnxrt_gfx.a",
    "libnxrt.a",
    "libnxrt_imgui.a",
    "libnxrt_volk.a",
    "libnxrt_tiling.a",
    "libnxrt_astc2bc7.a",
    "libnxrt_zstd.a",
    "_deps/sdl3-build/libSDL3.a",
)

TITLE_CONFIG = {
    "xc1de": {
        "exe": "xc1_boot",
        "modules": MODULES_7,
        "exefs_rel": "build/exefs-patched",
        "sites": ("app/xc1/sites", "app/sites", "app/xc1de/sites"),
        "game": "xc1de",
        "target_sources": ("x2_opus301.cpp", "x2_audio301.cpp"),
        "lift_evidence": "records",
        "target_files": None,
    },
    "xc2ns2": {
        "exe": "xc2_boot",
        "modules": MODULES_7,
        "exefs_rel": None,
        "sites": ("app/xc2/sites",),
        "game": "xc2ns2",
        "target_sources": (
            "xc2_boot.cpp", "x2_opus301.cpp", "x2_audio301.cpp", "xc2_nav_overlay.cpp",
            "xc2_nav_mesh.cpp", "xc2_party_overlay.cpp", "xc2_party_switch.cpp",
            "xc2_prompts.cpp", "xc2_game_state.cpp", "xc2_gfx_enhance.cpp",
            "xc2_toon_grad.cpp", "xc2_wardrobe.cpp", "voice/xc2_voice_db.cpp",
            "voice/xc2_voice_director.cpp", "voice/xc2_voice_hooks.cpp",
            "voice/xc2_voice_overlay.cpp", "voice/xc2_voice_renderer.cpp",
        ),
        "lift_evidence": "manifest",
        "target_files": (
            "build_native_boot.sh", "msvc_int64_compat.h", "boot_compat.cpp",
            "windows_shim/windows.h",
        ),
    },
    "xc3ns2": {
        "exe": "xc3_boot",
        "modules": MODULES_7,
        "exefs_rel": "build/exefs-patched",
        "sites": ("app/xc3/sites", "app/sites", "app/xc3ns2/sites"),
        "game": "xc3ns2",
        "target_sources": ("xc3_boot.cpp", "xc3_fixes.cpp", "x2_audio301.cpp", "x2_opus301.cpp"),
        "lift_evidence": "manifest-or-state",
        "target_files": ("build_native_boot.sh", "msvc_int64_compat.h", "windows_shim/windows.h"),
    },
    "xcxns2": {
        "exe": "xcx_boot",
        "modules": MODULES_4,
        "exefs_rel": "build/exefs-patched",
        "sites": ("app/xcx/sites", "app/sites", "app/xcxns2/sites"),
        "game": "xcxns2",
        "target_sources": ("x2_opus301.cpp", "x2_audio301.cpp"),
        "lift_evidence": "records",
        "target_files": None,
    },
}


def platform_namespace() -> str:
    system = platform.system().lower()
    if system == "linux":
        return "linux-elf"
    if system == "windows":
        return "windows-pe-coff"
    if system == "darwin":
        return "darwin-macho"
    return "generic-" + (system or "unknown")


def normalize_cpu_variant(value) -> str:
    if value is None or value == "":
        return CPU_VARIANT
    if value not in CPU_VARIANTS:
        raise SystemExit("cpu variant: unknown variant %r" % (value,))
    return value


def cpu_variant_flags(value) -> list[str]:
    return list(CPU_VARIANT_FLAGS[normalize_cpu_variant(value)])


_CPU_HOST_PROBE_SOURCE = r"""
#include <cpuid.h>

static unsigned nxrt_xgetbv0(void) {
    unsigned lo = 0, hi = 0;
    __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
    return lo;
}

int main(void) {
    unsigned eax = 0, ebx = 0, ecx = 0, edx = 0;
    if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx)) {
        return 1;
    }
    const unsigned osxsave = 1u << 27;
    const unsigned avx = 1u << 28;
    const unsigned fma = 1u << 12;
    if ((ecx & (osxsave | avx | fma)) != (osxsave | avx | fma)) {
        return 1;
    }
    return (nxrt_xgetbv0() & 0x6u) == 0x6u ? 0 : 1;
}
"""
_HOST_PROBE_COMPILERS = (
    "/usr/bin/cc",
    "/usr/bin/gcc",
    "/usr/bin/clang",
    "/bin/cc",
    "/bin/gcc",
    "/bin/clang",
    "/usr/local/bin/cc",
    "/usr/local/bin/gcc",
    "/usr/local/bin/clang",
)
_HOST_PROBE_TIMEOUT = 30.0


_TERMINATE_GRACE = 1.0


def _reap_process(proc: subprocess.Popen, timeout: float) -> tuple[str, str]:
    try:
        stdout, stderr = proc.communicate(timeout=timeout)
        return stdout, stderr
    except subprocess.TimeoutExpired:
        return "", ""
    except (OSError, subprocess.SubprocessError):
        return "", ""


def _terminate_process(proc: subprocess.Popen, grace: float = _TERMINATE_GRACE) -> tuple[str, str]:
    """Stop a timed-out child with bounded TERM/KILL and reap it.

    On POSIX the child owns the session process group created by `_run_bounded`; signal that
    whole group so a descendant that inherited the pipes cannot survive. On other hosts terminate
    and then kill the child process itself.
    """
    if os.name == "posix":
        pgid = proc.pid
        # A leader can exit while a descendant still holds the inherited pipes open. Signal the
        # whole owned process group before reaping the leader so descendants do not survive.
        try:
            os.killpg(pgid, signal.SIGTERM)
        except OSError:
            pass
        stdout, stderr = _reap_process(proc, grace)
        group_alive = True
        try:
            os.killpg(pgid, 0)
        except OSError:
            group_alive = False
        if group_alive or proc.poll() is None:
            try:
                os.killpg(pgid, signal.SIGKILL)
            except OSError:
                pass
            try:
                proc.kill()
            except OSError:
                pass
            more_out, more_err = _reap_process(proc, grace)
            if not stdout:
                stdout = more_out
            if not stderr:
                stderr = more_err
        try:
            proc.wait(timeout=grace)
        except (OSError, subprocess.SubprocessError):
            pass
        return stdout, stderr
    try:
        proc.terminate()
    except OSError:
        pass
    stdout, stderr = _reap_process(proc, grace)
    if proc.poll() is None:
        try:
            proc.kill()
        except OSError:
            pass
        more_out, more_err = _reap_process(proc, grace)
        if not stdout:
            stdout = more_out
        if not stderr:
            stderr = more_err
    try:
        proc.wait(timeout=grace)
    except (OSError, subprocess.SubprocessError):
        pass
    return stdout, stderr


def _run_bounded(args, timeout: float, env=None, cwd=None):
    """Run one command bounded by timeout and reaped on exit.

    On POSIX the command starts in a new session and process group; other hosts terminate and
    reap the child directly.
    """
    try:
        proc = subprocess.Popen(
            args,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            env=env,
            cwd=cwd,
            text=True,
            start_new_session=(os.name == "posix"),
        )
    except OSError:
        return None, "", ""
    try:
        stdout, stderr = proc.communicate(timeout=timeout)
        return proc.returncode, stdout, stderr
    except subprocess.TimeoutExpired:
        stdout, stderr = _terminate_process(proc)
        return None, stdout, stderr
    except (OSError, subprocess.SubprocessError):
        _terminate_process(proc)
        return None, "", ""


def _host_probe_compiler() -> str | None:
    for candidate in _HOST_PROBE_COMPILERS:
        if os.path.isfile(candidate) and os.access(candidate, os.X_OK):
            return candidate
    return None


@functools.lru_cache(maxsize=1)
def _probe_host_avx_fma() -> bool:
    if platform.system().lower() != "linux":
        return False
    if platform.machine().lower() not in ("x86_64", "amd64"):
        return False
    compiler = _host_probe_compiler()
    if compiler is None:
        return False
    try:
        with tempfile.TemporaryDirectory(prefix="nxrt-host-cpu.") as tmp:
            work = pathlib.Path(tmp)
            source = work / "probe.c"
            executable = work / "probe"
            source.write_text(_CPU_HOST_PROBE_SOURCE, encoding="utf-8")
            env = {
                "LC_ALL": "C",
                "PATH": "/usr/bin:/bin",
                "TMPDIR": str(work),
            }
            rc, _, _ = _run_bounded(
                [compiler, "-O0", "-o", str(executable), str(source)],
                _HOST_PROBE_TIMEOUT,
                env=env,
                cwd=str(work),
            )
            if rc != 0 or not executable.is_file():
                return False
            rc, _, _ = _run_bounded(
                [str(executable)],
                _HOST_PROBE_TIMEOUT,
                env=env,
                cwd=str(work),
            )
            return rc == 0
    except (OSError, ValueError):
        return False


def host_supports_avx_fma() -> bool:
    """True when a compiled CPUID probe reports AVX/FMA and the OS XMM/YMM state (XCR0)."""
    return _probe_host_avx_fma()


def compiler_supports_avx_fma(cxx: str, timeout: float = 30.0) -> bool:
    env = dict(os.environ)
    env.setdefault("LC_ALL", "C")
    rc, _, _ = _run_bounded(
        [cxx, "-mavx", "-mfma", "-x", "c++", "-fsyntax-only", os.devnull],
        timeout,
        env=env,
    )
    return rc == 0


def resolve_cpu_variant(requested=None, compiler_cmd=None) -> str:
    if requested is None:
        requested = os.environ.get("NXRT_NATIVE_CPU_VARIANT", "")
    if requested in ("", CPU_VARIANT):
        return CPU_VARIANT
    if requested != CPU_VARIANT_FMA:
        return CPU_VARIANT
    if not host_supports_avx_fma():
        return CPU_VARIANT
    cxx = str(compiler_cmd or os.environ.get("CXX") or "clang++")
    if not compiler_supports_avx_fma(cxx):
        return CPU_VARIANT
    return CPU_VARIANT_FMA


def validate_selected_cpu_variant(cpu_variant: str, compiler_cmd: str | None = None) -> str:
    cpu_variant = normalize_cpu_variant(cpu_variant)
    if cpu_variant != CPU_VARIANT_FMA:
        return cpu_variant
    if not host_supports_avx_fma():
        raise SystemExit("cpu variant: x86_64+cx16+fma is not supported by this host")
    cxx = str(compiler_cmd or os.environ.get("CXX") or "clang++")
    if not compiler_supports_avx_fma(cxx):
        raise SystemExit("cpu variant: %s does not accept -mavx -mfma" % cxx)
    return cpu_variant


def canonical_bytes(value) -> bytes:
    return json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=True).encode("utf-8")


def canonical_digest(value) -> str:
    return hashlib.sha256(canonical_bytes(value)).hexdigest()


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def file_fingerprint_fast(path: pathlib.Path) -> str:
    try:
        size = path.stat().st_size
    except OSError:
        return ""
    if size <= 262144:
        return "%d:%s" % (size, sha256_file(path))
    h = hashlib.sha256()
    with path.open("rb") as handle:
        h.update(handle.read(65536))
        handle.seek(max(0, size - 65536))
        h.update(handle.read(65536))
    return "%d:%s" % (size, h.hexdigest())


def hash_named_files(pairs) -> str:
    h = hashlib.sha256()
    for label, path in sorted(pairs, key=lambda item: item[0]):
        path = pathlib.Path(path)
        if path.is_file():
            h.update(label.encode("utf-8"))
            h.update(b"\0")
            h.update(sha256_file(path).encode("ascii"))
            h.update(b"\n")
    return h.hexdigest()


def collect_tree(root: pathlib.Path, label_prefix: str, skip_dirs=()):
    out = []
    if not root.is_dir():
        return out
    for path in sorted(root.rglob("*")):
        if path.is_dir():
            continue
        if not path.is_file():
            continue
        relative = path.relative_to(root)
        if any(part in skip_dirs for part in relative.parts[:-1]):
            continue
        out.append((label_prefix + "/" + relative.as_posix(), path))
    return out


def python_files(root: pathlib.Path, base: pathlib.Path, out: list) -> None:
    if not root.is_dir():
        return
    for path in sorted(root.rglob("*.py")):
        if path.is_file():
            out.append(("nxrecomp/" + path.relative_to(base).as_posix(), path))


def lift_tool_hash(payload: pathlib.Path) -> str:
    pairs = []
    for root in (
        payload / "tools" / "python" / "Lib" / "site-packages" / "nxrecomp",
        payload / "third_party" / "nxrecomp" / "recomp" / "nxrecomp",
    ):
        if root.is_dir():
            python_files(root, root, pairs)
            break
    h = hashlib.sha256()
    h.update(("bucket=0x%x\n" % PACKAGE_BUCKET).encode("ascii"))
    h.update(hash_named_files(pairs).encode("ascii"))
    return h.hexdigest()


def sites_dir(install: pathlib.Path, title: str) -> pathlib.Path:
    cfg = TITLE_CONFIG[title]
    for rel in cfg["sites"]:
        candidate = install / rel
        if (candidate / "sites-main.txt").is_file():
            return candidate
    raise SystemExit(
        "lift: no sites-main.txt under %s; the package must install its lift site lists"
        % (install / "app")
    )


def lift_inputs_hash(payload: pathlib.Path, exefs: pathlib.Path, sites: pathlib.Path,
                     modules) -> dict:
    tool = lift_tool_hash(payload)
    out = {}
    for module in modules:
        h = hashlib.sha256()
        h.update(file_fingerprint_fast(exefs / module).encode("ascii"))
        h.update(b"\n")
        site_file = sites / ("sites-%s.txt" % module)
        if site_file.is_file():
            h.update(sha256_file(site_file).encode("ascii"))
        out[module] = h.hexdigest()
    return {"tool": tool, "modules": out}


def native_abi(runtime_native: pathlib.Path) -> dict:
    ctx = runtime_native / "recomp" / "include" / "nxrecomp" / "ctx.h"
    nxrt_abi = runtime_native / "include" / "nxrt" / "abi.h"
    for needed in (ctx, nxrt_abi):
        if not needed.is_file():
            raise SystemExit("abi: missing %s" % needed)
    ctx_text = ctx.read_text(encoding="utf-8")
    m = re.search(r"^#define\s+NXRECOMP_ABI_VERSION\s+(\d+)", ctx_text, re.MULTILINE)
    if not m:
        raise SystemExit("abi: NXRECOMP_ABI_VERSION not found in %s" % ctx)
    version = int(m.group(1))
    abi_text = nxrt_abi.read_text(encoding="utf-8")
    m_abi = re.search(r"constexpr\s+uint32_t\s+kAbiVersion\s*=\s*(\d+)", abi_text)
    if not m_abi:
        raise SystemExit("abi: nxrt::kAbiVersion not found in %s" % nxrt_abi)
    k_abi_version = int(m_abi.group(1))
    if k_abi_version != version:
        raise SystemExit("abi: NXRECOMP_ABI_VERSION=%d but nxrt::kAbiVersion=%d" % (version, k_abi_version))
    headers = {}
    pairs = []
    for header in sorted((runtime_native / "recomp" / "include" / "nxrecomp").glob("*.h")):
        label = "nxrecomp/" + header.name
        headers[label] = sha256_file(header)
        pairs.append((label, header))
    headers["nxrt/abi.h"] = sha256_file(nxrt_abi)
    pairs.append(("nxrt/abi.h", nxrt_abi))
    signature = hash_named_files(pairs)
    return {
        "source": "nxrecomp_headers",
        "note": "NXRECOMP_ABI_VERSION + recomp headers; no PE exports (ELF target)",
        "version": version,
        "kAbiVersion": k_abi_version,
        "headers": headers,
        "count": len(headers),
        "sha256": signature,
    }


def elf_identity(exe: pathlib.Path, label: str) -> dict:
    data = exe.read_bytes()
    if len(data) < 64 or data[:4] != b"\x7fELF":
        raise SystemExit("artifact: %s is not an ELF file" % exe)
    ei_class, ei_data = data[4], data[5]
    if ei_class != 2 or ei_data != 1:
        raise SystemExit("artifact: %s is not a 64-bit little-endian ELF" % exe)
    e_type, e_machine = struct.unpack_from("<HH", data, 16)
    e_shoff = struct.unpack_from("<Q", data, 40)[0]
    e_shentsize, e_shnum = struct.unpack_from("<HH", data, 58)
    build_id = None
    for i in range(e_shnum):
        base = e_shoff + i * e_shentsize
        if base + 40 > len(data):
            break
        sh_type = struct.unpack_from("<I", data, base + 4)[0]
        sh_offset = struct.unpack_from("<Q", data, base + 24)[0]
        sh_size = struct.unpack_from("<Q", data, base + 32)[0]
        if sh_type != 7:
            continue
        pos, end = sh_offset, min(sh_offset + sh_size, len(data))
        while pos + 12 <= end:
            namesz, descsz, ntype = struct.unpack_from("<III", data, pos)
            name_end = pos + 12 + ((namesz + 3) & ~3)
            desc_start = name_end
            desc_end = desc_start + descsz
            name = data[pos + 12:pos + 12 + namesz].rstrip(b"\0")
            if ntype == 3 and name == b"GNU" and desc_end <= end:
                build_id = data[desc_start:desc_end].hex()
                break
            pos = (desc_end + 3) & ~3
        if build_id:
            break
    if build_id is None:
        raise SystemExit("artifact: %s has no GNU build-id note" % exe)
    return {
        "path": label,
        "format": "ELF 64-bit LSB executable, x86-64",
        "elf_type": "EXEC" if e_type == 2 else "DYN" if e_type == 3 else str(e_type),
        "machine": e_machine,
        "size": len(data),
        "sha256": hashlib.sha256(data).hexdigest(),
        "build_id": build_id,
    }


def _run_capture(args: list[str]) -> tuple[int, str]:
    env = dict(os.environ)
    env.setdefault("LC_ALL", "C")
    try:
        completed = subprocess.run(args, capture_output=True, timeout=30, env=env, check=False)
    except (OSError, subprocess.SubprocessError):
        return 127, ""
    return completed.returncode, completed.stdout.decode("utf-8", "replace")


def _normalize_lines(text: str) -> list[str]:
    text = text.replace("\r\n", "\n").replace("\r", "\n")
    return text.splitlines()


def compiler_identity(cxx: str) -> dict:
    command = os.path.basename(cxx)
    if os.sep in cxx or (os.altsep and os.altsep in cxx):
        resolved = os.path.abspath(cxx)
    else:
        resolved = shutil.which(cxx) or cxx
    executable_sha = "missing"
    if resolved and os.path.isfile(resolved):
        try:
            executable_sha = sha256_file(pathlib.Path(os.path.realpath(resolved)))
        except OSError:
            executable_sha = "unreadable"
    version_rc, version_out = _run_capture([cxx, "--version"])
    version_norm = "\n".join(_normalize_lines(version_out)).strip("\n") if version_rc == 0 else "unavailable"
    target_rc, target_out = _run_capture([cxx, "-dumpmachine"])
    target = "unavailable"
    if target_rc == 0:
        lines = _normalize_lines(target_out)
        target = lines[0] if lines else "unavailable"
    macros_rc, macros_out = _run_capture([cxx, "-dM", "-E", "-x", "c++", os.devnull])
    if macros_rc == 0:
        macro_lines = sorted(line for line in _normalize_lines(macros_out) if line)
    else:
        macro_lines = ["unavailable"]
    macros_sha = canonical_digest({
        "schema": "nxrt.compiler-macros/1",
        "platform_namespace": platform_namespace(),
        "lines": macro_lines,
    })
    document = {
        "command": command,
        "executable_sha256": executable_sha,
        "version_sha256": sha256_bytes(version_norm.encode("utf-8")),
        "target_sha256": sha256_bytes(target.encode("utf-8")),
        "isa_abi_macros_sha256": macros_sha,
    }
    document["identity"] = canonical_digest({
        "schema": "nxrt.native-compiler-identity/1",
        "platform_namespace": platform_namespace(),
        **document,
    })
    return document


def runtime_build_dir() -> pathlib.Path | None:
    explicit = os.environ.get("NXRT_GFX_BUILD")
    if explicit:
        return pathlib.Path(explicit)
    cache = os.environ.get("XDG_CACHE_HOME")
    if cache:
        return pathlib.Path(cache) / "xenoblade-launcher" / "runtime-build"
    home = os.environ.get("HOME")
    if home:
        return pathlib.Path(home) / ".cache" / "xenoblade-launcher" / "runtime-build"
    return None


def ngx_sdk_dir() -> pathlib.Path | None:
    explicit = os.environ.get("NXRT_NGX_SDK_DIR")
    if explicit:
        return pathlib.Path(explicit)
    cache = os.environ.get("XDG_CACHE_HOME")
    if cache:
        return pathlib.Path(cache) / "xenoblade-launcher" / "ngx-sdk"
    home = os.environ.get("HOME")
    if home:
        return pathlib.Path(home) / ".cache" / "xenoblade-launcher" / "ngx-sdk"
    return None


def ngx_link_archive(runtime_build: pathlib.Path) -> pathlib.Path | None:
    try:
        ninja = (runtime_build / "build.ninja").read_text(encoding="utf-8", errors="replace")
    except OSError:
        return None
    if "NXRT_HAVE_NGX_LINUX=1" not in ninja:
        return None
    sdk = ngx_sdk_dir()
    if sdk is None:
        return None
    archive = sdk / "lib" / "libnvsdk_ngx.a"
    return archive if archive.is_file() else None


def stub_hash(title: str, runtime_native: pathlib.Path, upstream: pathlib.Path) -> str:
    if title == "xc2ns2":
        return hash_named_files([
            ("xc2/src/xc2_stub.cpp", upstream / "src" / "xc2_stub.cpp"),
            ("xc2/src/xc2_modules.h", upstream / "src" / "xc2_modules.h"),
        ])
    if title == "xc3ns2":
        games = runtime_native / "games" / "xc3ns2"
        return hash_named_files([
            ("xc3/src/xc2_modules.h", upstream / "src" / "xc2_modules.h"),
            ("xc3ns2/xc3ns2_game.h", games / "xc3ns2_game.h"),
            ("xc3ns2/xc3ns2_play_defaults.h", games / "xc3ns2_play_defaults.h"),
        ])
    if title == "xc1de":
        games = runtime_native / "games" / "xc1de"
        target = runtime_native / "targets" / "xc1de" / "native"
        return hash_named_files([
            ("target/xc1_boot.cpp", target / "xc1_boot.cpp"),
            ("games/xc1de/xc1de_data.cpp", games / "xc1de_data.cpp"),
            ("games/xc1de/xc1de_core.cpp", games / "xc1de_core.cpp"),
            ("games/xc1de/xc1de_game.h", games / "xc1de_game.h"),
            ("games/xc1de/xc1de_play_defaults.h", games / "xc1de_play_defaults.h"),
        ])
    if title == "xcxns2":
        games = runtime_native / "games" / "xcxns2"
        target = runtime_native / "targets" / "xcxns2" / "native"
        pairs = collect_tree(games, "games/xcxns2", ("tests",))
        pairs += collect_tree(target, "target", ("__pycache__",))
        if not pairs:
            pairs.append(("missing", games / "missing"))
        return hash_named_files(pairs)
    raise SystemExit("manifest: unknown title %s" % title)


def closure_hash(title: str, runtime_native: pathlib.Path, upstream: pathlib.Path,
                 runtime_build: pathlib.Path | None) -> str:
    cfg = TITLE_CONFIG[title]
    pairs = []
    pairs += collect_tree(runtime_native / "src", "src", ("tests",))
    pairs += collect_tree(runtime_native / "include", "include", ("tests",))
    pairs += collect_tree(runtime_native / "recomp" / "include", "recomp")
    pairs += collect_tree(runtime_native / "games" / cfg["game"], "games/" + cfg["game"], ("tests",))
    target = runtime_native / "targets" / title / "native"
    if cfg["target_files"] is None:
        pairs += collect_tree(target, "target", ("__pycache__",))
    else:
        for name in cfg["target_files"]:
            pairs.append(("target/" + name, target / name))
        pairs += collect_tree(target / "patches", "target/patches")
    pairs += collect_tree(runtime_native / "targets" / "shared", "target/shared")
    for name in cfg["target_sources"]:
        pairs.append(("upstream/src/" + name, upstream / "src" / name))
    if runtime_build is not None:
        for name in RUNTIME_ARCHIVES:
            pairs.append(("runtime/" + name, runtime_build / name))
        ngx = ngx_link_archive(runtime_build)
        if ngx is not None:
            pairs.append(("runtime/ngx/libnvsdk_ngx.a", ngx))
    return hash_named_files(pairs)


def lift_verified(title: str, install: pathlib.Path, exefs: pathlib.Path,
                  strict: bool = False) -> tuple[dict, str]:
    cfg = TITLE_CONFIG[title]
    payload = install / "app"
    if cfg["lift_evidence"] == "manifest":
        manifest = install / "build" / "install-manifest.json"
        previous = None
        if manifest.is_file():
            previous = json.loads(manifest.read_text(encoding="utf-8")).get("lift")
        if not isinstance(previous, dict) or not previous.get("modules"):
            raise SystemExit("%s has no lift entry to reuse" % manifest)
        sites = sites_dir(install, title)
        lift = lift_inputs_hash(payload, exefs, sites, cfg["modules"])
        if lift != previous:
            raise SystemExit(
                "Native link verification failed: the recorded lift in build/install-manifest.json "
                "does not match the current patched ExeFS, sites or lifter. Native link cannot be "
                "verified or reused; run the lift step again.\n"
                "  recorded tool=%s modules=%s\n  current tool=%s modules=%s"
                % (previous.get("tool"), previous.get("modules"), lift["tool"], lift["modules"])
            )
        return lift, "build/install-manifest.json"
    if cfg["lift_evidence"] == "manifest-or-state":
        windows = install / "build" / "install-manifest.json"
        previous = None
        if windows.is_file():
            try:
                previous = json.loads(windows.read_text(encoding="utf-8")).get("lift")
            except ValueError:
                previous = None
        sites = sites_dir(install, title)
        lift = lift_inputs_hash(payload, exefs, sites, cfg["modules"])
        if isinstance(previous, dict) and previous.get("modules"):
            if lift != previous:
                raise SystemExit(
                    "Native link verification failed: the recorded lift in build/install-manifest.json "
                    "does not match the current patched ExeFS, sites or lifter. Native link cannot be "
                    "verified or reused; run the lift step again.\n"
                    "  recorded tool=%s modules=%s\n  current tool=%s modules=%s"
                    % (previous.get("tool"), previous.get("modules"), lift["tool"], lift["modules"])
                )
            return lift, "build/install-manifest.json"
        if strict:
            raise SystemExit("%s has no lift entry, and strict mode was requested" % windows)
        own = install / "build" / "lift-state.json"
        recorded = json.loads(own.read_text(encoding="utf-8")) if own.is_file() else None
        if isinstance(recorded, dict) and recorded.get("modules"):
            recorded = dict(recorded)
            recorded.pop("provenance", None)
            if recorded != lift:
                raise SystemExit(
                    "Native link verification failed: the recorded lift in build/lift-state.json does "
                    "not match the current patched ExeFS, sites or lifter. Native link cannot be "
                    "verified or reused; run the lift step again.\n"
                    "  recorded tool=%s modules=%s\n  current tool=%s modules=%s"
                    % (recorded.get("tool"), recorded.get("modules"), lift["tool"], lift["modules"])
                )
        return lift, "build/lift-state.json (launcher-owned; no upstream lift record present)"
    records_path = install / "work" / "native" / "logs" / "lift-records.json"
    try:
        records = json.loads(records_path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        raise SystemExit("%s is missing or unreadable; the lift driver did not record its inputs" % records_path)
    recorded = records.get("modules") if isinstance(records, dict) else None
    if not isinstance(recorded, dict) or not recorded:
        raise SystemExit("the lift record has no per-module inputs")
    sites = sites_dir(install, title)
    lift = lift_inputs_hash(payload, exefs, sites, cfg["modules"])
    for module in cfg["modules"]:
        found = recorded.get(module)
        found_input = found.get("input") if isinstance(found, dict) else None
        wanted = lift["modules"].get(module)
        if wanted != found_input:
            raise SystemExit(
                "Native lift verification failed for %s: the recorded lift input does not match "
                "the current patched ExeFS or sites. Native link cannot be verified or reused; "
                "run the lift step again. Recorded: %s; current: %s"
                % (module, found_input or "<missing>", wanted or "<missing>")
            )
    return lift, "work/native/logs/lift-records.json (per-module inputs verified)"


def link_hash(title: str, abi: dict, stub: str, closure: str | None, lift: dict,
              compiler: dict, upstream_patches: list | None = None,
              cpu_variant: str | None = None) -> str:
    cpu = normalize_cpu_variant(cpu_variant)
    if title == "xc2ns2":
        payload = {
            "abi": abi,
            "cpu": cpu,
            "stub": stub,
            "lift": lift,
            "upstream_patches": upstream_patches or [],
            "compiler": compiler,
        }
    else:
        payload = {
            "abi": abi,
            "cpu": cpu,
            "stub": stub,
            "closure": closure,
            "lift": lift,
            "compiler": compiler,
        }
    text = json.dumps(payload, sort_keys=True)
    return hashlib.sha256(text.encode("utf-8")).hexdigest()


def build_document(title: str, install: pathlib.Path, exefs: pathlib.Path,
                   runtime_native: pathlib.Path, upstream: pathlib.Path,
                   runtime_build: pathlib.Path | None, compiler_cmd: str,
                   upstream_patch_args: list[str] | None = None, strict: bool = False,
                   cpu_variant: str | None = None) -> tuple[dict, dict | None]:
    if cpu_variant is None:
        cpu_variant = resolve_cpu_variant(None, compiler_cmd)
    else:
        cpu_variant = validate_selected_cpu_variant(cpu_variant, compiler_cmd)
    cfg = TITLE_CONFIG[title]
    if not exefs.is_dir():
        raise SystemExit("lift: the ExeFS input %s is not a directory" % exefs)
    for module in cfg["modules"]:
        if not (exefs / module).is_file():
            raise SystemExit("lift: the ExeFS input is missing %s" % (exefs / module))
    lift, reused_from = lift_verified(title, install, exefs, strict=strict)
    abi = native_abi(runtime_native)
    stub = stub_hash(title, runtime_native, upstream)
    closure = None
    if title != "xc2ns2":
        closure = closure_hash(title, runtime_native, upstream, runtime_build)
    compiler = compiler_identity(compiler_cmd)
    upstream_patches = []
    if title == "xc2ns2":
        for raw in upstream_patch_args or []:
            patch_path = pathlib.Path(raw).resolve()
            if not patch_path.is_file():
                raise SystemExit("upstream patch: missing %s" % patch_path)
            upstream_patches.append(
                {"name": patch_path.name, "sha256": sha256_file(patch_path)}
            )
        upstream_patches.sort(key=lambda item: item["name"])
    link = link_hash(
        title, abi, stub, closure, lift, compiler, upstream_patches,
        cpu_variant=cpu_variant,
    )
    exe = install / cfg["exe"]
    if not exe.is_file():
        raise SystemExit("artifact: %s is missing; run build_native_boot.sh first" % exe)
    artifact = elf_identity(exe, cfg["exe"])
    if title == "xc2ns2":
        document = {
            "version": 1,
            "lift": lift,
            "link": link,
            "abi": abi,
            "cpu": cpu_variant,
            "stub": stub,
            "closure": closure_hash(title, runtime_native, upstream, runtime_build),
            "upstream_patches": upstream_patches,
            "artifact": artifact,
            "lift_reused_from": "build/install-manifest.json",
            "compiler": compiler,
        }
    else:
        document = {
            "version": 1,
            "target": title,
            "lift": lift,
            "link": link,
            "abi": abi,
            "cpu": cpu_variant,
            "stub": stub,
            "closure": closure,
            "artifact": artifact,
            "lift_reused_from": reused_from,
            "compiler": compiler,
        }
    return document, None


def write_manifest_document(install: pathlib.Path, document: dict) -> pathlib.Path:
    out = install / "build" / "native" / "install-manifest.json"
    out.parent.mkdir(parents=True, exist_ok=True)
    encoded = (json.dumps(document, indent=2, sort_keys=True) + "\n").encode("utf-8")
    existing = None
    if out.is_file():
        try:
            existing = out.read_bytes()
        except OSError:
            existing = None
    if existing != encoded:
        tmp = out.with_name(out.name + ".tmp")
        tmp.write_bytes(encoded)
        os.replace(tmp, out)
    print("wrote %s" % out)
    print("  lift %s" % document.get("lift_reused_from", ""))
    print("  ABI  %s (%d headers, version %d)" % (
        document["abi"]["sha256"], document["abi"]["count"], document["abi"]["version"]))
    print("  link %s" % document["link"])
    return out


def write_lift_state(install: pathlib.Path, records: pathlib.Path | None,
                     exefs: pathlib.Path) -> None:
    title = None
    if (install / "app" / "xc3").is_dir() or (install / "app" / "xc3").exists():
        title = "xc3ns2"
    if title is None:
        raise SystemExit("write-lift-state: not an XB3 install")
    payload = install / "app"
    sites = sites_dir(install, title)
    lift = lift_inputs_hash(payload, exefs, sites, TITLE_CONFIG[title]["modules"])
    provenance = {}
    if records is not None and records.is_file():
        try:
            provenance = json.loads(records.read_text(encoding="utf-8"))
        except ValueError:
            provenance = {}
    state = dict(lift)
    state["provenance"] = provenance
    path = install / "build" / "lift-state.json"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes((json.dumps(state, indent=2, sort_keys=True) + "\n").encode("utf-8"))
    print("wrote %s" % path)


def main(argv: list[str] | None = None) -> int:
    args = list(sys.argv[1:] if argv is None else argv)
    if args == ["cpu-fma"]:
        return 0 if host_supports_avx_fma() else 1
    if args and args[0] == "cpu-variant":
        if len(args) > 3:
            print("usage: native_manifest_lib.py cpu-fma | cpu-variant [requested] [compiler]", file=sys.stderr)
            return 2
        requested = args[1] if len(args) > 1 else None
        compiler = args[2] if len(args) > 2 else os.environ.get("CXX")
        print(resolve_cpu_variant(requested, compiler))
        return 0
    print("usage: native_manifest_lib.py cpu-fma | cpu-variant [requested] [compiler]", file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main())
