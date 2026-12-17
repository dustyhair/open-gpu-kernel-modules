#!/usr/bin/env python3
"""Nonblocking, descriptor-first hashing for EXEC09 evidence files."""

from __future__ import annotations

import argparse
import hashlib
import os
from pathlib import Path
import stat
import sys


class RegularFileError(RuntimeError):
    pass


def read_regular(path: Path, label: str) -> bytes:
    flags = (os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0) |
             getattr(os, "O_NONBLOCK", 0))
    try:
        descriptor = os.open(path, flags)
    except OSError as error:
        raise RegularFileError(f"cannot open {label}: {error}") from error
    try:
        before = os.fstat(descriptor)
        if not stat.S_ISREG(before.st_mode):
            raise RegularFileError(f"{label} is not a regular file")
        if before.st_nlink != 1:
            raise RegularFileError(f"{label} is multiply linked")
        chunks: list[bytes] = []
        while True:
            chunk = os.read(descriptor, 1024 * 1024)
            if not chunk:
                break
            chunks.append(chunk)
        after = os.fstat(descriptor)
        identity = (before.st_dev, before.st_ino, before.st_size,
                    before.st_mtime_ns, before.st_ctime_ns, before.st_nlink)
        final_identity = (after.st_dev, after.st_ino, after.st_size,
                          after.st_mtime_ns, after.st_ctime_ns, after.st_nlink)
        if identity != final_identity:
            raise RegularFileError(f"{label} changed while being read")
        return b"".join(chunks)
    finally:
        os.close(descriptor)


def digest_regular(path: Path, label: str) -> str:
    return hashlib.sha256(read_regular(path, label)).hexdigest()


def parse_manifest(content: bytes) -> list[tuple[str, str]]:
    try:
        text = content.decode("utf-8", errors="strict")
    except UnicodeError as error:
        raise RegularFileError("manifest is not UTF-8") from error
    records: list[tuple[str, str]] = []
    seen: set[str] = set()
    for line in text.splitlines():
        if len(line) < 67 or line[64:66] != "  ":
            raise RegularFileError("malformed manifest record")
        digest, name = line[:64], line[66:]
        if (len(digest) != 64 or any(char not in "0123456789abcdef"
                                    for char in digest)):
            raise RegularFileError("malformed manifest digest")
        relative = Path(name)
        if (not name or relative.is_absolute() or ".." in relative.parts or
                len(relative.parts) != 1 or name in seen):
            raise RegularFileError("unsafe or duplicate manifest path")
        seen.add(name)
        records.append((digest, name))
    if not records:
        raise RegularFileError("empty manifest")
    return records


def build_manifest(root: Path, excluded: set[str],
                   expected: dict[str, str],
                   required: set[str] | None = None,
                   exact: bool = False,
                   synthetic: dict[str, str] | None = None) -> bytes:
    required = set() if required is None else required
    synthetic = {} if synthetic is None else synthetic
    if not root.is_dir() or root.is_symlink():
        raise RegularFileError("evidence root is not a real directory")
    names = sorted(entry.name for entry in root.iterdir()
                   if entry.name not in excluded)
    collisions = sorted(set(names) & set(synthetic))
    if collisions:
        raise RegularFileError(
            "synthetic evidence already exists: " + ", ".join(collisions))
    records = []
    for name in names:
        digest = digest_regular(root / name, f"evidence file {name}")
        if name in expected and expected[name] != digest:
            raise RegularFileError(f"evidence digest differs: {name}")
        records.append(f"{digest}  {name}\n")
    missing = sorted((set(expected) | required) - set(names))
    if missing:
        raise RegularFileError(
            "missing expected evidence: " + ", ".join(missing))
    if exact:
        unexpected = sorted(set(names) - (set(expected) | required))
        if unexpected:
            raise RegularFileError(
                "unexpected evidence: " + ", ".join(unexpected))
    for name, digest in synthetic.items():
        records.append(f"{digest}  {name}\n")
    records.sort(key=lambda record: record[66:])
    if not records:
        raise RegularFileError("empty evidence directory")
    return "".join(records).encode("utf-8")


def write_existing_regular(path: Path, content: bytes, label: str) -> str:
    flags = (os.O_WRONLY | os.O_TRUNC | getattr(os, "O_NOFOLLOW", 0) |
             getattr(os, "O_NONBLOCK", 0))
    descriptor = os.open(path, flags)
    try:
        before = os.fstat(descriptor)
        if not stat.S_ISREG(before.st_mode):
            raise RegularFileError(f"{label} is not a regular file")
        if before.st_nlink != 1:
            raise RegularFileError(f"{label} is multiply linked")
        offset = 0
        while offset < len(content):
            written = os.write(descriptor, content[offset:])
            if written <= 0:
                raise RegularFileError(f"cannot write {label}")
            offset += written
        os.fsync(descriptor)
        after = os.fstat(descriptor)
        if ((before.st_dev, before.st_ino, before.st_mode, before.st_nlink) !=
                (after.st_dev, after.st_ino, after.st_mode, after.st_nlink)):
            raise RegularFileError(f"{label} changed while being written")
    finally:
        os.close(descriptor)
    return hashlib.sha256(content).hexdigest()


def verify_manifest(root: Path, manifest: Path,
                    aliases: dict[str, str] | None = None,
                    expected_manifest: str | None = None) -> None:
    aliases = {} if aliases is None else aliases
    content = read_regular(manifest, "evidence manifest")
    if (expected_manifest is not None and
            hashlib.sha256(content).hexdigest() != expected_manifest):
        raise RegularFileError("evidence manifest differs from its sealed bytes")
    records = parse_manifest(content)
    for expected, name in records:
        actual_name = aliases.get(name, name)
        actual = digest_regular(
            root / actual_name, f"published evidence {name}")
        if actual != expected:
            raise RegularFileError(f"published evidence differs: {name}")


def expected_digest(value: str) -> tuple[str, str]:
    try:
        name, digest = value.split("=", 1)
    except ValueError as error:
        raise argparse.ArgumentTypeError("expected NAME=SHA256") from error
    if (not name or "/" in name or len(digest) != 64 or
            any(char not in "0123456789abcdef" for char in digest)):
        raise argparse.ArgumentTypeError("expected NAME=SHA256")
    return name, digest


def safe_name(value: str) -> str:
    relative = Path(value)
    if (not value or relative.is_absolute() or ".." in relative.parts or
            len(relative.parts) != 1):
        raise argparse.ArgumentTypeError("expected one safe leaf name")
    return value


def alias(value: str) -> tuple[str, str]:
    try:
        name, actual = value.split("=", 1)
    except ValueError as error:
        raise argparse.ArgumentTypeError("alias must be NAME=ACTUAL") from error
    return safe_name(name), safe_name(actual)


def sha256_digest(value: str) -> str:
    if (len(value) != 64 or
            any(char not in "0123456789abcdef" for char in value)):
        raise argparse.ArgumentTypeError("expected a lowercase SHA-256 digest")
    return value


def main() -> int:
    parser = argparse.ArgumentParser()
    subparsers = parser.add_subparsers(dest="command", required=True)
    hash_parser = subparsers.add_parser("hash")
    hash_parser.add_argument("path", type=Path)
    write_parser = subparsers.add_parser("write")
    write_parser.add_argument("path", type=Path)
    build_parser = subparsers.add_parser("build")
    build_parser.add_argument("root", type=Path)
    build_parser.add_argument("--exclude", action="append", default=[])
    build_parser.add_argument("--expected", action="append",
                              type=expected_digest, default=[])
    build_parser.add_argument("--required", action="append",
                              type=safe_name, default=[])
    build_parser.add_argument("--synthetic", action="append",
                              type=expected_digest, default=[])
    build_parser.add_argument("--exact", action="store_true")
    build_parser.add_argument("--output", type=Path)
    verify_parser = subparsers.add_parser("verify")
    verify_parser.add_argument("root", type=Path)
    verify_parser.add_argument("manifest", type=Path)
    verify_parser.add_argument("--alias", action="append", type=alias,
                               default=[])
    verify_parser.add_argument("--expected-manifest", type=sha256_digest)
    args = parser.parse_args()
    try:
        if args.command == "hash":
            print(digest_regular(args.path, str(args.path)))
        elif args.command == "write":
            print(write_existing_regular(
                args.path, sys.stdin.buffer.read(), "regular output"))
        elif args.command == "build":
            expected = dict(args.expected)
            if len(expected) != len(args.expected):
                raise RegularFileError("duplicate expected evidence name")
            required = set(args.required)
            if len(required) != len(args.required):
                raise RegularFileError("duplicate required evidence name")
            synthetic = dict(args.synthetic)
            if len(synthetic) != len(args.synthetic):
                raise RegularFileError("duplicate synthetic evidence name")
            content = build_manifest(
                args.root, set(args.exclude), expected, required, args.exact,
                synthetic)
            if args.output is None:
                sys.stdout.buffer.write(content)
            else:
                print(write_existing_regular(
                    args.output, content, "manifest output"))
        else:
            aliases = dict(args.alias)
            if len(aliases) != len(args.alias):
                raise RegularFileError("duplicate manifest alias")
            verify_manifest(args.root, args.manifest, aliases,
                            args.expected_manifest)
    except (OSError, RegularFileError) as error:
        print(f"HOLD regular-file verification: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
