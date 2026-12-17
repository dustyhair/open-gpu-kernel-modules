#!/usr/bin/env python3
"""Fail closed when a task retains a writable descriptor for frozen logs."""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import sys


class CensusError(RuntimeError):
    pass


def _directories(path: Path, owner: Path, label: str) -> list[Path]:
    try:
        return list(path.iterdir())
    except FileNotFoundError:
        if owner.exists():
            raise CensusError(f"{label} disappeared while owner remained")
        return []
    except OSError as error:
        raise CensusError(f"cannot enumerate {label}: {error}") from error


def find_writers(proc_root: Path,
                 targets: set[tuple[int, int]]) -> list[str]:
    """Return writers, raising when a complete task/fdinfo census is impossible."""
    writers: list[str] = []
    for process in _directories(proc_root, proc_root, "process table"):
        if not process.name.isdigit():
            continue
        task_root = process / "task"
        tasks = _directories(task_root, process, f"task table {process.name}")
        for task in tasks:
            if not task.name.isdigit():
                raise CensusError(f"malformed task entry: {task}")
            fd_root = task / "fd"
            descriptors = _directories(
                fd_root, task, f"descriptor table {process.name}/{task.name}")
            for descriptor in descriptors:
                if not descriptor.name.isdigit():
                    raise CensusError(f"malformed descriptor entry: {descriptor}")
                try:
                    metadata = descriptor.stat()
                except FileNotFoundError:
                    # A descriptor may close between enumeration and stat.
                    continue
                except OSError as error:
                    raise CensusError(
                        f"cannot inspect descriptor {descriptor}: {error}") from error
                if (metadata.st_dev, metadata.st_ino) not in targets:
                    continue
                info_path = task / "fdinfo" / descriptor.name
                try:
                    info = info_path.read_text(encoding="ascii", errors="strict")
                except OSError as error:
                    # Once a target descriptor has been observed, missing fdinfo is
                    # ambiguous.  It cannot be treated as a closed descriptor.
                    raise CensusError(
                        f"cannot inspect matching {info_path}: {error}") from error
                flags_records = [line for line in info.splitlines()
                                 if line.startswith("flags:")]
                if len(flags_records) != 1:
                    raise CensusError(f"malformed matching {info_path}")
                fields = flags_records[0].split()
                if len(fields) != 2:
                    raise CensusError(f"malformed matching {info_path}")
                try:
                    flags = int(fields[1], 8)
                except ValueError as error:
                    raise CensusError(
                        f"malformed matching {info_path}") from error
                if flags & os.O_ACCMODE:
                    writers.append(
                        f"pid={process.name} tid={task.name} "
                        f"fd={descriptor.name}")
    return writers


def identity(value: str) -> tuple[int, int]:
    try:
        device, inode = value.split(":", 1)
        return int(device), int(inode)
    except (ValueError, TypeError) as error:
        raise argparse.ArgumentTypeError("identity must be DEVICE:INODE") from error


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--proc-root", type=Path, default=Path("/proc"))
    parser.add_argument("--identity", type=identity, action="append",
                        required=True)
    args = parser.parse_args()
    try:
        writers = find_writers(args.proc_root, set(args.identity))
    except CensusError as error:
        print(f"HOLD incomplete writable-FD census: {error}", file=sys.stderr)
        return 1
    if writers:
        print("HOLD workload log writer survived: " + "; ".join(writers),
              file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
