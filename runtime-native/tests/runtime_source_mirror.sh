#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Hermetic regression for the packaged runtime-native source mirror and its shared preparation lock.
#
# The fixture uses disposable mount directories under the temporary directory and a minimal real
# CMake/Ninja project. It does not read or write the managed runtime tree, a game install or a
# real package mount.
set -euo pipefail

ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." >/dev/null 2>&1 && pwd -P)"
RT="$ROOT/runtime-native"
HELPER="$RT/targets/shared/runtime_source_mirror.py"
PREPARE_LIB="$RT/targets/shared/prepare_runtime_build.sh"
FRESHNESS_LIB="$RT/targets/shared/runtime_freshness.sh"

WORK="$(mktemp -d "${TMPDIR:-/tmp}/nxrt-source-mirror-test.XXXXXX")"
HOME="$WORK/home"
mkdir -p "$HOME"
BG_PIDS=()
HOLDER_PID=""
HOLDER_RELEASE=""

cleanup() {
  local status=$?
  trap - EXIT INT TERM
  if [[ -n "$HOLDER_RELEASE" ]]; then
    : >"$HOLDER_RELEASE" 2>/dev/null || true
  fi
  for pid in "${BG_PIDS[@]:-}"; do
    [[ -n "$pid" ]] || continue
    if kill -0 "$pid" 2>/dev/null; then kill -TERM "$pid" 2>/dev/null || true; fi
  done
  if [[ -n "$HOLDER_PID" ]]; then
    wait "$HOLDER_PID" 2>/dev/null || true
  fi
  for pid in "${BG_PIDS[@]:-}"; do
    [[ -n "$pid" ]] && wait "$pid" 2>/dev/null || true
  done
  if [[ -n "$WORK" && -d "$WORK" ]]; then rm -rf -- "$WORK"; fi
  exit "$status"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

fail() { printf 'FAIL: %s\n' "$1" >&2; exit 1; }
ok() { printf 'ok: %s\n' "$1"; }
mtime_ns() { python3 -c 'import os,sys; print(os.stat(sys.argv[1], follow_symlinks=False).st_mtime_ns)' "$1"; }
inode_of() { python3 -c 'import os,sys; print(os.stat(sys.argv[1], follow_symlinks=False).st_ino)' "$1"; }
mode_of() { python3 -c 'import stat,os,sys; print(oct(stat.S_IMODE(os.stat(sys.argv[1], follow_symlinks=False).st_mode)))' "$1"; }
nlink_of() { python3 -c 'import os,sys; print(os.stat(sys.argv[1], follow_symlinks=False).st_nlink)' "$1"; }

tree_snapshot() {
  python3 - "$1" <<'PY'
import hashlib, os, stat, sys
root = os.path.abspath(sys.argv[1])
records = []
for dirpath, dirnames, filenames in os.walk(root):
    dirnames.sort()
    filenames.sort()
    rel = os.path.relpath(dirpath, root)
    st = os.lstat(dirpath)
    records.append(f"d {rel} {stat.S_IMODE(st.st_mode):o} {st.st_mtime_ns}")
    for name in filenames:
        path = os.path.join(dirpath, name)
        rel_path = os.path.relpath(path, root)
        st = os.lstat(path)
        if stat.S_ISREG(st.st_mode):
            with open(path, "rb") as handle:
                digest = hashlib.sha256(handle.read()).hexdigest()
            records.append(f"f {rel_path} {stat.S_IMODE(st.st_mode):o} {st.st_mtime_ns} {digest}")
        elif stat.S_ISLNK(st.st_mode):
            records.append(f"l {rel_path} {os.readlink(path)}")
        else:
            records.append(f"o {rel_path} {stat.S_IFMT(st.st_mode):o}")
print(hashlib.sha256("\n".join(records).encode()).hexdigest())
PY
}

run_mirror_helper_in() { # <cache> [args...]
  local cache="$1"
  shift
  env HOME="$HOME" XDG_CACHE_HOME="$cache" python3 -B "$HELPER" "$@"
}

run_mirror_helper() { # <source> <managed mirror>
  run_mirror_helper_in "$HELPER_CACHE" --source "$1" --mirror "$2"
}

make_fixture_tree() {
  local rt="$1"
  mkdir -p "$rt/src/gfx" "$rt/include" "$rt/cmake"
  cat >"$rt/CMakeLists.txt" <<'CMAKE'
cmake_minimum_required(VERSION 3.25)
project(nxrt_fixture C CXX)
option(NXRT_BUILD_GFX "graphics runtime fixture" ON)
option(NXRT_BUILD_TESTS "tests fixture" OFF)
option(NXRT_BUILD_GAMES "games fixture" OFF)
option(NXRT_ASTC2BC7 "astc fixture" ON)
option(NXRT_DAV1D "dav1d fixture" ON)
set(NXRT_NGX_SDK_DIR "" CACHE PATH "NGX fixture")
file(GLOB_RECURSE NXRT_FIXTURE_SOURCES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
list(FILTER NXRT_FIXTURE_SOURCES EXCLUDE REGEX "/src/gfx/")
add_library(nxrt STATIC ${NXRT_FIXTURE_SOURCES})
target_include_directories(nxrt PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
file(GLOB_RECURSE NXRT_FIXTURE_GFX_SOURCES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/gfx/*.cpp")
add_library(nxrt_gfx STATIC ${NXRT_FIXTURE_GFX_SOURCES})
target_link_libraries(nxrt_gfx PUBLIC nxrt)
CMAKE
  printf '#pragma once\nint fixture_core_value();\n' >"$rt/include/value.h"
  printf '#include "value.h"\nint fixture_core_value() { return 1; }\n' >"$rt/src/core.cpp"
  printf '#include "value.h"\nint fixture_gfx_value() { return fixture_core_value() + 10; }\n' >"$rt/src/gfx/gfx.cpp"
}

WRAPPER="$WORK/prepare_fixture.sh"
cat >"$WRAPPER" <<'SH'
set -euo pipefail
RT="$1"
# shellcheck source=/dev/null
source "$PREPARE_LIB"
if [[ -z "${FIXTURE_SKIP_FRESHNESS:-}" ]]; then
  # shellcheck source=/dev/null
  source "$FRESHNESS_LIB"
fi
runtime_prereqs() { return 0; }
nxrt_host_env_init() { :; }
nxrt_host_env_fingerprint() { printf 'fixture\n'; }
if [[ -n "${FIXTURE_SKIP_VERIFY:-}" ]]; then
  runtime_verify_outputs() { :; }
else
  runtime_verify_outputs() {
    local build="$1"
    [[ -f "$build/libnxrt.a" && -f "$build/libnxrt_gfx.a" ]] || {
      echo "fixture archives are missing under $build" >&2
      return 2
    }
  }
fi
RUNTIME_BUILD="$(runtime_build_dir)"
INPUT_FP_FILE="$RUNTIME_BUILD/.nxrt-inputs.fingerprint"
prepare_runtime_build
SH

run_fixture_prepare() { # <rt> <cache> <build or - > [VAR=VALUE ...]
  local rt="$1" cache="$2" build="$3"
  shift 3
  local -a args=(-u NXRT_DEPS_DIR -u NXRT_NGX_SDK_DIR -u PKG_CONFIG -u PKG_CONFIG_PATH)
  if [[ "$build" == "-" ]]; then
    args+=(-u NXRT_GFX_BUILD)
  else
    args+=("NXRT_GFX_BUILD=$build")
  fi
  env "${args[@]}" "$@" HOME="$HOME" XDG_CACHE_HOME="$cache" \
    NXRT_EFFECTIVE_BUILD_JOBS=1 TMPDIR="${TMPDIR:-/tmp}" \
    PREPARE_LIB="$PREPARE_LIB" FRESHNESS_LIB="$FRESHNESS_LIB" \
    bash "$WRAPPER" "$rt"
}

check_fresh() { # <rt> <build>
  env "RT=$1" "RUNTIME_BUILD=$2" "INPUT_FP_FILE=$2/.nxrt-inputs.fingerprint" \
    "TMPDIR=${TMPDIR:-/tmp}" bash -c '
      set -euo pipefail
      source "$1"
      runtime_inputs_verdict
      if [[ -n "$RUNTIME_INPUT_STALE" ]]; then
        printf "%s\n" "$RUNTIME_INPUT_STALE" >&2
        exit 1
      fi
      if [[ "$RUNTIME_INPUT_FP" != "$(runtime_inputs_recorded_fingerprint)" ]]; then
        echo "runtime input fingerprint does not match the recorded value" >&2
        exit 1
      fi
    ' _ "$FRESHNESS_LIB"
}

printf '%s\n' '-- helper synchronization and failure handling'
HELPER_CACHE="$WORK/helper/cache"
HSRC="$WORK/helper/source"
HMIR="$HELPER_CACHE/xenoblade-launcher/runtime-native-source"
HOUT="$WORK/helper/outside"
mkdir -p "$HSRC/sub" "$HOUT"
chmod 755 "$HSRC"
printf 'alpha\n' >"$HSRC/a.txt"
chmod 644 "$HSRC/a.txt"
printf 'beta\n' >"$HSRC/sub/b.txt"
chmod 640 "$HSRC/sub/b.txt"
chmod 750 "$HSRC/sub"
printf 'outside\n' >"$HOUT/keep.txt"

if ! run_mirror_helper "$HSRC" "$HMIR" >"$WORK/helper-first.log" 2>&1; then
  fail "first helper run failed: $(cat "$WORK/helper-first.log")"
fi
cmp -s "$HSRC/a.txt" "$HMIR/a.txt" || fail "helper did not copy a.txt"
cmp -s "$HSRC/sub/b.txt" "$HMIR/sub/b.txt" || fail "helper did not copy sub/b.txt"
[[ "$(mode_of "$HMIR/a.txt")" == "0o644" ]] || fail "helper changed a.txt mode"
[[ "$(mode_of "$HMIR/sub/b.txt")" == "0o640" ]] || fail "helper changed sub/b.txt mode"
[[ "$(mode_of "$HMIR/sub")" == "0o750" ]] || fail "helper changed sub mode"

A_MTIME="$(mtime_ns "$HMIR/a.txt")"
B_MTIME="$(mtime_ns "$HMIR/sub/b.txt")"
B_INODE="$(inode_of "$HMIR/sub/b.txt")"
SUB_MTIME="$(mtime_ns "$HMIR/sub")"
ROOT_MTIME="$(mtime_ns "$HMIR")"
A_INODE="$(inode_of "$HMIR/a.txt")"
if ! out="$(run_mirror_helper "$HSRC" "$HMIR")"; then fail "unchanged helper run failed"; fi
[[ -z "$out" ]] || fail "unchanged helper run reported a change: $out"
[[ "$(mtime_ns "$HMIR/a.txt")" == "$A_MTIME" ]] || fail "unchanged a.txt mtime changed"
[[ "$(inode_of "$HMIR/a.txt")" == "$A_INODE" ]] || fail "unchanged a.txt was rewritten"
[[ "$(mtime_ns "$HMIR/sub/b.txt")" == "$B_MTIME" ]] || fail "unchanged b.txt mtime changed"

printf 'changed\n' >"$HSRC/a.txt"
touch -d '2001-01-01 00:00:00' "$HSRC/a.txt"
if ! out="$(run_mirror_helper "$HSRC" "$HMIR")"; then fail "changed older-mtime run failed"; fi
[[ "$out" == *"runtime source mirror"* ]] || fail "changed older-mtime run gave no report"
cmp -s "$HSRC/a.txt" "$HMIR/a.txt" || fail "changed older-mtime content was not synchronized"
A_NEW_MTIME="$(mtime_ns "$HMIR/a.txt")"
(( A_NEW_MTIME > 1700000000000000000 )) || fail "changed mirror file kept an old package mtime"
[[ "$A_NEW_MTIME" != "$A_MTIME" ]] || fail "changed mirror file mtime did not move"
[[ "$(mtime_ns "$HMIR/sub/b.txt")" == "$B_MTIME" ]] || fail "unchanged file lost its mtime"
[[ "$(inode_of "$HMIR/sub/b.txt")" == "$B_INODE" ]] || fail "unchanged file lost its inode on partial sync"
[[ "$(mtime_ns "$HMIR/sub")" == "$SUB_MTIME" ]] || fail "unchanged directory mtime changed"
[[ "$(mtime_ns "$HMIR")" == "$ROOT_MTIME" ]] || fail "unchanged mirror root mtime changed"

OLD_SOURCE_SECONDS="$(stat -c %Y "$HSRC/a.txt")"
sleep 0.02
printf 'changed again\n' >"$HSRC/a.txt"
touch -d "@$OLD_SOURCE_SECONDS" "$HSRC/a.txt"
if ! run_mirror_helper "$HSRC" "$HMIR" >/dev/null; then fail "changed same-mtime run failed"; fi
cmp -s "$HSRC/a.txt" "$HMIR/a.txt" || fail "changed same-mtime content was not synchronized"
A_NEW_MTIME2="$(mtime_ns "$HMIR/a.txt")"
(( A_NEW_MTIME2 > 1700000000000000000 )) || fail "same-mtime change kept an old package mtime"
[[ "$A_NEW_MTIME2" != "$A_NEW_MTIME" ]] || fail "same-mtime change did not refresh the mirror mtime"
[[ "$(mtime_ns "$HMIR/sub/b.txt")" == "$B_MTIME" ]] || fail "same-mtime change disturbed an unchanged file"

mkdir -p "$HSRC/newdir" "$HSRC/empty"
printf 'gamma\n' >"$HSRC/newdir/c.txt"
chmod 755 "$HSRC/newdir"
if ! run_mirror_helper "$HSRC" "$HMIR" >/dev/null; then fail "added-file run failed"; fi
[[ -f "$HMIR/newdir/c.txt" && -d "$HMIR/empty" ]] || fail "added file or directory is missing"
C_MTIME="$(mtime_ns "$HMIR/newdir/c.txt")"

mv "$HSRC/sub/b.txt" "$HSRC/sub/renamed.txt"
chmod 755 "$HSRC/sub/renamed.txt"
if ! run_mirror_helper "$HSRC" "$HMIR" >/dev/null; then fail "rename run failed"; fi
[[ ! -e "$HMIR/sub/b.txt" && -f "$HMIR/sub/renamed.txt" ]] || fail "rename was not synchronized"
[[ "$(mode_of "$HMIR/sub/renamed.txt")" == "0o755" ]] || fail "renamed file mode was not synchronized"
[[ "$(mtime_ns "$HMIR/newdir/c.txt")" == "$C_MTIME" ]] || fail "rename changed an unrelated file mtime"

rm "$HSRC/newdir/c.txt"
rmdir "$HSRC/newdir" "$HSRC/empty"
if ! run_mirror_helper "$HSRC" "$HMIR" >/dev/null; then fail "removal run failed"; fi
[[ ! -e "$HMIR/newdir" && ! -e "$HMIR/empty" ]] || fail "removed file or directory remains"
[[ -f "$HMIR/sub/renamed.txt" ]] || fail "unrelated file disappeared on removal"

MIRROR_SNAPSHOT="$(tree_snapshot "$HMIR")"
ln -s "$HOUT/keep.txt" "$HSRC/bad-link"
if run_mirror_helper "$HSRC" "$HMIR" >"$WORK/helper-link.log" 2>&1; then
  fail "source symbolic link was accepted"
else
  rc=$?
fi
[[ "$rc" == 2 ]] || fail "source symbolic link exited with $rc"
grep -Fq "source contains a symbolic link" "$WORK/helper-link.log" || fail "source symbolic link error is unclear"
[[ "$(tree_snapshot "$HMIR")" == "$MIRROR_SNAPSHOT" ]] || fail "source symbolic link changed the mirror"
[[ "$(cat "$HOUT/keep.txt")" == "outside" ]] || fail "source symbolic link touched the outside file"
rm "$HSRC/bad-link"

ln -s "$HSRC" "$WORK/helper/source-link"
if run_mirror_helper "$WORK/helper/source-link" "$HMIR" >"$WORK/helper-root-link.log" 2>&1; then
  fail "source root symbolic link was accepted"
else
  rc=$?
fi
[[ "$rc" == 2 ]] || fail "source root symbolic link exited with $rc"
grep -Fq "symbolic link" "$WORK/helper-root-link.log" || fail "source root symbolic link error is unclear"
[[ "$(tree_snapshot "$HMIR")" == "$MIRROR_SNAPSHOT" ]] || fail "source root symbolic link changed the mirror"
rm "$WORK/helper/source-link"

mkfifo "$HSRC/pipe"
if run_mirror_helper "$HSRC" "$HMIR" >"$WORK/helper-fifo.log" 2>&1; then
  fail "source FIFO was accepted"
else
  rc=$?
fi
[[ "$rc" == 2 ]] || fail "source FIFO exited with $rc"
grep -Fq "non-regular" "$WORK/helper-fifo.log" || fail "source FIFO error is unclear"
[[ "$(tree_snapshot "$HMIR")" == "$MIRROR_SNAPSHOT" ]] || fail "source FIFO changed the mirror"
rm "$HSRC/pipe"

printf 'extra\n' >"$HMIR/extra.txt"
if ! run_mirror_helper "$HSRC" "$HMIR" >/dev/null; then fail "extra mirror file repair failed"; fi
[[ ! -e "$HMIR/extra.txt" ]] || fail "extra mirror file remains"

RENAMED_MTIME="$(mtime_ns "$HMIR/sub/renamed.txt")"
printf 'corrupt\n' >"$HMIR/a.txt"
if ! run_mirror_helper "$HSRC" "$HMIR" >/dev/null; then fail "corrupt mirror file repair failed"; fi
cmp -s "$HSRC/a.txt" "$HMIR/a.txt" || fail "corrupt mirror file was not repaired"
[[ "$(mtime_ns "$HMIR/sub/renamed.txt")" == "$RENAMED_MTIME" ]] || fail "repair changed an unchanged file mtime"

rm -rf "$HMIR/sub"
ln -s "$HOUT" "$HMIR/sub"
if ! run_mirror_helper "$HSRC" "$HMIR" >/dev/null; then fail "mirror directory symlink repair failed"; fi
[[ ! -L "$HMIR/sub" && -d "$HMIR/sub" ]] || fail "mirror directory symlink was not replaced"
cmp -s "$HSRC/sub/renamed.txt" "$HMIR/sub/renamed.txt" || fail "mirror directory symlink target was not resynchronized"
[[ "$(cat "$HOUT/keep.txt")" == "outside" ]] || fail "mirror directory symlink touched the outside directory"

printf 'outside sentinel\n' >"$HOUT/file-sentinel.txt"
rm "$HMIR/a.txt"
ln -s "$HOUT/file-sentinel.txt" "$HMIR/a.txt"
if ! run_mirror_helper "$HSRC" "$HMIR" >/dev/null; then fail "mirror file symlink repair failed"; fi
[[ ! -L "$HMIR/a.txt" && -f "$HMIR/a.txt" ]] || fail "mirror file symlink was not replaced"
cmp -s "$HSRC/a.txt" "$HMIR/a.txt" || fail "mirror file symlink target content differs"
[[ "$(cat "$HOUT/file-sentinel.txt")" == "outside sentinel" ]] || fail "mirror file symlink touched outside content"

cp "$HSRC/a.txt" "$HOUT/hard-source.txt"
rm "$HMIR/a.txt"
ln "$HOUT/hard-source.txt" "$HMIR/a.txt"
if ! run_mirror_helper "$HSRC" "$HMIR" >/dev/null; then fail "mirror hardlink repair failed"; fi
[[ ! "$HMIR/a.txt" -ef "$HOUT/hard-source.txt" ]] || fail "mirror file remains hard-linked to an external file"
[[ "$(nlink_of "$HMIR/a.txt")" == 1 ]] || fail "repaired mirror file has extra hard links"
printf 'hardlink update\n' >"$HSRC/a.txt"
if ! run_mirror_helper "$HSRC" "$HMIR" >/dev/null; then fail "update after hardlink repair failed"; fi
cmp -s "$HSRC/a.txt" "$HMIR/a.txt" || fail "hardlink update did not reach the mirror"
[[ "$(cat "$HOUT/hard-source.txt")" == "$(printf 'changed again\n')" ]] ||
  fail "mirror update modified the external hardlink target"

chmod 000 "$HMIR"
if ! run_mirror_helper "$HSRC" "$HMIR" >/dev/null; then fail "unreadable mirror repair failed"; fi
[[ "$(mode_of "$HMIR")" == "0o755" ]] || fail "mirror root mode was not restored"
cmp -s "$HSRC/a.txt" "$HMIR/a.txt" || fail "unreadable mirror was not resynchronized"

cp -a "$HMIR" "$HMIR.nxrt-old"
printf 'junk\n' >"$HMIR.nxrt-old/junk"
if ! run_mirror_helper "$HSRC" "$HMIR" >/dev/null; then fail "old-mirror cleanup failed"; fi
[[ ! -e "$HMIR.nxrt-old" ]] || fail "old mirror directory remains"
cmp -s "$HSRC/a.txt" "$HMIR/a.txt" || fail "mirror changed while removing old directory"

RECOVER_SNAPSHOT="$(tree_snapshot "$HMIR")"
mv "$HMIR" "$HMIR.nxrt-old"
mkdir -p "$HMIR.nxrt-staging"
printf 'partial\n' >"$HMIR.nxrt-staging/junk"
if ! run_mirror_helper "$HSRC" "$HMIR" >/dev/null; then fail "interrupted swap recovery failed"; fi
[[ ! -e "$HMIR.nxrt-old" && ! -e "$HMIR.nxrt-staging" ]] || fail "interrupted swap left staging or old directory"
[[ "$(tree_snapshot "$HMIR")" == "$RECOVER_SNAPSHOT" ]] || fail "interrupted swap did not restore the mirror"

OVERLAP_SNAPSHOT="$(tree_snapshot "$HMIR")"
if run_mirror_helper "$HMIR" "$HMIR" >"$WORK/helper-overlap.log" 2>&1; then
  fail "overlapping source and mirror were accepted"
else
  rc=$?
fi
[[ "$rc" == 2 ]] || fail "overlapping source and mirror exited with $rc"
grep -Fq "overlap" "$WORK/helper-overlap.log" || fail "overlap error is unclear"
[[ "$(tree_snapshot "$HMIR")" == "$OVERLAP_SNAPSHOT" ]] || fail "overlap guard changed the mirror"

MISDIR_ROOT="$WORK/helper/misdirected"
MISDIR="$MISDIR_ROOT/usr/share/xenoblade-launcher/runtime-native"
mkdir -p "$MISDIR/sub" "$MISDIR.nxrt-old/deep" "$MISDIR.nxrt-staging"
printf 'misdirected mirror sentinel\n' >"$MISDIR/sentinel.txt"
printf 'misdirected old sentinel\n' >"$MISDIR.nxrt-old/deep/sentinel.txt"
printf 'misdirected staging sentinel\n' >"$MISDIR.nxrt-staging/sentinel.txt"
MISDIR_SNAPSHOT="$(tree_snapshot "$MISDIR_ROOT")"
if run_mirror_helper "$HSRC" "$MISDIR" >"$WORK/helper-misdirected.log" 2>&1; then
  fail "a misdirected mirror destination was accepted"
else
  rc=$?
fi
[[ "$rc" == 2 ]] || fail "misdirected mirror exited with $rc"
grep -Fq "not the managed source mirror" "$WORK/helper-misdirected.log" ||
  fail "misdirected mirror error is unclear"
[[ "$(tree_snapshot "$MISDIR_ROOT")" == "$MISDIR_SNAPSHOT" ]] ||
  fail "misdirected mirror destination or its interrupted siblings changed"

TARGET_LINK_CACHE="$WORK/helper/target-link-cache"
TARGET_LINK_MIRROR="$TARGET_LINK_CACHE/xenoblade-launcher/runtime-native-source"
TARGET_LINK_OUTSIDE="$HOUT/target-link-outside"
mkdir -p "$TARGET_LINK_CACHE/xenoblade-launcher" "$TARGET_LINK_OUTSIDE"
printf 'target link sentinel\n' >"$TARGET_LINK_OUTSIDE/sentinel.txt"
ln -s "$TARGET_LINK_OUTSIDE" "$TARGET_LINK_MIRROR"
TARGET_LINK_SNAPSHOT="$(tree_snapshot "$TARGET_LINK_OUTSIDE")"
if run_mirror_helper_in "$TARGET_LINK_CACHE" --source "$HSRC" --mirror "$TARGET_LINK_MIRROR" \
    >"$WORK/helper-target-link.log" 2>&1; then
  fail "a symbolic link mirror destination was accepted"
else
  rc=$?
fi
[[ "$rc" == 2 ]] || fail "symbolic link mirror destination exited with $rc"
grep -Fq "symbolic link" "$WORK/helper-target-link.log" ||
  fail "symbolic link mirror destination error is unclear"
[[ -L "$TARGET_LINK_MIRROR" ]] || fail "symbolic link mirror destination was removed"
[[ "$(tree_snapshot "$TARGET_LINK_OUTSIDE")" == "$TARGET_LINK_SNAPSHOT" ]] ||
  fail "symbolic link mirror destination touched the outside tree"

PARENT_REDIRECT_CACHE="$WORK/helper/redirect-cache"
PARENT_REDIRECT_TARGET="$WORK/helper/redirect-target"
PARENT_REDIRECT_MIRROR="$PARENT_REDIRECT_CACHE/xenoblade-launcher/runtime-native-source"
mkdir -p "$PARENT_REDIRECT_CACHE" "$PARENT_REDIRECT_TARGET/runtime-native-source"
printf 'parent redirect sentinel\n' >"$PARENT_REDIRECT_TARGET/runtime-native-source/sentinel.txt"
ln -s "$PARENT_REDIRECT_TARGET" "$PARENT_REDIRECT_CACHE/xenoblade-launcher"
PARENT_REDIRECT_SNAPSHOT="$(tree_snapshot "$PARENT_REDIRECT_TARGET")"
if run_mirror_helper_in "$PARENT_REDIRECT_CACHE" --source "$HSRC" \
    --mirror "$PARENT_REDIRECT_MIRROR" >"$WORK/helper-parent-redirect.log" 2>&1; then
  fail "a redirected managed mirror parent was accepted"
else
  rc=$?
fi
[[ "$rc" == 2 ]] || fail "redirected managed parent exited with $rc"
grep -Fq "managed mirror parent is a symbolic link" "$WORK/helper-parent-redirect.log" ||
  fail "redirected managed parent error is unclear"
[[ "$(tree_snapshot "$PARENT_REDIRECT_TARGET")" == "$PARENT_REDIRECT_SNAPSHOT" ]] ||
  fail "redirected managed parent touched the outside tree"

SIBLING_OUTSIDE="$HOUT/sibling-outside"
mkdir -p "$SIBLING_OUTSIDE"
printf 'sibling sentinel\n' >"$SIBLING_OUTSIDE/sentinel.txt"
SIBLING_OUTSIDE_SNAPSHOT="$(tree_snapshot "$SIBLING_OUTSIDE")"
for suffix in .nxrt-old .nxrt-staging; do
  rm -rf "$HMIR$suffix"
  ln -s "$SIBLING_OUTSIDE" "$HMIR$suffix"
  if run_mirror_helper "$HSRC" "$HMIR" >"$WORK/helper-sibling-link.log" 2>&1; then
    fail "symbolic link interrupted sibling $suffix was accepted"
  else
    rc=$?
  fi
  [[ "$rc" == 2 ]] || fail "symbolic link interrupted sibling $suffix exited with $rc"
  grep -Fq "symbolic link" "$WORK/helper-sibling-link.log" ||
    fail "symbolic link interrupted sibling $suffix error is unclear"
  [[ -L "$HMIR$suffix" ]] || fail "symbolic link interrupted sibling $suffix was removed"
  [[ "$(tree_snapshot "$SIBLING_OUTSIDE")" == "$SIBLING_OUTSIDE_SNAPSHOT" ]] ||
    fail "symbolic link interrupted sibling $suffix touched the outside tree"
  rm "$HMIR$suffix"
done

python3 -B - "$HELPER" "$HELPER_CACHE" "$HSRC" "$HMIR" "$HOUT/sentinel-keep.txt" <<'PY'
import importlib.util
import os
import shutil
import sys
from pathlib import Path

helper, cache, source, mirror, keep = sys.argv[1:6]
os.environ["XDG_CACHE_HOME"] = cache
spec = importlib.util.spec_from_file_location("runtime_source_mirror", helper)
module = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = module
spec.loader.exec_module(module)
real_mount_points = module.mount_points

keep_path = Path(keep)
keep_path.write_text("sentinel\n", encoding="utf-8")
try:
    module.remove_path(str(keep_path))
except module.MirrorError as exc:
    assert "unmanaged path" in str(exc), exc
else:
    raise SystemExit("unmanaged path removal was accepted")
assert keep_path.read_text(encoding="utf-8") == "sentinel\n"

for root in (Path(mirror), Path(mirror + ".nxrt-old"), Path(mirror + ".nxrt-staging")):
    if root != Path(mirror):
        shutil.rmtree(root, ignore_errors=True)
        locked = root / "locked"
        mounted = locked / "mount"
        mounted.mkdir(parents=True)
        sentinel = mounted / "sentinel.txt"
        sentinel.write_text("mount sentinel\n", encoding="utf-8")
        locked.chmod(0)
        module.mount_points = lambda path=os.path.normpath(str(mounted)): {path}
        try:
            module.write_mirror(source, mirror)
        except module.MirrorError as exc:
            assert "mount point" in str(exc), exc
        else:
            raise SystemExit(f"nested mount under {root} was accepted")
        locked.chmod(0o700)
        assert sentinel.read_text(encoding="utf-8") == "mount sentinel\n"
        shutil.rmtree(root)
    else:
        mounted = root / "mount"
        mounted.mkdir()
        sentinel = mounted / "sentinel.txt"
        sentinel.write_text("mount sentinel\n", encoding="utf-8")
        module.mount_points = lambda path=os.path.normpath(str(mounted)): {path}
        try:
            module.write_mirror(source, mirror)
        except module.MirrorError as exc:
            assert "mount point" in str(exc), exc
        else:
            raise SystemExit("nested mount under the mirror was accepted")
        assert sentinel.read_text(encoding="utf-8") == "mount sentinel\n"
        shutil.rmtree(mounted)
module.mount_points = lambda path=os.path.normpath(mirror): {path}
try:
    module.write_mirror(source, mirror)
except module.MirrorError as exc:
    assert "mount point" in str(exc), exc
else:
    raise SystemExit("a mirror destination that is a mount point was accepted")
module.mount_points = real_mount_points
assert module.mount_points()

old_root = Path(mirror + ".nxrt-old")
shutil.rmtree(old_root, ignore_errors=True)
old_root.mkdir(parents=True)
missing_sentinel = old_root / "sentinel.txt"
missing_sentinel.write_text("missing mountinfo sentinel\n", encoding="utf-8")
real_mountinfo = module.MOUNTINFO_PATH
module.MOUNTINFO_PATH = str(Path(cache).parent / "missing-mountinfo")
try:
    module.remove_path(str(old_root))
except module.MirrorError as exc:
    assert "usable mount info" in str(exc), exc
else:
    raise SystemExit("cleanup proceeded without usable mount info")
assert missing_sentinel.read_text(encoding="utf-8") == "missing mountinfo sentinel\n"
module.MOUNTINFO_PATH = real_mountinfo
shutil.rmtree(old_root)
print("ok: unmanaged removal, destination mount, nested mount and missing mount info guards")
PY
ok "helper synchronization, destination guards, tamper repair, source rejection and interrupted recovery"

printf '%s\n' '-- prepare with two mount paths and a minimal CMake project'
MOUNT_A="$WORK/mount-a/usr/share/xenoblade-launcher/runtime-native"
MOUNT_B="$WORK/mount-b/usr/share/xenoblade-launcher/runtime-native"
make_fixture_tree "$MOUNT_A"
mkdir -p "$MOUNT_B"
cp -a "$MOUNT_A/." "$MOUNT_B/"
MAIN_CACHE="$WORK/main-cache"
MAIN_BUILD="$MAIN_CACHE/xenoblade-launcher/runtime-build"
MAIN_MIRROR="$MAIN_CACHE/xenoblade-launcher/runtime-native-source"

if ! run_fixture_prepare "$MOUNT_A" "$MAIN_CACHE" "$MAIN_BUILD" >"$WORK/prep-a.log" 2>&1; then
  fail "initial fixture preparation failed: $(cat "$WORK/prep-a.log")"
fi
[[ -d "$MAIN_MIRROR" ]] || fail "packaged preparation did not create the source mirror"
grep -Fq "CMAKE_HOME_DIRECTORY:INTERNAL=$MAIN_MIRROR" "$MAIN_BUILD/CMakeCache.txt" ||
  fail "CMake configured from an unstable source path"
[[ -f "$MAIN_BUILD/libnxrt.a" && -f "$MAIN_BUILD/libnxrt_gfx.a" ]] || fail "fixture archives missing"
grep -Fq -- "-- runtime: configure $MAIN_BUILD" "$WORK/prep-a.log" || fail "initial configure was not reported"
check_fresh "$MOUNT_A" "$MAIN_BUILD" || fail "initial runtime freshness failed"

CACHE_MTIME="$(mtime_ns "$MAIN_BUILD/CMakeCache.txt")"
NINJA_MTIME="$(mtime_ns "$MAIN_BUILD/build.ninja")"
ARCHIVE_MTIME="$(mtime_ns "$MAIN_BUILD/libnxrt.a")"
GFX_ARCHIVE_MTIME="$(mtime_ns "$MAIN_BUILD/libnxrt_gfx.a")"
VALUE_MTIME="$(mtime_ns "$MAIN_MIRROR/include/value.h")"
VALUE_INODE="$(inode_of "$MAIN_MIRROR/include/value.h")"
GFX_SOURCE_MTIME="$(mtime_ns "$MAIN_MIRROR/src/gfx/gfx.cpp")"
CORE_SOURCE_MTIME="$(mtime_ns "$MAIN_MIRROR/src/core.cpp")"
SRC_DIR_MTIME="$(mtime_ns "$MAIN_MIRROR/src")"

if ! run_fixture_prepare "$MOUNT_B" "$MAIN_CACHE" "$MAIN_BUILD" >"$WORK/prep-b.log" 2>&1; then
  fail "second mount preparation failed: $(cat "$WORK/prep-b.log")"
fi
if grep -Eq -- '-- runtime: configure|replacing the managed build tree|Building CXX object|Linking CXX|Configuring done' "$WORK/prep-b.log"; then
  fail "identical package contents under a new mount triggered reconfigure or rebuild: $(cat "$WORK/prep-b.log")"
fi
[[ "$(mtime_ns "$MAIN_BUILD/CMakeCache.txt")" == "$CACHE_MTIME" ]] || fail "second mount reconfigured the cache"
[[ "$(mtime_ns "$MAIN_BUILD/build.ninja")" == "$NINJA_MTIME" ]] || fail "second mount regenerated build.ninja"
[[ "$(mtime_ns "$MAIN_BUILD/libnxrt.a")" == "$ARCHIVE_MTIME" ]] || fail "second mount changed libnxrt.a"
[[ "$(mtime_ns "$MAIN_BUILD/libnxrt_gfx.a")" == "$GFX_ARCHIVE_MTIME" ]] || fail "second mount changed libnxrt_gfx.a"
[[ "$(mtime_ns "$MAIN_MIRROR/include/value.h")" == "$VALUE_MTIME" ]] || fail "second mount rewrote an unchanged file"
[[ "$(mtime_ns "$MAIN_MIRROR/src/core.cpp")" == "$CORE_SOURCE_MTIME" ]] || fail "second mount rewrote core.cpp"
check_fresh "$MOUNT_B" "$MAIN_BUILD" || fail "second mount freshness failed"
ok "identical contents under two mount roots reuse the build without reconfiguration or rebuild"

mv "$MAIN_MIRROR" "$MAIN_MIRROR.nxrt-old"
mkdir -p "$MAIN_MIRROR.nxrt-staging"
printf 'partial\n' >"$MAIN_MIRROR.nxrt-staging/junk"
if ! run_fixture_prepare "$MOUNT_B" "$MAIN_CACHE" "$MAIN_BUILD" >"$WORK/prep-recover.log" 2>&1; then
  fail "interrupted swap preparation failed: $(cat "$WORK/prep-recover.log")"
fi
[[ ! -e "$MAIN_MIRROR.nxrt-old" && ! -e "$MAIN_MIRROR.nxrt-staging" ]] ||
  fail "prepare left staging or old mirror paths behind"
[[ "$(mtime_ns "$MAIN_BUILD/libnxrt.a")" == "$ARCHIVE_MTIME" ]] ||
  fail "interrupted swap recovery triggered a rebuild"
[[ "$(mtime_ns "$MAIN_MIRROR/include/value.h")" == "$VALUE_MTIME" ]] ||
  fail "interrupted swap recovery changed an unchanged mtime"
cp -a "$MAIN_MIRROR" "$MAIN_MIRROR.nxrt-old"
printf 'junk\n' >"$MAIN_MIRROR.nxrt-old/junk"
if ! run_fixture_prepare "$MOUNT_B" "$MAIN_CACHE" "$MAIN_BUILD" >/dev/null 2>&1; then
  fail "old mirror cleanup preparation failed"
fi
[[ ! -e "$MAIN_MIRROR.nxrt-old" ]] || fail "prepare left an old mirror directory behind"
ok "prepare recovers interrupted mirror swaps without rebuilding"

printf '#include "value.h"\nint fixture_core_value() { return 2; }\n' >"$MOUNT_B/src/core.cpp"
touch -d '2001-01-01 00:00:00' "$MOUNT_B/src/core.cpp"
sleep 0.02
if ! run_fixture_prepare "$MOUNT_B" "$MAIN_CACHE" "$MAIN_BUILD" >"$WORK/prep-older.log" 2>&1; then
  fail "older-mtime change preparation failed: $(cat "$WORK/prep-older.log")"
fi
grep -Fq "Building CXX object CMakeFiles/nxrt.dir/src/core.cpp.o" "$WORK/prep-older.log" ||
  fail "older-mtime content change did not rebuild core.cpp"
cmp -s "$MOUNT_B/src/core.cpp" "$MAIN_MIRROR/src/core.cpp" || fail "older-mtime content change did not reach the mirror"
MIRROR_CORE_MTIME="$(mtime_ns "$MAIN_MIRROR/src/core.cpp")"
(( MIRROR_CORE_MTIME > 1700000000000000000 )) || fail "mirror file kept the older package mtime"
[[ "$(mtime_ns "$MAIN_BUILD/libnxrt.a")" != "$ARCHIVE_MTIME" ]] || fail "older-mtime change did not rebuild the archive"
[[ "$(mtime_ns "$MAIN_BUILD/CMakeCache.txt")" == "$CACHE_MTIME" ]] || fail "content-only change reconfigured CMake"
[[ "$(mtime_ns "$MAIN_MIRROR/include/value.h")" == "$VALUE_MTIME" ]] || fail "content-only change rewrote an unchanged header"
[[ "$(inode_of "$MAIN_MIRROR/include/value.h")" == "$VALUE_INODE" ]] ||
  fail "content-only change replaced an unchanged header inode"
[[ "$(mtime_ns "$MAIN_MIRROR/src/gfx/gfx.cpp")" == "$GFX_SOURCE_MTIME" ]] || fail "content-only change rewrote an unchanged source"
[[ "$(mtime_ns "$MAIN_MIRROR/src")" == "$SRC_DIR_MTIME" ]] || fail "content-only change changed the source directory mtime"
check_fresh "$MOUNT_B" "$MAIN_BUILD" || fail "older-mtime freshness failed"

OLD_SOURCE_SECONDS="$(stat -c %Y "$MOUNT_B/src/core.cpp")"
sleep 0.02
printf '#include "value.h"\nint fixture_core_value() { return 3; }\n' >"$MOUNT_B/src/core.cpp"
touch -d "@$OLD_SOURCE_SECONDS" "$MOUNT_B/src/core.cpp"
ARCHIVE_MTIME2="$(mtime_ns "$MAIN_BUILD/libnxrt.a")"
if ! run_fixture_prepare "$MOUNT_B" "$MAIN_CACHE" "$MAIN_BUILD" >"$WORK/prep-same.log" 2>&1; then
  fail "same-mtime change preparation failed: $(cat "$WORK/prep-same.log")"
fi
grep -Fq "Building CXX object CMakeFiles/nxrt.dir/src/core.cpp.o" "$WORK/prep-same.log" ||
  fail "same-mtime content change did not rebuild core.cpp"
cmp -s "$MOUNT_B/src/core.cpp" "$MAIN_MIRROR/src/core.cpp" || fail "same-mtime content change did not reach the mirror"
MIRROR_CORE_MTIME2="$(mtime_ns "$MAIN_MIRROR/src/core.cpp")"
(( MIRROR_CORE_MTIME2 > 1700000000000000000 )) || fail "same-mtime change kept the package mtime"
[[ "$MIRROR_CORE_MTIME2" != "$MIRROR_CORE_MTIME" ]] || fail "same-mtime change did not refresh the mirror mtime"
[[ "$(mtime_ns "$MAIN_BUILD/libnxrt.a")" != "$ARCHIVE_MTIME2" ]] || fail "same-mtime change did not rebuild the archive"
check_fresh "$MOUNT_B" "$MAIN_BUILD" || fail "same-mtime freshness failed"
ok "changed inputs rebuild even with older or identical package mtimes"

OUTSIDE_SENTINEL="$WORK/outside-tamper.txt"
printf 'outside tamper sentinel\n' >"$OUTSIDE_SENTINEL"
printf 'tampered\n' >"$MAIN_MIRROR/src/core.cpp"
printf 'int fixture_ghost() { return 99; }\n' >"$MAIN_MIRROR/src/ghost.cpp"
ln -s "$OUTSIDE_SENTINEL" "$MAIN_MIRROR/evil-link"
if ! run_fixture_prepare "$MOUNT_B" "$MAIN_CACHE" "$MAIN_BUILD" >"$WORK/prep-tamper.log" 2>&1; then
  fail "mirror tamper repair preparation failed: $(cat "$WORK/prep-tamper.log")"
fi
cmp -s "$MOUNT_B/src/core.cpp" "$MAIN_MIRROR/src/core.cpp" || fail "mirror content tamper was not repaired"
[[ ! -e "$MAIN_MIRROR/src/ghost.cpp" && ! -L "$MAIN_MIRROR/evil-link" ]] ||
  fail "mirror extra file or symlink remains"
[[ "$(cat "$OUTSIDE_SENTINEL")" == "outside tamper sentinel" ]] || fail "mirror tamper touched an outside file"
[[ "$(mtime_ns "$MAIN_MIRROR/include/value.h")" == "$VALUE_MTIME" ]] || fail "tamper repair changed an unchanged header mtime"
check_fresh "$MOUNT_B" "$MAIN_BUILD" || fail "tamper repair freshness failed"
ok "tampered mirror trees are repaired without writing outside the mirror"

printf 'int fixture_extra_value() { return 7; }\n' >"$MOUNT_B/src/extra.cpp"
if ! run_fixture_prepare "$MOUNT_B" "$MAIN_CACHE" "$MAIN_BUILD" >"$WORK/prep-add.log" 2>&1; then
  fail "added-source preparation failed: $(cat "$WORK/prep-add.log")"
fi
[[ -f "$MAIN_MIRROR/src/extra.cpp" ]] || fail "added source file did not reach the mirror"
[[ -f "$MAIN_BUILD/CMakeFiles/nxrt.dir/src/extra.cpp.o" ]] || fail "added source file was not compiled"
check_fresh "$MOUNT_B" "$MAIN_BUILD" || fail "added-source freshness failed"

mv "$MOUNT_B/src/extra.cpp" "$MOUNT_B/src/named.cpp"
chmod 755 "$MOUNT_B/src/named.cpp"
if ! run_fixture_prepare "$MOUNT_B" "$MAIN_CACHE" "$MAIN_BUILD" >"$WORK/prep-rename.log" 2>&1; then
  fail "renamed-source preparation failed: $(cat "$WORK/prep-rename.log")"
fi
[[ ! -e "$MAIN_MIRROR/src/extra.cpp" && -f "$MAIN_MIRROR/src/named.cpp" ]] ||
  fail "renamed source file was not synchronized"
[[ "$(mode_of "$MAIN_MIRROR/src/named.cpp")" == "0o755" ]] || fail "renamed source mode was not synchronized"
[[ -f "$MAIN_BUILD/CMakeFiles/nxrt.dir/src/named.cpp.o" ]] || fail "renamed source file was not compiled"
check_fresh "$MOUNT_B" "$MAIN_BUILD" || fail "renamed-source freshness failed"

rm "$MOUNT_B/src/named.cpp"
if ! run_fixture_prepare "$MOUNT_B" "$MAIN_CACHE" "$MAIN_BUILD" >"$WORK/prep-remove.log" 2>&1; then
  fail "removed-source preparation failed: $(cat "$WORK/prep-remove.log")"
fi
[[ ! -e "$MAIN_MIRROR/src/named.cpp" ]] || fail "removed source file remains in the mirror"
check_fresh "$MOUNT_B" "$MAIN_BUILD" || fail "removed-source freshness failed"

chmod 755 "$MOUNT_B/src/gfx/gfx.cpp"
if ! run_fixture_prepare "$MOUNT_B" "$MAIN_CACHE" "$MAIN_BUILD" >"$WORK/prep-mode.log" 2>&1; then
  fail "changed-mode preparation failed: $(cat "$WORK/prep-mode.log")"
fi
[[ "$(mode_of "$MAIN_MIRROR/src/gfx/gfx.cpp")" == "0o755" ]] || fail "changed source mode was not synchronized"
grep -Fq "Building CXX object CMakeFiles/nxrt_gfx.dir/src/gfx/gfx.cpp.o" "$WORK/prep-mode.log" ||
  fail "changed source mode did not rebuild gfx.cpp"
check_fresh "$MOUNT_B" "$MAIN_BUILD" || fail "changed-mode freshness failed"
[[ "$(mtime_ns "$MAIN_MIRROR/include/value.h")" == "$VALUE_MTIME" ]] ||
  fail "unchanged header mtime was not retained across all syncs"
ok "added, renamed, removed and mode-changed sources update the mirror and Ninja graph"

LINK_LOCK="$MAIN_BUILD/.nxrt-link.lock"
PREP_LOCK="$MAIN_BUILD/.nxrt-prepare.lock"
[[ -f "$LINK_LOCK" && -f "$PREP_LOCK" ]] || fail "prepare lock files are missing"
LINK_INODE="$(inode_of "$LINK_LOCK")"
PREP_INODE="$(inode_of "$PREP_LOCK")"
printf 'CMAKE_HOME_DIRECTORY:INTERNAL=/elsewhere/runtime-native\n' >"$MAIN_BUILD/CMakeCache.txt"
printf 'stale\n' >"$MAIN_BUILD/stale-marker"
if ! run_fixture_prepare "$MOUNT_B" "$MAIN_CACHE" "$MAIN_BUILD" >"$WORK/prep-reset.log" 2>&1; then
  fail "pinned managed reset preparation failed: $(cat "$WORK/prep-reset.log")"
fi
[[ ! -e "$MAIN_BUILD/stale-marker" ]] || fail "pinned managed tree was not replaced"
[[ "$(inode_of "$LINK_LOCK")" == "$LINK_INODE" ]] || fail "reset replaced the link lock inode"
[[ "$(inode_of "$PREP_LOCK")" == "$PREP_INODE" ]] || fail "reset replaced the prepare lock inode"
grep -Fq "CMAKE_HOME_DIRECTORY:INTERNAL=$MAIN_MIRROR" "$MAIN_BUILD/CMakeCache.txt" ||
  fail "reset configured from the wrong source path"
check_fresh "$MOUNT_B" "$MAIN_BUILD" || fail "reset freshness failed"
ok "managed reset keeps both lock inodes and configures from the mirror"

printf 'outside sentinel\n' >"$OUTSIDE_SENTINEL"
ln -s "$OUTSIDE_SENTINEL" "$MOUNT_B/src/bad-link.cpp"
MIRROR_BEFORE_SYMLINK="$(tree_snapshot "$MAIN_MIRROR")"
ARCHIVE_BEFORE_SYMLINK="$(mtime_ns "$MAIN_BUILD/libnxrt.a")"
if run_fixture_prepare "$MOUNT_B" "$MAIN_CACHE" "$MAIN_BUILD" >"$WORK/prep-source-link.log" 2>&1; then
  fail "prepare accepted a source symbolic link"
else
  rc=$?
fi
[[ "$rc" == 2 ]] || fail "source symbolic link prepare exited with $rc"
grep -Fq "source contains a symbolic link" "$WORK/prep-source-link.log" ||
  fail "source symbolic link prepare error is unclear"
[[ "$(tree_snapshot "$MAIN_MIRROR")" == "$MIRROR_BEFORE_SYMLINK" ]] ||
  fail "failed source synchronization changed the mirror"
[[ "$(mtime_ns "$MAIN_BUILD/libnxrt.a")" == "$ARCHIVE_BEFORE_SYMLINK" ]] ||
  fail "failed source synchronization changed the build archives"
if ! ( exec 9>>"$LINK_LOCK"; flock -n 9 ); then fail "prepare retained the link lock after failure"; fi
if ! ( exec 8>>"$PREP_LOCK"; flock -n 8 ); then fail "prepare retained the preparation lock after failure"; fi
rm "$MOUNT_B/src/bad-link.cpp"
if ! run_fixture_prepare "$MOUNT_B" "$MAIN_CACHE" "$MAIN_BUILD" >/dev/null 2>&1; then
  fail "prepare did not recover after removing the source symbolic link"
fi
check_fresh "$MOUNT_B" "$MAIN_BUILD" || fail "post-failure freshness failed"
ok "source errors fail closed and release both prepare locks"

printf '%s\n' '-- explicit build directory and source checkout guards'
EXPLICIT_CACHE="$WORK/explicit-cache"
EXPLICIT_BUILD="$WORK/explicit-build"
if ! run_fixture_prepare "$MOUNT_A" "$EXPLICIT_CACHE" "$EXPLICIT_BUILD" >"$WORK/prep-explicit.log" 2>&1; then
  fail "explicit build directory preparation failed: $(cat "$WORK/prep-explicit.log")"
fi
grep -Fq "CMAKE_HOME_DIRECTORY:INTERNAL=$MOUNT_A" "$EXPLICIT_BUILD/CMakeCache.txt" ||
  fail "explicit build directory did not build from its source path"
[[ ! -e "$EXPLICIT_CACHE/xenoblade-launcher/runtime-native-source" ]] ||
  fail "explicit build directory created a source mirror"

GUARD_DIR="$WORK/explicit-guard"
mkdir -p "$GUARD_DIR"
printf 'CMAKE_HOME_DIRECTORY:INTERNAL=/elsewhere/runtime-native\n' >"$GUARD_DIR/CMakeCache.txt"
printf 'keep\n' >"$GUARD_DIR/dev-marker"
if run_fixture_prepare "$MOUNT_A" "$WORK/guard-cache" "$GUARD_DIR" >"$WORK/prep-guard.log" 2>&1; then
  fail "an invalid explicit build tree was replaced"
else
  rc=$?
fi
[[ "$rc" == 2 ]] || fail "invalid explicit build tree exited with $rc"
[[ -e "$GUARD_DIR/dev-marker" ]] || fail "invalid explicit build tree was deleted"
grep -Fq "explicit NXRT_GFX_BUILD" "$WORK/prep-guard.log" || fail "explicit guard error is unclear"
[[ ! -e "$WORK/guard-cache/xenoblade-launcher/runtime-native-source" ]] ||
  fail "explicit guard created a source mirror"

CHECKOUT_RT="$WORK/checkout/runtime-native"
CHECKOUT_CACHE="$WORK/checkout-cache"
CHECKOUT_BUILD="$CHECKOUT_CACHE/xenoblade-launcher/runtime-build"
make_fixture_tree "$CHECKOUT_RT"
if ! run_fixture_prepare "$CHECKOUT_RT" "$CHECKOUT_CACHE" "-" >"$WORK/prep-checkout.log" 2>&1; then
  fail "source checkout preparation failed: $(cat "$WORK/prep-checkout.log")"
fi
grep -Fq "CMAKE_HOME_DIRECTORY:INTERNAL=$CHECKOUT_RT" "$CHECKOUT_BUILD/CMakeCache.txt" ||
  fail "source checkout did not build from its own path"
[[ ! -e "$CHECKOUT_CACHE/xenoblade-launcher/runtime-native-source" ]] ||
  fail "source checkout created a source mirror"
check_fresh "$CHECKOUT_RT" "$CHECKOUT_BUILD" || fail "source checkout freshness failed"

bash -c '
  set -euo pipefail
  source "$1"
  runtime_source_is_packaged "/tmp/.mount_abc/usr/share/xenoblade-launcher/runtime-native"
  runtime_source_is_packaged "/usr/share/xenoblade-launcher/runtime-native/"
  runtime_source_is_packaged "/mnt/p/usr/share/xc2-launcher/runtime-native"
  ! runtime_source_is_packaged "$2"
  ! runtime_source_is_packaged "/tmp/plain-runtime-native"
' _ "$PREPARE_LIB" "$CHECKOUT_RT" || fail "packaged source path detection is wrong"
ok "explicit build directories and source checkouts keep their existing source path"

printf '%s\n' '-- selected build interpreter'
PYTHON_RT="$WORK/python-mount/usr/share/xenoblade-launcher/runtime-native"
PYTHON_CACHE="$WORK/python-cache"
PYTHON_BUILD="$PYTHON_CACHE/xenoblade-launcher/runtime-build"
PYTHON_MIRROR="$PYTHON_CACHE/xenoblade-launcher/runtime-native-source"
PYTHON_WRAPPER_DIR="$WORK/python wrapper"
PYTHON_WRAPPER="$PYTHON_WRAPPER_DIR/selected python"
PYTHON_WRAPPER_LOG="$WORK/python-wrapper.log"
mkdir -p "$PYTHON_RT" "$PYTHON_WRAPPER_DIR"
cp -a "$MOUNT_A/." "$PYTHON_RT/"
cat >"$PYTHON_WRAPPER" <<'SH'
#!/usr/bin/env bash
set -euo pipefail
printf '%s\n' "$*" >>"${FIXTURE_PYTHON_LOG:?}"
exec python3 "$@"
SH
chmod +x "$PYTHON_WRAPPER"
if ! run_fixture_prepare "$PYTHON_RT" "$PYTHON_CACHE" "$PYTHON_BUILD" \
    "NXRT_BUILD_PYTHON=$PYTHON_WRAPPER" "FIXTURE_PYTHON_LOG=$PYTHON_WRAPPER_LOG" \
    >"$WORK/prep-python.log" 2>&1; then
  fail "selected build interpreter preparation failed: $(cat "$WORK/prep-python.log")"
fi
[[ -f "$PYTHON_WRAPPER_LOG" ]] || fail "the selected build interpreter was not used"
grep -Fq -- "-B $RT/targets/shared/runtime_source_mirror.py --source $PYTHON_RT --mirror $PYTHON_MIRROR" \
  "$PYTHON_WRAPPER_LOG" || fail "the source mirror helper did not run through the selected interpreter with -B"
grep -Fq -- "CMAKE_HOME_DIRECTORY:INTERNAL=$PYTHON_MIRROR" "$PYTHON_BUILD/CMakeCache.txt" ||
  fail "selected interpreter preparation configured from the wrong source path"
ok "prepare uses the quoted selected build interpreter with bytecode disabled"

printf '%s\n' '-- shared and exclusive link lock coordination'
LOCK_WORK="$WORK/locks"
LOCK_RT="$LOCK_WORK/mount/usr/share/xenoblade-launcher/runtime-native"
LOCK_CACHE="$LOCK_WORK/cache"
LOCK_BUILD="$LOCK_CACHE/xenoblade-launcher/runtime-build"
LOCK_MIRROR="$LOCK_CACHE/xenoblade-launcher/runtime-native-source"
make_fixture_tree "$LOCK_RT"
FAKE_BIN="$LOCK_WORK/bin"
mkdir -p "$FAKE_BIN"
FAKE_CMAKE_LOG="$LOCK_WORK/cmake.log"
FAKE_LINK_FREE_MARKER="$LOCK_WORK/link-free"
FAKE_PREP_FREE_MARKER="$LOCK_WORK/prep-free"
cat >"$FAKE_BIN/cmake" <<'SH'
#!/usr/bin/env bash
set -euo pipefail
printf '%s\n' "$*" >>"${FAKE_CMAKE_LOG:?}"
if ( exec 9>>"${FAKE_LINK_LOCK:?}"; flock -n 9 ); then
  : >"${FAKE_LINK_FREE_MARKER:?}"
fi
if ( exec 8>>"${FAKE_PREP_LOCK:?}"; flock -n 8 ); then
  : >"${FAKE_PREP_FREE_MARKER:?}"
fi
exit 0
SH
chmod +x "$FAKE_BIN/cmake"

LOCK_ENV=(
  "PATH=$FAKE_BIN:$PATH"
  "FIXTURE_SKIP_FRESHNESS=1"
  "FIXTURE_SKIP_VERIFY=1"
  "FAKE_CMAKE_LOG=$FAKE_CMAKE_LOG"
  "FAKE_LINK_FREE_MARKER=$FAKE_LINK_FREE_MARKER"
  "FAKE_PREP_FREE_MARKER=$FAKE_PREP_FREE_MARKER"
  "FAKE_LINK_LOCK=$LOCK_BUILD/.nxrt-link.lock"
  "FAKE_PREP_LOCK=$LOCK_BUILD/.nxrt-prepare.lock"
)
if ! run_fixture_prepare "$LOCK_RT" "$LOCK_CACHE" "$LOCK_BUILD" "${LOCK_ENV[@]}" >"$WORK/lock-prep.log" 2>&1; then
  fail "lock fixture preparation failed: $(cat "$WORK/lock-prep.log")"
fi
[[ -d "$LOCK_MIRROR" ]] || fail "lock fixture did not synchronize the mirror"
[[ ! -e "$FAKE_LINK_FREE_MARKER" ]] || fail "exclusive link lock was free while prepare ran cmake"
[[ ! -e "$FAKE_PREP_FREE_MARKER" ]] || fail "preparation lock was free while prepare ran cmake"
if ! ( exec 9>>"$LOCK_BUILD/.nxrt-link.lock"; flock -n 9 ); then
  fail "prepare did not release the link lock"
fi
if ! ( exec 8>>"$LOCK_BUILD/.nxrt-prepare.lock"; flock -n 8 ); then
  fail "prepare did not release the preparation lock"
fi

cat >"$LOCK_WORK/hold_lock.py" <<'PY'
import fcntl
import os
import sys
import time

path, ready, release = sys.argv[1:4]
fd = os.open(path, os.O_CREAT | os.O_RDWR, 0o600)
fcntl.flock(fd, fcntl.LOCK_EX)
with open(ready, "w"):
    pass
while not os.path.exists(release):
    time.sleep(0.01)
PY
HOLDER_READY="$LOCK_WORK/holder-ready"
HOLDER_RELEASE="$LOCK_WORK/holder-release"
python3 "$LOCK_WORK/hold_lock.py" "$LOCK_BUILD/.nxrt-link.lock" "$HOLDER_READY" "$HOLDER_RELEASE" &
HOLDER_PID=$!
BG_PIDS+=("$HOLDER_PID")
for _ in $(seq 1 500); do
  [[ -e "$HOLDER_READY" ]] && break
  sleep 0.01
done
[[ -e "$HOLDER_READY" ]] || fail "exclusive link lock holder did not start"
LOCK_SNAPSHOT="$(tree_snapshot "$LOCK_MIRROR")"
if run_fixture_prepare "$LOCK_RT" "$LOCK_CACHE" "$LOCK_BUILD" "${LOCK_ENV[@]}" \
    "NXRT_LINK_LOCK_WAIT=1" >"$WORK/lock-timeout.log" 2>&1; then
  fail "prepare ignored an active exclusive link lock"
else
  rc=$?
fi
[[ "$rc" == 2 ]] || fail "link lock timeout exited with $rc"
grep -Fq "timed out waiting for the runtime link lock" "$WORK/lock-timeout.log" ||
  fail "link lock timeout error is unclear"
[[ "$(tree_snapshot "$LOCK_MIRROR")" == "$LOCK_SNAPSHOT" ]] ||
  fail "prepare changed the mirror while waiting for the link lock"
if ! ( exec 8>>"$LOCK_BUILD/.nxrt-prepare.lock"; flock -n 8 ); then
  fail "prepare retained the preparation lock after a link lock timeout"
fi
: >"$HOLDER_RELEASE"
if ! wait "$HOLDER_PID"; then fail "exclusive link lock holder failed"; fi
HOLDER_PID=""
BG_PIDS=()
if ! run_fixture_prepare "$LOCK_RT" "$LOCK_CACHE" "$LOCK_BUILD" "${LOCK_ENV[@]}" >"$WORK/lock-after.log" 2>&1; then
  fail "prepare did not recover after the link lock was released: $(cat "$WORK/lock-after.log")"
fi
ok "prepare holds the link lock shared and waits for an active exclusive link lock"

printf 'PASS: runtime source mirror regression\n'
