#!/usr/bin/env python3
"""Validate immutable workload snapshots without stale symlink resolution."""

from __future__ import annotations

import argparse
from pathlib import Path
import sys


class SnapshotError(RuntimeError):
    pass


def validate_root(root: Path) -> None:
    root = root.resolve(strict=True)
    if not root.is_dir():
        raise SnapshotError(f"snapshot root is not a directory: {root}")
    writable_log_root = root / "baseq2" / "logs"
    for path in root.rglob("*"):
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
            if writable_log_root.is_dir():
                try:
                    resolved.relative_to(writable_log_root)
                except ValueError:
                    pass
                else:
                    raise SnapshotError(
                        f"input symlink reaches workload logs: {path}")
        elif not (path.is_file() or path.is_dir()):
            raise SnapshotError(f"special input object: {path}")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("roots", nargs="+", type=Path)
    args = parser.parse_args()
    try:
        for root in args.roots:
            validate_root(root)
    except (OSError, SnapshotError) as error:
        print(f"HOLD {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
