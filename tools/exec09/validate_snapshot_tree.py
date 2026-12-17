#!/usr/bin/env python3
"""Validate immutable workload snapshots without stale symlink resolution."""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import shutil
import stat
import sys


class SnapshotError(RuntimeError):
    pass


def _entries(root: Path) -> list[Path]:
    return list(root.rglob("*"))


def validate_root(root: Path, *, materialize: bool = True) -> None:
    root = root.resolve(strict=True)
    if not root.is_dir():
        raise SnapshotError(f"snapshot root is not a directory: {root}")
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
                temporary = path.with_name(path.name + ".materializing")
                shutil.copy2(resolved, temporary, follow_symlinks=True)
                os.replace(temporary, path)
    for path in _entries(root):
        if path.is_symlink():
            raise SnapshotError(f"input symlink remained after capture: {path}")
        if not (path.is_file() or path.is_dir()):
            raise SnapshotError(f"special input object: {path}")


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
