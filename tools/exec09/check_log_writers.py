#!/usr/bin/env python3
"""Fail closed when a task retains a writable descriptor for frozen logs."""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import sys


class CensusError(RuntimeError):
    pass


def _directories(path: Path, label: str, *, require_nonempty: bool) -> list[Path]:
    try:
        entries = list(path.iterdir())
    except OSError as error:
        raise CensusError(f"cannot enumerate {label}: {error}") from error
    if require_nonempty and not entries:
        raise CensusError(f"empty {label}")
    return entries


def _inspect_descriptor_table(process: Path, table: Path, label: str,
                              targets: set[tuple[int, int]],
                              writers: set[str]) -> None:
    fd_root = table / "fd"
    fdinfo_root = table / "fdinfo"
    descriptors = _directories(
        fd_root, f"descriptor table {label}", require_nonempty=False)
    info_entries = _directories(
        fdinfo_root, f"fdinfo table {label}", require_nonempty=False)
    descriptor_names = {entry.name for entry in descriptors}
    info_names = {entry.name for entry in info_entries}
    if descriptor_names != info_names:
        raise CensusError(f"incomplete descriptor/fdinfo inventory for {label}")
    for descriptor in descriptors:
        if not descriptor.name.isdigit():
            raise CensusError(f"malformed descriptor entry: {descriptor}")
        try:
            metadata = descriptor.stat()
        except OSError as error:
            raise CensusError(
                f"cannot inspect descriptor {descriptor}: {error}") from error
        info_path = fdinfo_root / descriptor.name
        try:
            info = info_path.read_text(encoding="ascii", errors="strict")
        except OSError as error:
            raise CensusError(f"cannot inspect {info_path}: {error}") from error
        if (metadata.st_dev, metadata.st_ino) not in targets:
            continue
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
            raise CensusError(f"malformed matching {info_path}") from error
        if flags & os.O_ACCMODE:
            writers.add(
                f"pid={process.name} table={label} fd={descriptor.name}")


def find_writers(proc_root: Path,
                 targets: set[tuple[int, int]]) -> list[str]:
    """Return writers, raising when a complete task/fdinfo census is impossible."""
    if not proc_root.is_dir():
        raise CensusError(f"process root is absent: {proc_root}")
    processes = [entry for entry in _directories(
        proc_root, "process table", require_nonempty=True)
        if entry.name.isdigit()]
    if not processes:
        raise CensusError("empty numeric process inventory")
    writers: set[str] = set()
    for process in processes:
        _inspect_descriptor_table(
            process, process, f"{process.name}/process", targets, writers)
        task_root = process / "task"
        tasks = _directories(
            task_root, f"task table {process.name}", require_nonempty=True)
        for task in tasks:
            if not task.name.isdigit():
                raise CensusError(f"malformed task entry: {task}")
            _inspect_descriptor_table(
                process, task, f"{process.name}/task/{task.name}",
                targets, writers)
    return sorted(writers)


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
