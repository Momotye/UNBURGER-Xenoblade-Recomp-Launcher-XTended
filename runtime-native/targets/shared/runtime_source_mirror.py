#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Synchronise a packaged runtime-native source tree into a stable managed mirror.

The launcher keeps one mirror beside its managed runtime build directory. Every run compares the
source and mirror trees by file contents and permissions, so a new package mount or an updated
package cannot leave stale, changed or removed files behind, and unchanged mirror files and
directories whose entries did not change keep their timestamps. A source tree with a symbolic
link or non-regular entry is refused. Mirror writes use fresh temporary files in a sibling
staging tree; no existing mirror file, symbolic link or hard link is opened for writing. An
unchanged mirror file with a single link is linked into the staging tree so its timestamps and
inode stay, and any other file is copied. The completed staging tree replaces the mirror with two
renames in the same parent directory, and an interrupted staging or swap is cleaned or restored on
the next run. A mirror destination other than the managed source mirror under the resolved cache
root is refused before any write or removal, and the managed parent, destination and interrupted
siblings cannot be symbolic links, mount points or trees that cross a mount. Mount points are
checked against fresh mount information before removal; missing or unusable mount information is
refused without removing anything.
"""
from __future__ import annotations

import dataclasses
import hashlib
import os
import stat
import sys

sys.dont_write_bytecode = True

CHUNK = 1024 * 1024
TEMP_PREFIX = ".nxrt-sync."
STAGING_SUFFIX = ".nxrt-staging"
OLD_SUFFIX = ".nxrt-old"
MIRROR_NAME = "runtime-native-source"
MOUNTINFO_PATH = "/proc/self/mountinfo"


class MirrorError(Exception):
    pass


@dataclasses.dataclass(frozen=True)
class Entry:
    kind: str
    mode: int
    digest: str | None = None
    size: int = 0
    nlink: int = 1
    atime_ns: int = 0
    mtime_ns: int = 0


def show(parts: tuple[str, ...]) -> str:
    return "/".join(parts) or "."


def decode_mount_field(value: str) -> str:
    raw = bytearray()
    index = 0
    while index < len(value):
        if value[index] == "\\" and index + 3 < len(value) \
                and all(char in "01234567" for char in value[index + 1:index + 4]):
            byte = int(value[index + 1:index + 4], 8)
            if byte > 0xFF:
                raise ValueError("escaped byte exceeds one byte")
            raw.append(byte)
            index += 4
        else:
            raw.extend(value[index].encode("utf-8", "surrogateescape"))
            index += 1
    return raw.decode("utf-8", "surrogateescape")


def mount_points() -> set[str]:
    points: set[str] = set()
    try:
        with open(MOUNTINFO_PATH, "rb") as handle:
            for line in handle:
                fields = line.split()
                if len(fields) < 10 or b"-" not in fields[6:]:
                    raise ValueError("line has no complete mount entry fields")
                point = decode_mount_field(fields[4].decode("utf-8", "surrogateescape"))
                if not point.startswith("/"):
                    raise ValueError("mount point is not an absolute path")
                points.add(os.path.normpath(point))
    except (OSError, ValueError) as exc:
        raise MirrorError(f"cannot read usable mount info from {MOUNTINFO_PATH}: {exc}") from exc
    if not points:
        raise MirrorError(f"cannot read usable mount info from {MOUNTINFO_PATH}: no mount points")
    return points


def fd_path(fd: int) -> str | None:
    try:
        target = os.readlink(f"/proc/self/fd/{fd}")
    except OSError:
        return None
    if target.endswith(" (deleted)"):
        return None
    return os.path.normpath(target)


def child_display(parent_fd: int, name: str) -> str:
    base = fd_path(parent_fd)
    return f"{base}/{name}" if base else name


def managed_mirror_destination() -> str:
    cache = os.environ.get("XDG_CACHE_HOME", "")
    if not cache:
        home = os.environ.get("HOME", "")
        if not home:
            raise MirrorError("cannot choose the managed source mirror: XDG_CACHE_HOME and HOME are unset")
        cache = os.path.join(home, ".cache")
    if not os.path.isabs(cache):
        raise MirrorError(f"managed cache root is not an absolute path: {cache}")
    cache_real = os.path.realpath(cache)
    return os.path.join(cache_real, "xenoblade-launcher", MIRROR_NAME)


def check_no_nested_mounts(root_path: str) -> None:
    root = os.path.normpath(root_path)
    prefix = root + os.sep
    for point in mount_points():
        if point == root or point.startswith(prefix):
            raise MirrorError(f"managed mirror tree contains a mount point: {point}")


def validate_managed_destination(mirror_path: str) -> str:
    expected = managed_mirror_destination()
    if not os.path.isabs(mirror_path) or os.path.abspath(mirror_path) != expected:
        raise MirrorError(f"mirror destination is not the managed source mirror: {mirror_path}")
    launcher_dir = os.path.dirname(expected)
    launcher_st = None
    try:
        launcher_st = os.lstat(launcher_dir)
    except FileNotFoundError:
        pass
    except OSError as exc:
        raise MirrorError(f"cannot inspect managed mirror parent {launcher_dir}: {exc}") from exc
    if launcher_st is not None:
        if stat.S_ISLNK(launcher_st.st_mode):
            raise MirrorError(f"managed mirror parent is a symbolic link: {launcher_dir}")
        if not stat.S_ISDIR(launcher_st.st_mode):
            raise MirrorError(f"managed mirror parent is not a directory: {launcher_dir}")
        if os.path.normpath(launcher_dir) in mount_points():
            raise MirrorError(f"managed mirror parent is a mount point: {launcher_dir}")
        cache_real = os.path.dirname(launcher_dir)
        try:
            cache_st = os.lstat(cache_real)
        except FileNotFoundError:
            cache_st = None
        except OSError as exc:
            raise MirrorError(f"cannot inspect managed cache root {cache_real}: {exc}") from exc
        if cache_st is not None:
            if stat.S_ISLNK(cache_st.st_mode) or not stat.S_ISDIR(cache_st.st_mode):
                raise MirrorError(f"managed cache root is not a directory: {cache_real}")
            if launcher_st.st_dev != cache_st.st_dev:
                raise MirrorError(f"managed mirror parent crosses a mount point: {launcher_dir}")
    parent_device = launcher_st.st_dev if launcher_st is not None else None
    points = mount_points()
    for candidate in (expected, expected + STAGING_SUFFIX, expected + OLD_SUFFIX):
        try:
            st = os.lstat(candidate)
        except FileNotFoundError:
            continue
        except OSError as exc:
            raise MirrorError(f"cannot inspect managed mirror path {candidate}: {exc}") from exc
        if stat.S_ISLNK(st.st_mode):
            raise MirrorError(f"managed mirror path is a symbolic link: {candidate}")
        if not stat.S_ISDIR(st.st_mode):
            raise MirrorError(f"managed mirror path is not a directory: {candidate}")
        if parent_device is not None and st.st_dev != parent_device:
            raise MirrorError(f"managed mirror path crosses a mount point: {candidate}")
        if os.path.normpath(candidate) in points:
            raise MirrorError(f"managed mirror path is a mount point: {candidate}")
        check_no_nested_mounts(candidate)
    return expected


def ensure_managed_parent(expected: str) -> None:
    parent = os.path.dirname(expected)
    cache_root = os.path.dirname(parent)
    try:
        os.makedirs(cache_root, exist_ok=True)
        os.mkdir(parent, 0o700)
    except FileExistsError:
        pass
    except OSError as exc:
        raise MirrorError(f"cannot create managed mirror parent {parent}: {exc}") from exc
    try:
        parent_fd = os.open(parent, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC)
    except OSError as exc:
        raise MirrorError(f"cannot open managed mirror parent {parent}: {exc}") from exc
    os.close(parent_fd)


def hash_fd(fd: int) -> tuple[str, int]:
    digest = hashlib.sha256()
    total = 0
    while True:
        block = os.read(fd, CHUNK)
        if not block:
            break
        digest.update(block)
        total += len(block)
    return digest.hexdigest(), total


def scan_source_dir(rel: tuple[str, ...], dir_fd: int, entries: dict[tuple[str, ...], Entry]) -> None:
    names = sorted(os.listdir(dir_fd), key=os.fsencode)
    for name in names:
        child = rel + (name,)
        st = os.stat(name, dir_fd=dir_fd, follow_symlinks=False)
        if stat.S_ISLNK(st.st_mode):
            raise MirrorError(f"source contains a symbolic link: {show(child)}")
        if stat.S_ISDIR(st.st_mode):
            mode = stat.S_IMODE(st.st_mode)
            entries[child] = Entry("dir", mode)
            fd = os.open(name, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC,
                         dir_fd=dir_fd)
            try:
                fst = os.fstat(fd)
                if not stat.S_ISDIR(fst.st_mode) or stat.S_IMODE(fst.st_mode) != mode:
                    raise MirrorError(f"source directory changed during the scan: {show(child)}")
                scan_source_dir(child, fd, entries)
            finally:
                os.close(fd)
        elif stat.S_ISREG(st.st_mode):
            fd = os.open(name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC,
                         dir_fd=dir_fd)
            try:
                fst = os.fstat(fd)
                mode = stat.S_IMODE(fst.st_mode)
                if not stat.S_ISREG(fst.st_mode) or mode != stat.S_IMODE(st.st_mode):
                    raise MirrorError(f"source file changed during the scan: {show(child)}")
                digest, size = hash_fd(fd)
            finally:
                os.close(fd)
            if size != st.st_size:
                raise MirrorError(f"source file changed during the scan: {show(child)}")
            entries[child] = Entry("file", mode, digest, size)
        else:
            raise MirrorError(f"source contains a non-regular entry: {show(child)}")


def scan_source(root_path: str) -> tuple[int, dict[tuple[str, ...], Entry]]:
    path = os.path.abspath(root_path)
    try:
        st = os.lstat(path)
    except FileNotFoundError as exc:
        raise MirrorError(f"source directory is missing: {root_path}") from exc
    except OSError as exc:
        raise MirrorError(f"cannot inspect source directory {root_path}: {exc}") from exc
    if stat.S_ISLNK(st.st_mode):
        raise MirrorError(f"source directory is a symbolic link: {root_path}")
    if not stat.S_ISDIR(st.st_mode):
        raise MirrorError(f"source is not a directory: {root_path}")
    try:
        fd = os.open(path, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC)
    except OSError as exc:
        raise MirrorError(f"cannot open source directory {root_path}: {exc}") from exc
    try:
        fst = os.fstat(fd)
        if not stat.S_ISDIR(fst.st_mode) or stat.S_IMODE(fst.st_mode) != stat.S_IMODE(st.st_mode):
            raise MirrorError(f"source directory changed during the scan: {root_path}")
        entries: dict[tuple[str, ...], Entry] = {}
        scan_source_dir((), fd, entries)
        return stat.S_IMODE(fst.st_mode), entries
    finally:
        os.close(fd)


class MirrorInvalid(Exception):
    pass


def scan_mirror_dir(rel: tuple[str, ...], dir_fd: int, entries: dict[tuple[str, ...], Entry]) -> None:
    try:
        names = sorted(os.listdir(dir_fd), key=os.fsencode)
    except OSError as exc:
        raise MirrorInvalid(f"{show(rel)}: {exc}") from exc
    for name in names:
        child = rel + (name,)
        try:
            st = os.stat(name, dir_fd=dir_fd, follow_symlinks=False)
        except OSError as exc:
            raise MirrorInvalid(f"{show(child)}: {exc}") from exc
        mode = stat.S_IMODE(st.st_mode)
        if stat.S_ISLNK(st.st_mode):
            entries[child] = Entry("link", mode)
            continue
        if stat.S_ISDIR(st.st_mode):
            entries[child] = Entry("dir", mode, atime_ns=st.st_atime_ns, mtime_ns=st.st_mtime_ns)
            if (mode & 0o500) != 0o500:
                raise MirrorInvalid(f"mirror directory is not readable by its owner: {show(child)}")
            try:
                fd = os.open(name, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC,
                             dir_fd=dir_fd)
            except OSError as exc:
                raise MirrorInvalid(f"{show(child)}: {exc}") from exc
            try:
                fst = os.fstat(fd)
                if not stat.S_ISDIR(fst.st_mode) or stat.S_IMODE(fst.st_mode) != mode:
                    raise MirrorInvalid(f"mirror directory changed during the scan: {show(child)}")
                scan_mirror_dir(child, fd, entries)
            finally:
                os.close(fd)
        elif stat.S_ISREG(st.st_mode):
            try:
                fd = os.open(name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC,
                             dir_fd=dir_fd)
            except OSError as exc:
                raise MirrorInvalid(f"{show(child)}: {exc}") from exc
            try:
                fst = os.fstat(fd)
                if not stat.S_ISREG(fst.st_mode) or stat.S_IMODE(fst.st_mode) != mode:
                    raise MirrorInvalid(f"mirror file changed during the scan: {show(child)}")
                digest, size = hash_fd(fd)
            finally:
                os.close(fd)
            entries[child] = Entry("file", mode, digest, size, fst.st_nlink,
                                   fst.st_atime_ns, fst.st_mtime_ns)
        else:
            entries[child] = Entry("other", mode)


def scan_mirror(root_path: str) -> tuple[Entry, dict[tuple[str, ...], Entry]] | None:
    try:
        st = os.lstat(root_path)
    except FileNotFoundError:
        return None
    except OSError as exc:
        raise MirrorInvalid(f"{root_path}: {exc}") from exc
    mode = stat.S_IMODE(st.st_mode)
    if not stat.S_ISDIR(st.st_mode):
        return Entry("link" if stat.S_ISLNK(st.st_mode) else "other", mode), {}
    if (mode & 0o500) != 0o500:
        raise MirrorInvalid("mirror root directory is not readable by its owner")
    try:
        fd = os.open(root_path, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC)
    except OSError as exc:
        raise MirrorInvalid(f"{root_path}: {exc}") from exc
    try:
        fst = os.fstat(fd)
        if not stat.S_ISDIR(fst.st_mode) or stat.S_IMODE(fst.st_mode) != mode:
            raise MirrorInvalid(f"{root_path}: mirror root changed during the scan")
        entries: dict[tuple[str, ...], Entry] = {}
        scan_mirror_dir((), fd, entries)
        return Entry("dir", mode, atime_ns=fst.st_atime_ns, mtime_ns=fst.st_mtime_ns), entries
    finally:
        os.close(fd)


def check_removal_mount_points(display: str, *paths: str | None) -> None:
    points = mount_points()
    for path in (display, *paths):
        if path is not None and path in points:
            raise MirrorError(f"refusing to remove a mount point: {path}")


def remove_entry(parent_fd: int, name: str, device: int) -> None:
    display = child_display(parent_fd, name)
    try:
        st = os.stat(name, dir_fd=parent_fd, follow_symlinks=False)
    except FileNotFoundError:
        return
    if st.st_dev != device:
        raise MirrorError(f"refusing to remove across a mount point: {display}")
    check_removal_mount_points(display)
    if not stat.S_ISDIR(st.st_mode):
        os.unlink(name, dir_fd=parent_fd)
        return
    mode = stat.S_IMODE(st.st_mode)
    path_fd = os.open(name, os.O_PATH | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC,
                      dir_fd=parent_fd)
    try:
        pinned = os.fstat(path_fd)
        if not stat.S_ISDIR(pinned.st_mode) or pinned.st_dev != st.st_dev \
                or pinned.st_ino != st.st_ino:
            raise MirrorError(f"directory changed before removal: {display}")
        check_removal_mount_points(display, fd_path(path_fd))
        if (mode & 0o700) != 0o700:
            try:
                os.chmod(f"/proc/self/fd/{path_fd}", mode | 0o700)
            except OSError as exc:
                raise MirrorError(f"cannot make managed directory removable: {display}: {exc}") from exc
        fd = os.open(name, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC,
                     dir_fd=parent_fd)
        try:
            opened = os.fstat(fd)
            if not stat.S_ISDIR(opened.st_mode) or opened.st_dev != st.st_dev \
                    or opened.st_ino != st.st_ino:
                raise MirrorError(f"directory changed before removal: {display}")
            check_removal_mount_points(display, fd_path(fd))
            for child in sorted(os.listdir(fd), key=os.fsencode):
                remove_entry(fd, child, device)
        finally:
            os.close(fd)
        current = os.stat(name, dir_fd=parent_fd, follow_symlinks=False)
        if not stat.S_ISDIR(current.st_mode) or current.st_dev != st.st_dev \
                or current.st_ino != st.st_ino:
            raise MirrorError(f"directory changed before removal: {display}")
        check_removal_mount_points(display, fd_path(path_fd))
        os.rmdir(name, dir_fd=parent_fd)
    finally:
        os.close(path_fd)


def remove_path(path: str) -> None:
    full = os.path.abspath(path)
    expected = managed_mirror_destination()
    base = os.path.basename(expected)
    if os.path.dirname(full) != os.path.dirname(expected) \
            or os.path.basename(full) not in (base + STAGING_SUFFIX, base + OLD_SUFFIX):
        raise MirrorError(f"refusing to remove unmanaged path: {path}")
    parent = os.path.dirname(full)
    name = os.path.basename(full)
    try:
        os.lstat(full)
    except FileNotFoundError:
        return
    try:
        parent_fd = os.open(parent,
                             os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC)
    except OSError as exc:
        raise MirrorError(f"cannot open {parent}: {exc}") from exc
    try:
        parent_st = os.fstat(parent_fd)
        try:
            os.stat(name, dir_fd=parent_fd, follow_symlinks=False)
        except FileNotFoundError:
            return
        check_removal_mount_points(os.path.normpath(full))
        remove_entry(parent_fd, name, parent_st.st_dev)
    finally:
        os.close(parent_fd)


def recover_interrupted(mirror_path: str) -> None:
    staging = mirror_path + STAGING_SUFFIX
    old = mirror_path + OLD_SUFFIX
    try:
        old_st = os.lstat(old)
    except FileNotFoundError:
        old_st = None
    if old_st is not None and stat.S_ISDIR(old_st.st_mode) and not os.path.lexists(mirror_path):
        os.rename(old, mirror_path)
        old_st = None
    if old_st is not None and os.path.lexists(old):
        remove_path(old)
    if os.path.lexists(staging):
        remove_path(staging)


def same_tree(root_mode: int, entries: dict[tuple[str, ...], Entry],
              mirror_root: Entry | None, mirror_entries: dict[tuple[str, ...], Entry] | None) -> bool:
    if mirror_root is None or mirror_root.kind != "dir" or mirror_root.mode != root_mode:
        return False
    if mirror_entries is None or set(entries) != set(mirror_entries):
        return False
    for parts, entry in entries.items():
        other = mirror_entries[parts]
        if entry.kind != other.kind or entry.mode != other.mode:
            return False
        if entry.kind == "file":
            if entry.digest != other.digest or other.nlink != 1:
                return False
    return True


def temp_name() -> str:
    return f"{TEMP_PREFIX}{os.getpid()}.{os.urandom(8).hex()}.tmp"


def copy_source_file(source_parent_fd: int, name: str, expected: Entry,
                     staging_fd: int, preserve_times: tuple[int, int] | None,
                     display: str) -> None:
    src_fd = os.open(name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC,
                     dir_fd=source_parent_fd)
    tmp_name = ""
    tmp_fd = -1
    try:
        src_st = os.fstat(src_fd)
        if not stat.S_ISREG(src_st.st_mode):
            raise MirrorError(f"source entry is not a regular file: {display}")
        if stat.S_IMODE(src_st.st_mode) != expected.mode:
            raise MirrorError(f"source file mode changed during the sync: {display}")
        tmp_name = temp_name()
        tmp_fd = os.open(tmp_name, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC,
                         0o600, dir_fd=staging_fd)
        digest = hashlib.sha256()
        total = 0
        while True:
            block = os.read(src_fd, CHUNK)
            if not block:
                break
            digest.update(block)
            total += len(block)
            view = memoryview(block)
            while view:
                written = os.write(tmp_fd, view)
                view = view[written:]
        if total != expected.size or digest.hexdigest() != expected.digest:
            raise MirrorError(f"source file changed during the sync: {display}")
        os.fchmod(tmp_fd, expected.mode)
        if preserve_times is not None:
            os.utime(tmp_fd, ns=preserve_times)
        os.close(tmp_fd)
        tmp_fd = -1
        os.replace(tmp_name, name, src_dir_fd=staging_fd, dst_dir_fd=staging_fd)
        tmp_name = ""
    finally:
        if tmp_fd >= 0:
            os.close(tmp_fd)
        if tmp_name:
            try:
                os.unlink(tmp_name, dir_fd=staging_fd)
            except OSError:
                pass
        os.close(src_fd)


def reuse_mirror_file(old_dir_fd: int | None, name: str, expected: Entry,
                      staging_fd: int, times: tuple[int, int], display: str) -> bool:
    if old_dir_fd is None:
        return False
    tmp_name = temp_name()
    try:
        os.link(name, tmp_name, src_dir_fd=old_dir_fd, dst_dir_fd=staging_fd,
                follow_symlinks=False)
    except OSError:
        return False
    try:
        fd = os.open(tmp_name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC,
                     dir_fd=staging_fd)
        try:
            st = os.fstat(fd)
            if not stat.S_ISREG(st.st_mode) or stat.S_IMODE(st.st_mode) != expected.mode \
                    or st.st_size != expected.size or st.st_nlink != 2:
                raise OSError("linked mirror file no longer matches")
            digest, size = hash_fd(fd)
            if size != expected.size or digest != expected.digest:
                raise OSError("linked mirror file content no longer matches")
            os.utime(fd, ns=times)
        finally:
            os.close(fd)
        os.replace(tmp_name, name, src_dir_fd=staging_fd, dst_dir_fd=staging_fd)
        return True
    except OSError:
        try:
            os.unlink(tmp_name, dir_fd=staging_fd)
        except OSError:
            pass
        return False


def open_old_child(old_dir_fd: int | None, name: str, expected: Entry | None) -> int | None:
    if old_dir_fd is None or expected is None or expected.kind != "dir":
        return None
    try:
        fd = os.open(name, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC,
                     dir_fd=old_dir_fd)
    except OSError:
        return None
    st = os.fstat(fd)
    if stat.S_ISDIR(st.st_mode) and stat.S_IMODE(st.st_mode) == expected.mode:
        return fd
    os.close(fd)
    return None


def populate_staging(source_dir_fd: int, staging_fd: int, old_dir_fd: int | None,
                     rel: tuple[str, ...],
                     old_entries: dict[tuple[str, ...], Entry] | None,
                     old_root_entry: Entry | None,
                     old_children: dict[tuple[str, ...], set[tuple[str, str]]],
                     children: dict[tuple[str, ...], list[tuple[str, Entry, tuple[str, ...]]]]) -> None:
    items = children.get(rel, [])
    directories = [item for item in items if item[1].kind == "dir"]
    files = [item for item in items if item[1].kind == "file"]
    for name, entry, parts in directories:
        os.mkdir(name, 0o700, dir_fd=staging_fd)
        child_staging = os.open(name, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC,
                                dir_fd=staging_fd)
        try:
            child_source = os.open(name, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC,
                                   dir_fd=source_dir_fd)
            try:
                src_st = os.fstat(child_source)
                if not stat.S_ISDIR(src_st.st_mode) or stat.S_IMODE(src_st.st_mode) != entry.mode:
                    raise MirrorError(f"source directory changed during the sync: {show(parts)}")
                old_child = old_entries.get(parts) if old_entries is not None else None
                child_old = open_old_child(old_dir_fd, name, old_child)
                try:
                    populate_staging(child_source, child_staging, child_old, parts,
                                     old_entries, old_root_entry, old_children, children)
                finally:
                    if child_old is not None:
                        os.close(child_old)
            finally:
                os.close(child_source)
            os.fchmod(child_staging, entry.mode)
        finally:
            os.close(child_staging)
    for name, entry, parts in files:
        old = old_entries.get(parts) if old_entries is not None else None
        unchanged = old is not None and old.kind == "file" and old.mode == entry.mode \
            and old.digest == entry.digest
        preserve = (old.atime_ns, old.mtime_ns) if unchanged and old is not None else None
        if unchanged and old.nlink == 1 and preserve is not None \
                and reuse_mirror_file(old_dir_fd, name, entry, staging_fd, preserve, show(parts)):
            continue
        copy_source_file(source_dir_fd, name, entry, staging_fd, preserve, show(parts))
    old_dir = old_root_entry if rel == () else (
        old_entries.get(rel) if old_entries is not None else None)
    current_children = {(name, entry.kind) for name, entry, _ in items}
    if old_dir is not None and old_dir.kind == "dir" \
            and old_children.get(rel, set()) == current_children:
        os.utime(staging_fd, ns=(old_dir.atime_ns, old_dir.mtime_ns))


def build_staging(staging_path: str, source_path: str, mirror_path: str,
                  source_root_mode: int, source_entries: dict[tuple[str, ...], Entry],
                  old_entries: dict[tuple[str, ...], Entry] | None,
                  old_root_entry: Entry | None,
                  old_children: dict[tuple[str, ...], set[tuple[str, str]]]) -> None:
    os.mkdir(staging_path, 0o700)
    source_root_fd = os.open(source_path,
                             os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC)
    staging_fd = os.open(staging_path, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC)
    old_root_fd: int | None = None
    try:
        src_st = os.fstat(source_root_fd)
        if not stat.S_ISDIR(src_st.st_mode) or stat.S_IMODE(src_st.st_mode) != source_root_mode:
            raise MirrorError(f"source directory changed during the sync: {source_path}")
        if old_entries is not None and old_root_entry is not None:
            try:
                old_root_fd = os.open(mirror_path,
                                      os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC)
            except OSError:
                old_root_fd = None
        children: dict[tuple[str, ...], list[tuple[str, Entry, tuple[str, ...]]]] = {}
        for parts, entry in sorted(source_entries.items(), key=lambda item: item[0]):
            parent = parts[:-1]
            children.setdefault(parent, []).append((parts[-1], entry, parts))
        populate_staging(source_root_fd, staging_fd, old_root_fd, (),
                         old_entries, old_root_entry, old_children, children)
        os.fchmod(staging_fd, source_root_mode)
    finally:
        if old_root_fd is not None:
            os.close(old_root_fd)
        os.close(source_root_fd)
        os.close(staging_fd)


def check_scope(source_path: str, mirror_path: str) -> None:
    source_real = os.path.realpath(source_path)
    parent_real = os.path.realpath(os.path.dirname(mirror_path))
    mirror_real = os.path.join(parent_real, os.path.basename(mirror_path))
    if not os.path.basename(mirror_path):
        raise MirrorError(f"mirror path has no directory name: {mirror_path}")
    candidates = (mirror_real, mirror_real + STAGING_SUFFIX, mirror_real + OLD_SUFFIX)
    for candidate in candidates:
        if candidate == source_real or candidate.startswith(source_real + os.sep) \
                or source_real.startswith(candidate + os.sep):
            raise MirrorError(f"source and mirror overlap: {source_path} and {mirror_path}")


def write_mirror(source_path: str, mirror_path: str) -> tuple[int, bool]:
    mirror_path = validate_managed_destination(mirror_path)
    source_path = os.path.abspath(source_path)
    check_scope(source_path, mirror_path)
    source_root_mode, source_entries = scan_source(source_path)
    ensure_managed_parent(mirror_path)
    validate_managed_destination(mirror_path)
    recover_interrupted(mirror_path)
    try:
        mirror_scan = scan_mirror(mirror_path)
    except MirrorInvalid:
        mirror_scan = None
    mirror_root = mirror_scan[0] if mirror_scan is not None else None
    mirror_entries = mirror_scan[1] if mirror_scan is not None else None
    if same_tree(source_root_mode, source_entries, mirror_root, mirror_entries):
        return sum(1 for entry in source_entries.values() if entry.kind == "file"), False

    old_root_entry = mirror_root if mirror_root is not None and mirror_root.kind == "dir" else None
    old_entries = mirror_entries if old_root_entry is not None else None
    old_children: dict[tuple[str, ...], set[tuple[str, str]]] = {}
    if old_entries is not None:
        for parts, entry in old_entries.items():
            old_children.setdefault(parts[:-1], set()).add((parts[-1], entry.kind))

    staging = mirror_path + STAGING_SUFFIX
    old = mirror_path + OLD_SUFFIX
    try:
        build_staging(staging, source_path, mirror_path,
                      source_root_mode, source_entries,
                      old_entries, old_root_entry, old_children)
    except Exception:
        if os.path.lexists(staging):
            try:
                remove_path(staging)
            except Exception:
                pass
        raise

    if os.path.lexists(mirror_path):
        os.rename(mirror_path, old)
        try:
            os.rename(staging, mirror_path)
        except Exception:
            try:
                os.rename(old, mirror_path)
            except OSError:
                pass
            raise
        remove_path(old)
    else:
        os.rename(staging, mirror_path)
    return sum(1 for entry in source_entries.values() if entry.kind == "file"), True


def main(argv: list[str]) -> int:
    import argparse

    parser = argparse.ArgumentParser(description="Synchronise the managed runtime-native source mirror.")
    parser.add_argument("--source", required=True, help="Packaged runtime-native source directory")
    parser.add_argument("--mirror", required=True, help="Stable managed mirror directory")
    args = parser.parse_args(argv)
    try:
        files, rebuilt = write_mirror(args.source, args.mirror)
    except MirrorError as exc:
        print(f"runtime source mirror: {exc}", file=sys.stderr)
        return 2
    except OSError as exc:
        print(f"runtime source mirror: {exc}", file=sys.stderr)
        return 2
    if rebuilt:
        print(f"runtime source mirror: synchronised {files} file(s) into {args.mirror}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
