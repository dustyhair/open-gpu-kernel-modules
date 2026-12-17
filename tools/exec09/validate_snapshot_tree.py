#!/usr/bin/env python3
"""Validate immutable workload snapshots without stale symlink resolution."""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import shutil
import stat
import sys
import tempfile


class SnapshotError(RuntimeError):
    pass


def _entries(root: Path) -> list[Path]:
    entries: list[Path] = []

    def failed(error: OSError) -> None:
        raise SnapshotError(f"cannot enumerate snapshot tree: {error}")

    for current, directories, files in os.walk(
            root, topdown=True, onerror=failed, followlinks=False):
        current_path = Path(current)
        entries.extend(current_path / name
                       for name in directories + files)
    return entries


def validate_root(root: Path, *, materialize: bool = True,
                  allowed_fifos: set[Path] | None = None) -> None:
    allowed_fifos = set() if allowed_fifos is None else allowed_fifos
    if materialize and allowed_fifos:
        raise SnapshotError("runtime FIFO exceptions require check-only mode")
    seen_allowed_fifos: set[Path] = set()
    original_root = root.absolute()
    try:
        root_metadata = original_root.lstat()
    except OSError as error:
        raise SnapshotError(
            f"cannot inspect snapshot root: {original_root}") from error
    if (not stat.S_ISDIR(root_metadata.st_mode) or
            original_root.is_symlink()):
        raise SnapshotError(
            f"snapshot root is not a directory: {original_root}")
    flags = (os.O_RDONLY | getattr(os, "O_DIRECTORY", 0) |
             getattr(os, "O_NOFOLLOW", 0))
    descriptor = os.open(original_root, flags)
    try:
        opened = os.fstat(descriptor)
        if ((opened.st_dev, opened.st_ino) !=
                (root_metadata.st_dev, root_metadata.st_ino)):
            raise SnapshotError("snapshot root changed while opening")
        root = Path(f"/proc/self/fd/{descriptor}")
        writable_log_root = original_root / "baseq2" / "logs"
        links: list[tuple[Path, Path]] = []
        for path in _entries(root):
            relative_path = path.relative_to(root)
            metadata = path.stat(follow_symlinks=False)
            if stat.S_ISFIFO(metadata.st_mode) and metadata.st_nlink != 1:
                raise SnapshotError(f"runtime FIFO is multiply linked: {path}")
            if relative_path in allowed_fifos:
                if not stat.S_ISFIFO(metadata.st_mode):
                    raise SnapshotError(
                        f"allowed FIFO path is not a FIFO: {path}")
                seen_allowed_fifos.add(relative_path)
                continue
            if path.is_symlink():
                try:
                    resolved = path.resolve(strict=True)
                except OSError as error:
                    raise SnapshotError(
                        f"dangling input symlink: {path}") from error
                try:
                    relative = resolved.relative_to(original_root)
                except ValueError as error:
                    raise SnapshotError(
                        f"escaping input symlink: {path}") from error
                canonical_path = original_root / path.relative_to(root)
                if (resolved.is_dir() and
                        (resolved == original_root or
                         resolved in canonical_path.parents)):
                    raise SnapshotError(
                        f"input symlink targets an ancestor: {path}")
                if writable_log_root.is_dir():
                    try:
                        resolved.relative_to(writable_log_root)
                    except ValueError:
                        pass
                    else:
                        raise SnapshotError(
                            f"input symlink reaches workload logs: {path}")
                links.append((path, root / relative))
            elif not (path.is_file() or path.is_dir()):
                raise SnapshotError(f"special input object: {path}")
        missing_allowed = allowed_fifos - seen_allowed_fifos
        if missing_allowed:
            raise SnapshotError(
                "allowed FIFO is absent: " +
                ", ".join(str(path) for path in sorted(missing_allowed)))
        if materialize:
            # Workload execution must never consume a mutable symlink. Replace
            # every reviewed link with an independent copy while the tree is
            # root-private.
            for path, resolved in sorted(
                    links, key=lambda record: len(record[0].parts), reverse=True):
                path.unlink()
                if resolved.is_dir():
                    shutil.copytree(resolved, path, symlinks=False)
                    continue
                metadata = resolved.stat()
                if not stat.S_ISREG(metadata.st_mode):
                    raise SnapshotError(
                        f"input symlink target is not regular: {path}")
                temporary_fd, temporary_name = tempfile.mkstemp(
                    prefix=f".{path.name}.", suffix=".materializing",
                    dir=path.parent)
                os.close(temporary_fd)
                temporary = Path(temporary_name)
                try:
                    shutil.copy2(resolved, temporary, follow_symlinks=True)
                    os.replace(temporary, path)
                finally:
                    temporary.unlink(missing_ok=True)
            # Hardlinks are aliases too.  Replace every multiply-linked regular
            # input with independent bytes before the workload can consume it.
            for path in [entry for entry in _entries(root) if entry.is_file()]:
                metadata = path.stat(follow_symlinks=False)
                if metadata.st_nlink == 1:
                    continue
                temporary_fd, temporary_name = tempfile.mkstemp(
                    prefix=f".{path.name}.", suffix=".materializing",
                    dir=path.parent)
                os.close(temporary_fd)
                temporary = Path(temporary_name)
                try:
                    shutil.copy2(path, temporary, follow_symlinks=False)
                    os.replace(temporary, path)
                finally:
                    temporary.unlink(missing_ok=True)
        for path in _entries(root):
            relative_path = path.relative_to(root)
            metadata = path.stat(follow_symlinks=False)
            if relative_path in allowed_fifos:
                if (not stat.S_ISFIFO(metadata.st_mode) or
                        metadata.st_nlink != 1):
                    raise SnapshotError(
                        f"allowed FIFO changed during validation: {path}")
                continue
            if path.is_symlink():
                raise SnapshotError(
                    f"input symlink remained after capture: {path}")
            if not (path.is_file() or path.is_dir()):
                raise SnapshotError(f"special input object: {path}")
            if (path.is_file() and
                    path.stat(follow_symlinks=False).st_nlink != 1):
                raise SnapshotError(f"multiply-linked input remained: {path}")
        final = original_root.lstat()
        if ((final.st_dev, final.st_ino) !=
                (opened.st_dev, opened.st_ino)):
            raise SnapshotError("snapshot root changed during validation")
    finally:
        os.close(descriptor)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--check-only", action="store_true")
    parser.add_argument("--allow-fifo", action="append", type=Path,
                        default=[])
    parser.add_argument("roots", nargs="+", type=Path)
    args = parser.parse_args()
    try:
        allowed_fifos = set(args.allow_fifo)
        if any(path.is_absolute() or ".." in path.parts
               for path in allowed_fifos):
            raise SnapshotError("allowed FIFO must be a safe relative path")
        if allowed_fifos and len(args.roots) != 1:
            raise SnapshotError(
                "runtime FIFO exceptions require exactly one snapshot root")
        for root in args.roots:
            validate_root(root, materialize=not args.check_only,
                          allowed_fifos=allowed_fifos)
    except (OSError, SnapshotError) as error:
        print(f"HOLD {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
