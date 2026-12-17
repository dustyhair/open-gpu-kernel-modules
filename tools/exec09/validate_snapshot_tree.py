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
    return list(root.rglob("*"))


def validate_root(root: Path, *, materialize: bool = True) -> None:
    try:
        root_metadata = root.lstat()
    except OSError as error:
        raise SnapshotError(f"cannot inspect snapshot root: {root}") from error
    if not stat.S_ISDIR(root_metadata.st_mode) or root.is_symlink():
        raise SnapshotError(f"snapshot root is not a directory: {root}")
    root = root.absolute()
    writable_log_root = root / "baseq2" / "logs"
    links: list[tuple[Path, Path]] = []
    for path in _entries(root):
        if path.is_symlink():
            try:
                resolved = path.resolve(strict=True)
            except OSError as error:
                raise SnapshotError(
                    f"dangling input symlink: {path}") from error
            try:
                resolved.relative_to(root)
            except ValueError as error:
                raise SnapshotError(
                    f"escaping input symlink: {path}") from error
            if resolved.is_dir() and (resolved == root or resolved in path.parents):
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
            links.append((path, resolved))
        elif not (path.is_file() or path.is_dir()):
            raise SnapshotError(f"special input object: {path}")
    if materialize:
        # Workload execution must never consume a mutable symlink. Replace
        # every reviewed link with an independent copy while the tree is
        # root-private.
        for path, resolved in sorted(
                links, key=lambda record: len(record[0].parts), reverse=True):
            path.unlink()
            if resolved.is_dir():
                shutil.copytree(resolved, path, symlinks=False)
            else:
                metadata = resolved.stat()
                if not stat.S_ISREG(metadata.st_mode):
                    raise SnapshotError(
                        f"input symlink target is not regular: {path}")
                descriptor, temporary_name = tempfile.mkstemp(
                    prefix=f".{path.name}.", suffix=".materializing",
                    dir=path.parent)
                os.close(descriptor)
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
            descriptor, temporary_name = tempfile.mkstemp(
                prefix=f".{path.name}.", suffix=".materializing",
                dir=path.parent)
            os.close(descriptor)
            temporary = Path(temporary_name)
            try:
                shutil.copy2(path, temporary, follow_symlinks=False)
                os.replace(temporary, path)
            finally:
                temporary.unlink(missing_ok=True)
    for path in _entries(root):
        if path.is_symlink():
            raise SnapshotError(f"input symlink remained after capture: {path}")
        if not (path.is_file() or path.is_dir()):
            raise SnapshotError(f"special input object: {path}")
        if path.is_file() and path.stat(follow_symlinks=False).st_nlink != 1:
            raise SnapshotError(f"multiply-linked input remained: {path}")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--check-only", action="store_true")
    parser.add_argument("roots", nargs="+", type=Path)
    args = parser.parse_args()
    try:
        for root in args.roots:
            validate_root(root, materialize=not args.check_only)
    except (OSError, SnapshotError) as error:
        print(f"HOLD {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
